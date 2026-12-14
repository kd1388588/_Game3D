#include "KdAudio.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <vector>
#include <imgui.h>
#include "ThirdParty/json.hpp"

// C++20のUTF-8文字列を、ImGuiが受け取るconst char*として渡す。
#define KD_AUDIO_TEXT(text) reinterpret_cast<const char*>(u8##text)

// デコーダーはこの翻訳単位だけでコンパイルする。
// dr_mp3 と dr_wav は IMPLEMENTATION マクロを定義した場所で本体も展開する。
// stb_vorbis.c もここで取り込むため、プロジェクトの個別のコンパイル対象には登録しない。
#pragma warning(push, 0)
#pragma warning(disable : 4701) // stb_vorbis内のシーク処理に対するMSVCの警告。
#define DR_MP3_IMPLEMENTATION
#include "ThirdParty/dr_mp3.h"
#define DR_WAV_IMPLEMENTATION
#include "ThirdParty/dr_wav.h"
#include "ThirdParty/stb_vorbis.c"
#pragma warning(pop)

namespace
{
	constexpr size_t CategoryIndex(KdAudioCategory category)
	{
		return static_cast<size_t>(category);
	}

	float UnitVolume(float value)
	{
		return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
	}

	// 表示と入力は100基準、再生処理と保存は倍率で扱う。
	// 横長のスライダーと直接入力欄を1行に並べ、細かい値は±0.01%で調整する。
	bool VolumePercentControl(const char* label, float& volume, float rightReserve = 0.0f)
	{
		ImGui::PushID(label);
		float percent = volume * 100.0f;
		ImGui::AlignTextToFramePadding();
		ImGui::TextUnformatted(label);
		ImGui::SameLine(100.0f);
		const float inputWidth = 148.0f;
		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		ImGui::SetNextItemWidth(std::max(40.0f, ImGui::GetContentRegionAvail().x - inputWidth - spacing - rightReserve));
		bool changed = ImGui::SliderFloat("##slider", &percent, 0.0f, 100.0f, "%.2f %%", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SameLine();
		ImGui::SetNextItemWidth(inputWidth);
		changed = ImGui::InputFloat("##percent", &percent, 0.01f, 1.0f, "%.2f") || changed;
		if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%s", KD_AUDIO_TEXT("0～100%。±ボタンで0.01%ずつ調整。小数を直接入力できます。")); }
		if (changed)
		{
			// 入力値は小数点以下2桁へ丸めてから、0～1の倍率に変換する。
			percent = std::isfinite(percent) ? std::clamp(percent, 0.0f, 100.0f) : 0.0f;
			volume = std::round(percent * 100.0f) / 10000.0f;
		}
		ImGui::PopID();
		return changed;
	}

	float PositiveSeconds(float value)
	{
		return std::isfinite(value) ? std::max(0.0f, value) : 0.0f;
	}

	void CheckAudio(HRESULT result)
	{
		if (FAILED(result)) { throw std::runtime_error("XAudio2 operation failed"); }
	}

	KdSoundSettings Sanitize(KdSoundSettings value)
	{
		value.volume = UnitVolume(value.volume);
		value.intervalSeconds = PositiveSeconds(value.intervalSeconds);
		value.fadeInSeconds = PositiveSeconds(value.fadeInSeconds);
		value.pitchSemitones = std::isfinite(value.pitchSemitones) ? std::clamp(value.pitchSemitones, -12.0f, 12.0f) : 0.0f;
		return value;
	}

	std::wstring ToWide(std::string_view name)
	{
		// WindowsのファイルAPIに渡すため、既存のShift_JIS系のパスをワイド文字列に変換する。
		if (name.find('\0') != std::string_view::npos) { return {}; }
		return sjis_to_wide(std::string(name));
	}

	std::wstring Lowercase(std::wstring value)
	{
		if (!value.empty()) { CharLowerBuffW(value.data(), static_cast<DWORD>(value.size())); }
		return value;
	}

	std::wstring AssetKey(std::string_view name)
	{
		// 相対パスや大文字・小文字の表記違いをそろえ、キャッシュと同一SE判定に使う。
		const auto path = ToWide(name);
		if (path.empty()) { return {}; }
		return Lowercase(std::filesystem::absolute(path).lexically_normal().generic_wstring());
	}

	void TraceAudio(const char* reason, std::string_view name)
	{
		const std::string message = std::string("[KdAudio] ") + reason + " - " + std::string(name) + "\n";
		OutputDebugStringA(message.c_str());
	}

	struct Mp3Closer
	{
		void operator()(drmp3* file) const { drmp3_uninit(file); delete file; }
	};

	struct WavCloser
	{
		void operator()(drwav* file) const { drwav_uninit(file); delete file; }
	};

	// 形式による差をここで吸収し、PCM16のフレーム単位で読み出す。
	// PCM16は各サンプルを16ビット整数で持つ形式。1フレームは同じ時刻の全チャンネル分を指す。
	class PcmDecoder
	{
	public:
		PcmDecoder(const std::wstring& path, const std::wstring& extension)
		{
			if (extension == L".mp3")
			{
				auto file = std::make_unique<drmp3>();
				if (!drmp3_init_file_w(file.get(), path.c_str(), nullptr)) { return; }
				m_channels = file->channels;
				m_sampleRate = file->sampleRate;
				m_mp3.reset(file.release());
			}
			else if (extension == L".wav")
			{
				auto file = std::make_unique<drwav>();
				if (!drwav_init_file_w(file.get(), path.c_str(), nullptr)) { return; }
				m_channels = file->channels;
				m_sampleRate = file->sampleRate;
				m_wav.reset(file.release());
			}
			else if (extension == L".ogg")
			{
				// ファイルは m_oggFile が所有する。stb_vorbis 側の自動クローズは無効にする。
				FILE* file = nullptr;
				if (_wfopen_s(&file, path.c_str(), L"rb") != 0) { return; }
				m_oggFile.reset(file);
				m_ogg.reset(stb_vorbis_open_file(file, 0, nullptr, nullptr));
				if (!m_ogg) { return; }
				const auto info = stb_vorbis_get_info(m_ogg.get());
				// XAudio2の既定3チャンネルは2.1なので、VorbisのL/C/Rはステレオにまとめる。
				m_channels = info.channels == 3 ? 2 : info.channels;
				m_sampleRate = info.sample_rate;
			}
		}

		bool IsValid() const
		{
			return m_channels >= 1 && m_channels <= 8
				&& m_sampleRate >= XAUDIO2_MIN_SAMPLE_RATE && m_sampleRate <= XAUDIO2_MAX_SAMPLE_RATE;
		}

		unsigned Channels() const { return m_channels; }
		unsigned SampleRate() const { return m_sampleRate; }
		uint64_t FrameCount()
		{
			if (m_mp3) { return drmp3_get_pcm_frame_count(m_mp3.get()); }
			if (m_wav) { return m_wav->totalPCMFrameCount; }
			return stb_vorbis_stream_length_in_samples(m_ogg.get());
		}
		bool Seek(uint64_t frame)
		{
			if (m_mp3) { return drmp3_seek_to_pcm_frame(m_mp3.get(), frame) != 0; }
			if (m_wav) { return drwav_seek_to_pcm_frame(m_wav.get(), frame) != 0; }
			if (frame > UINT32_MAX) { return false; }
			return stb_vorbis_seek(m_ogg.get(), static_cast<unsigned>(frame)) != 0;
		}

		size_t Read(short* buffer, size_t frames)
		{
			// 形式にかかわらず、呼び出し側へ返す値は実際に読めたフレーム数。
			// VorbisのAPIには、要求するフレーム数を全チャンネル分のサンプル数に換算して渡す。
			if (m_mp3) { return static_cast<size_t>(drmp3_read_pcm_frames_s16(m_mp3.get(), frames, buffer)); }
			if (m_wav) { return static_cast<size_t>(drwav_read_pcm_frames_s16(m_wav.get(), frames, buffer)); }
			const auto decoded = static_cast<size_t>(stb_vorbis_get_samples_short_interleaved(
				m_ogg.get(), static_cast<int>(m_channels), buffer, static_cast<int>(frames * m_channels)));
			if (m_channels >= 5) { ReorderVorbisChannels(buffer, decoded); }
			return decoded;
		}

		bool Rewind()
		{
			if (m_mp3) { return drmp3_seek_to_pcm_frame(m_mp3.get(), 0) != 0; }
			if (m_wav) { return drwav_seek_to_pcm_frame(m_wav.get(), 0) != 0; }
			return stb_vorbis_seek_start(m_ogg.get()) != 0;
		}

	private:
		void ReorderVorbisChannels(short* buffer, size_t frames) const
		{
			// Vorbisのチャンネル順をXAudio2の既定のスピーカー順に変える。
			constexpr unsigned order[][8] = {
				{ 0, 2, 1, 3, 4 },
				{ 0, 2, 1, 5, 3, 4 },
				{ 0, 2, 1, 6, 3, 4, 5 },
				{ 0, 2, 1, 7, 5, 6, 3, 4 },
			};
			const auto& mapping = order[m_channels - 5];
			for (size_t i = 0; i < frames; ++i, buffer += m_channels)
			{
				short original[8];
				std::copy_n(buffer, m_channels, original);
				for (unsigned channel = 0; channel < m_channels; ++channel)
				{
					buffer[channel] = original[mapping[channel]];
				}
			}
		}

		unsigned m_channels = 0;
		unsigned m_sampleRate = 0;
		std::unique_ptr<drmp3, Mp3Closer> m_mp3;
		std::unique_ptr<drwav, WavCloser> m_wav;
		// メンバーは宣言の逆順に破棄される。先にデコーダーを閉じ、その後でファイルを閉じる。
		std::unique_ptr<FILE, decltype(&fclose)> m_oggFile{ nullptr, fclose };
		std::unique_ptr<stb_vorbis, decltype(&stb_vorbis_close)> m_ogg{ nullptr, stb_vorbis_close };
	};

	std::wstring Extension(const std::wstring& path)
	{
		return Lowercase(std::filesystem::path(path).extension().wstring());
	}

	std::unique_ptr<DirectX::SoundEffect> LoadCompressed(DirectX::AudioEngine* engine, const std::wstring& path,
		const std::wstring& extension)
	{
		PcmDecoder decoder(path, extension);
		if (!decoder.IsValid()) { return nullptr; }

		// SEとボイス用に最後まで読み込み、同じファイルを鳴らすたびのデコードを省く。
		// 一時領域は4096フレームずつ使い回し、読み込めた分を samples に連結する。
		constexpr size_t chunkFrames = 4096;
		std::vector<short> chunk(chunkFrames * decoder.Channels());
		std::vector<short> samples;
		for (size_t frames = decoder.Read(chunk.data(), chunkFrames); frames != 0;
			frames = decoder.Read(chunk.data(), chunkFrames))
		{
			const auto count = frames * decoder.Channels();
			if (samples.size() + count > XAUDIO2_MAX_BUFFER_BYTES / sizeof(short)) { return nullptr; }
			samples.insert(samples.end(), chunk.data(), chunk.data() + count);
		}
		if (samples.empty()) { return nullptr; }

		// DirectXTKがフォーマット情報とサンプルを一つのメモリとして所有する。
		const size_t audioBytes = samples.size() * sizeof(short);
		auto wave = std::make_unique<uint8_t[]>(sizeof(WAVEFORMATEX) + audioBytes);
		const WORD blockAlign = static_cast<WORD>(decoder.Channels() * sizeof(short));
		const WAVEFORMATEX format{ WAVE_FORMAT_PCM, static_cast<WORD>(decoder.Channels()), decoder.SampleRate(),
			decoder.SampleRate() * blockAlign, blockAlign, 16, 0 };
		std::memcpy(wave.get(), &format, sizeof(format));
		auto* audio = wave.get() + sizeof(format);
		std::memcpy(audio, samples.data(), audioBytes);
		return std::make_unique<DirectX::SoundEffect>(engine, wave,
			reinterpret_cast<const WAVEFORMATEX*>(wave.get()), audio, audioBytes);
	}
}

// 再生サンプル数と開始位置を直接扱うためのXAudio2再生枠。
// DirectXTKのエンジンに登録し、デバイス異常や終了時にも安全に枠を破棄する。
class KdAudioVoice : public DirectX::IVoiceNotify
{
public:
	KdAudioVoice(DirectX::AudioEngine* engine, const WAVEFORMATEX* format,
		DirectX::SOUND_EFFECT_INSTANCE_FLAGS flags = DirectX::SoundEffectInstance_Default)
		: m_engine(engine), m_channels(format->nChannels), m_rate(format->nSamplesPerSec), m_flags(flags)
	{
		engine->AllocateVoice(format, flags, false, &m_voice);
		if (!m_voice) { throw std::runtime_error("Could not allocate audio voice"); }
		try { engine->RegisterNotify(this, false); }
		catch (...) { engine->DestroyVoice(m_voice); m_voice = nullptr; throw; }
	}

	~KdAudioVoice() override
	{
		if (m_engine)
		{
			if (m_voice) { m_engine->DestroyVoice(m_voice); }
			m_engine->UnregisterNotify(this, false, false);
		}
	}

	void Submit(const XAUDIO2_BUFFER& buffer, const XAUDIO2_BUFFER_WMA* wma = nullptr)
	{
		CheckAudio(m_voice->SubmitSourceBuffer(&buffer, wma));
	}
	void SubmitPCM(const uint8_t* data, size_t bytes)
	{
		XAUDIO2_BUFFER buffer{};
		buffer.pAudioData = data;
		buffer.AudioBytes = static_cast<UINT32>(bytes);
		Submit(buffer);
	}
	void Start(bool paused)
	{
		m_paused = paused;
		if (!paused) { CheckAudio(m_voice->Start()); }
	}
	void Pause() { if (m_voice) { CheckAudio(m_voice->Stop()); m_paused = true; } }
	void Resume() { if (m_voice) { CheckAudio(m_voice->Start()); m_paused = false; } }
	void SetVolume(float value) { if (m_voice) { CheckAudio(m_voice->SetVolume(value)); } }
	void SetPitch(float value)
	{
		m_frequency = std::exp2(value);
		if (m_voice) { CheckAudio(m_voice->SetFrequencyRatio(m_frequency)); }
	}
	unsigned GetChannelCount() const { return m_channels; }
	XAUDIO2_VOICE_STATE State() const
	{
		XAUDIO2_VOICE_STATE state{};
		if (m_voice) { m_voice->GetState(&state); }
		return state;
	}
	bool Finished() const { return State().BuffersQueued == 0; }
	bool IsValid() const { return m_voice != nullptr; }

	void ConfigurePosition(double start, double firstEnd, double loopStart, double loopEnd, bool loop)
	{
		m_start = start;
		m_firstEnd = firstEnd;
		m_loopStart = loopStart;
		m_loopEnd = loopEnd;
		m_loop = loop;
	}
	double Position() const
	{
		const auto state = State();
		const double advanced = static_cast<double>(state.SamplesPlayed) / m_rate;
		const double firstLength = m_firstEnd - m_start;
		if (m_loop && advanced >= firstLength && m_loopEnd > m_loopStart)
		{
			return m_loopStart + std::fmod(advanced - firstLength, m_loopEnd - m_loopStart);
		}
		return std::min(m_start + advanced, m_firstEnd);
	}

	void Apply3D(const DirectX::AudioListener& listener, const DirectX::AudioEmitter& emitter, bool)
	{
		if (!m_voice || !m_engine) { return; }
		X3DAUDIO_DSP_SETTINGS dsp{};
		dsp.SrcChannelCount = m_channels;
		dsp.DstChannelCount = m_engine->GetOutputChannels();
		std::vector<float> matrix(dsp.SrcChannelCount * dsp.DstChannelCount);
		dsp.pMatrixCoefficients = matrix.data();
		DWORD flags = X3DAUDIO_CALCULATE_MATRIX | X3DAUDIO_CALCULATE_DOPPLER | X3DAUDIO_CALCULATE_LPF_DIRECT;
		auto* reverb = m_engine->GetReverbVoice();
		if (reverb) { flags |= X3DAUDIO_CALCULATE_REVERB | X3DAUDIO_CALCULATE_LPF_REVERB; }
		X3DAudioCalculate(m_engine->Get3DHandle(), &listener, &emitter, flags, &dsp);
		CheckAudio(m_voice->SetFrequencyRatio(std::min(XAUDIO2_DEFAULT_FREQ_RATIO, m_frequency * dsp.DopplerFactor)));
		CheckAudio(m_voice->SetOutputMatrix(m_engine->GetMasterVoice(), m_channels, dsp.DstChannelCount, matrix.data()));
		XAUDIO2_FILTER_PARAMETERS directFilter{ LowPassFilter, 2.0f * std::sin(X3DAUDIO_PI / 6.0f * dsp.LPFDirectCoefficient), 1.0f };
		CheckAudio(m_voice->SetOutputFilterParameters(m_engine->GetMasterVoice(), &directFilter));
		if (reverb)
		{
			std::fill_n(matrix.data(), m_channels, dsp.ReverbLevel);
			CheckAudio(m_voice->SetOutputMatrix(reverb, m_channels, 1, matrix.data()));
			XAUDIO2_FILTER_PARAMETERS filter{ LowPassFilter, 2.0f * std::sin(X3DAUDIO_PI / 6.0f * dsp.LPFReverbCoefficient), 1.0f };
			CheckAudio(m_voice->SetOutputFilterParameters(reverb, &filter));
		}
	}

	void OnBufferEnd() override {}
	void OnUpdate() override {}
	void OnReset() override {}
	void OnTrim() override {}
	void OnDestroyParent() noexcept override {}
	void OnCriticalError() override
	{
		if (m_voice) { m_voice->DestroyVoice(); m_voice = nullptr; }
	}
	void OnDestroyEngine() noexcept override { OnCriticalError(); m_engine = nullptr; }
	void GatherStatistics(DirectX::AudioStatistics& stats) const override
	{
		++stats.allocatedInstances;
		if (m_voice)
		{
			++stats.allocatedVoices;
			if (m_flags & DirectX::SoundEffectInstance_Use3D) { ++stats.allocatedVoices3d; }
			if (!m_paused && !Finished()) { ++stats.playingInstances; }
		}
	}

private:
	DirectX::AudioEngine* m_engine;
	IXAudio2SourceVoice* m_voice = nullptr;
	unsigned m_channels;
	unsigned m_rate;
	DirectX::SOUND_EFFECT_INSTANCE_FLAGS m_flags;
	bool m_paused = false;
	bool m_loop = false;
	float m_frequency = 1.0f;
	double m_start = 0.0;
	double m_firstEnd = 0.0;
	double m_loopStart = 0.0;
	double m_loopEnd = 0.0;
};

// BGMは約125msのPCMを4個保持する。末尾まで読み込む前に音を鳴らせる。
class KdAudioStream
{
public:
	KdAudioStream(DirectX::AudioEngine* engine, std::string_view name, bool loop)
		: m_decoder(ToWide(name), Extension(ToWide(name))), m_loop(loop)
	{
		if (!m_decoder.IsValid()) { throw std::runtime_error("Invalid streaming file"); }
		m_frames = m_decoder.FrameCount();
		if (m_frames == 0 || !m_decoder.Seek(0)) { throw std::runtime_error("Empty or unseekable stream"); }
		const size_t samples = (m_decoder.SampleRate() / 8) * m_decoder.Channels();
		for (auto& buffer : m_buffers) { buffer.resize(samples); }
		const WORD align = static_cast<WORD>(m_decoder.Channels() * sizeof(short));
		const WAVEFORMATEX format{ WAVE_FORMAT_PCM, static_cast<WORD>(m_decoder.Channels()), m_decoder.SampleRate(),
			m_decoder.SampleRate() * align, align, 16, 0 };
		m_voice = std::make_unique<KdAudioVoice>(engine, &format);
	}

	bool Start(float volume, float pitch, double seconds, bool paused)
	{
		const auto frame = static_cast<uint64_t>(seconds * m_decoder.SampleRate());
		if (!m_decoder.Seek(frame)) { return false; }
		const double start = static_cast<double>(frame) / m_decoder.SampleRate();
		m_voice->ConfigurePosition(start, Duration(), 0.0, Duration(), m_loop);
		m_voice->SetVolume(volume);
		m_voice->SetPitch(pitch);
		Pump();
		m_voice->Start(paused);
		return !m_voice->Finished();
	}

	void Pump()
	{
		// キューの先頭から順に消費されるので、空き数だけ次のリング領域を再利用する。
		const auto queued = static_cast<size_t>(m_voice->State().BuffersQueued);
		const auto channels = m_decoder.Channels();
		for (size_t slot = queued; slot < m_buffers.size() && !m_eof; ++slot)
		{
			auto& buffer = m_buffers[m_nextBuffer];
			const size_t capacity = buffer.size() / channels;
			size_t filled = 0;
			while (filled < capacity)
			{
				const size_t frames = m_decoder.Read(buffer.data() + filled * channels, capacity - filled);
				if (frames != 0) { filled += frames; continue; }
				if (m_loop && m_decoder.Rewind())
				{
					const auto beginning = m_decoder.Read(buffer.data() + filled * channels, capacity - filled);
					if (beginning != 0) { filled += beginning; continue; }
				}
				m_eof = true;
				break;
			}
			if (filled == 0) { break; }
			m_voice->SubmitPCM(reinterpret_cast<const uint8_t*>(buffer.data()), filled * channels * sizeof(short));
			m_nextBuffer = (m_nextBuffer + 1) % m_buffers.size();
		}
	}

	// フレームの遅延でキューが空になっても、未読データがあれば次のUpdateで補充する。
	bool Finished() const { return !m_voice->IsValid() || (m_eof && m_voice->Finished()); }
	double Position() const { return m_voice->Position(); }
	double Duration() const { return static_cast<double>(m_frames) / m_decoder.SampleRate(); }
	void SetVolume(float value) { m_voice->SetVolume(value); }
	void SetPitch(float value) { m_voice->SetPitch(value); }
	void Pause() { m_voice->Pause(); }
	void Resume() { m_voice->Resume(); }

private:
	PcmDecoder m_decoder;
	std::array<std::vector<short>, 4> m_buffers;
	bool m_loop;
	bool m_eof = false;
	size_t m_nextBuffer = 0;
	uint64_t m_frames = 0;
	// ボイスはサンプルを参照するので、サンプル配列より先に破棄する。
	std::unique_ptr<KdAudioVoice> m_voice;
};

void KdAudioManager::Init()
{
	if (m_audioEng) { return; }
	// 音が重なったときのピークを抑えるリミッターと、3D音に使う残響フィルターを有効にする。
	const auto flags = DirectX::AudioEngine_ReverbUseFilters | DirectX::AudioEngine_UseMasteringLimiter;
	m_audioEng = std::make_unique<DirectX::AudioEngine>(flags);
	m_engineLifetime = std::make_shared<int>(0);
	m_audioEng->SetReverb(DirectX::Reverb_Default);
	m_listener.OrientFront = { 0, 0, 1 };
	UpdateMix();
	if (std::filesystem::exists(L"AudioSettings.json")) { LoadSettings(); }
}

void KdAudioManager::Update()
{
	if (!m_audioEng) { return; }
	// 先に音声エンジンを更新する。継続できない場合は繰り返し予約も含めて停止する。
	if (!m_audioEng->Update())
	{
		StopAllSound();
		return;
	}

	// 1フレームにつき時刻を一度だけ取得し、すべての再生に同じ時刻を渡す。
	const auto now = KdSoundInstance::Clock::now();
	for (const auto& entry : m_playList)
	{
		auto& sound = *entry.second;
		try { sound.Tick(now); }
		catch (const std::exception& error)
		{
			sound.Stop();
			TraceAudio(error.what(), sound.m_name);
		}
	}
	// Tick() で終了した再生を管理リストから外し、次の再生要求のために枠を空ける。
	RemoveFinished();
	// リストの次の項目の生成は、プレイリストの走査が終わってから行う。
	UpdatePlaylist();
}

void KdAudioManager::SetListnerMatrix(const Math::Matrix& world)
{
	m_listener.SetPosition(world.Translation());
	m_listener.OrientFront = world.Backward();
}

std::shared_ptr<KdSoundInstance> KdAudioManager::Play(std::string_view name, bool loop)
{
	return PlaySE(name, { .loop = loop });
}

std::shared_ptr<KdSoundInstance> KdAudioManager::Play(std::string_view name, const KdSoundOptions& options)
{
	return PlaySE(name, options);
}

std::shared_ptr<KdSoundInstance3D> KdAudioManager::Play3D(std::string_view name, const Math::Vector3& pos, bool loop)
{
	return Play3D(name, pos, KdSoundOptions{ .loop = loop });
}

std::shared_ptr<KdSoundInstance3D> KdAudioManager::Play3D(std::string_view name, const Math::Vector3& pos,
	const KdSoundOptions& options)
{
	auto sound = std::make_shared<KdSoundInstance3D>(nullptr, m_listener);
	sound->SetPos(pos);
	return Start(sound, name, KdAudioCategory::SE, options) ? sound : nullptr;
}

std::shared_ptr<KdSoundInstance> KdAudioManager::PlayBGM(std::string_view name, const KdSoundOptions& options)
{
	return Play2D(name, KdAudioCategory::BGM, options);
}

std::shared_ptr<KdSoundInstance> KdAudioManager::PlaySE(std::string_view name, const KdSoundOptions& options)
{
	return Play2D(name, KdAudioCategory::SE, options);
}

std::shared_ptr<KdSoundInstance> KdAudioManager::PlayVoice(std::string_view name, const KdSoundOptions& options)
{
	return Play2D(name, KdAudioCategory::Voice, options);
}

std::shared_ptr<KdSoundInstance> KdAudioManager::Play2D(std::string_view name, KdAudioCategory category,
	const KdSoundOptions& options)
{
	return Start(std::make_shared<KdSoundInstance>(nullptr), name, category, options);
}

std::shared_ptr<KdSoundInstance> KdAudioManager::Start(const std::shared_ptr<KdSoundInstance>& sound,
	std::string_view name, KdAudioCategory category, const KdSoundOptions& options)
{
	if (!m_audioEng || !m_audioEng->IsAudioDevicePresent()) { return nullptr; }
	try
	{
		// ファイル名、カテゴリ、エンジンとの関連を設定してから、共通の再生処理に渡す。
		sound->m_key = AssetKey(name);
		if (sound->m_key.empty()) { return nullptr; }
		sound->m_name = name;
		sound->m_category = category;
		sound->m_engineLifetime = m_engineLifetime;
		sound->Play(options);
		return sound->m_phase == KdSoundInstance::Phase::Stopped ? nullptr : sound;
	}
	catch (const std::exception& error)
	{
		sound->Stop();
		TraceAudio(error.what(), name);
		return nullptr;
	}
}

void KdAudioManager::AddPlayList(const std::shared_ptr<KdSoundInstance>& sound)
{
	if (sound) { m_playList[sound.get()] = sound; }
}

void KdAudioManager::RemoveFinished()
{
	for (auto it = m_playList.begin(); it != m_playList.end();)
	{
		if (it->second->IsStopped())
		{
			// 外部がshared_ptrを保持していてもXAudio2ボイスはここで解放する。
			const double position = it->second->GetPlaybackPositionSeconds();
			it->second->Stop();
			it->second->m_lastPosition = position;
			it = m_playList.erase(it);
		}
		else { ++it; }
	}
}

bool KdAudioManager::CanStart(const KdSoundInstance& sound)
{
	// 前回の Update() 以降に終わった音もここで片付けてから、現在の件数を数える。
	RemoveFinished();
	// 既存のハンドルを先頭から鳴らし直す場合は、そのハンドルの分を重複して数えない。
	const size_t total = m_playList.size() - m_playList.count(&sound);
	if (total >= m_limits.total) { return false; }

	const std::array<size_t, 3> limits{ m_limits.bgm, m_limits.se, m_limits.voice };
	size_t categoryCount = 0;
	size_t sameSE = 0;
	for (const auto& [address, active] : m_playList)
	{
		if (address == &sound || active->m_category != sound.m_category) { continue; }
		++categoryCount;
		if (active->m_key == sound.m_key) { ++sameSE; }
	}
	return categoryCount < limits[CategoryIndex(sound.m_category)]
		&& (sound.m_category != KdAudioCategory::SE || sameSE < m_limits.sameSE);
}

void KdAudioManager::StopBGM(float fadeOutSeconds)
{
	for (const auto& entry : m_playList)
	{
		if (entry.second->m_category == KdAudioCategory::BGM) { entry.second->FadeOut(fadeOutSeconds); }
	}
}

void KdAudioManager::StopAllSound()
{
	StopPlaylist();
	for (const auto& entry : m_playList) { entry.second->Stop(); }
	m_playList.clear();
}

void KdAudioManager::PauseAllSound()
{
	for (const auto& entry : m_playList) { entry.second->Pause(); }
}

void KdAudioManager::ResumeAllSound()
{
	for (const auto& entry : m_playList) { entry.second->Resume(); }
}

void KdAudioManager::SetMasterVolume(float volume)
{
	m_masterVolume = UnitVolume(volume);
	UpdateMix();
}

void KdSoundSettings::SetVolumePercent(float percent) { volume = UnitVolume(percent / 100.0f); }

void KdAudioManager::SetMasterVolumePercent(float percent) { SetMasterVolume(percent / 100.0f); }

void KdAudioManager::SetMasterMuted(bool muted)
{
	m_masterMuted = muted;
	UpdateMix();
}

void KdAudioManager::SetCategoryVolume(KdAudioCategory category, float volume)
{
	m_categoryVolumes.at(CategoryIndex(category)) = UnitVolume(volume);
	UpdateMix();
}

void KdAudioManager::SetCategoryVolumePercent(KdAudioCategory category, float percent)
{
	SetCategoryVolume(category, percent / 100.0f);
}

void KdAudioManager::SetCategoryMuted(KdAudioCategory category, bool muted)
{
	m_categoryMuted.at(CategoryIndex(category)) = muted;
	UpdateMix();
}

float KdAudioManager::CategoryGain(KdAudioCategory category) const
{
	const auto index = CategoryIndex(category);
	return m_categoryMuted[index] ? 0.0f : m_categoryVolumes[index];
}

void KdAudioManager::UpdateMix()
{
	// マスター音量は出力全体に適用し、各再生枠には素材ごとの音量とカテゴリ音量を反映する。
	if (m_audioEng) { m_audioEng->SetMasterVolume(m_masterMuted ? 0.0f : m_masterVolume); }
	for (const auto& entry : m_playList) { entry.second->ApplyVolume(); }
}

void KdAudioManager::SoundReset()
{
	StopAllSound();
	m_soundMap.clear();
}

void KdAudioManager::Release()
{
	m_debugSound.reset();
	SoundReset();
	// 古いハンドルを保持していても、終了後やエンジン再作成後にそこから再生できないようにする。
	m_engineLifetime.reset();
	m_audioEng.reset();
}

void KdAudioManager::LoadSoundAssets(std::initializer_list<std::string_view> fileNames)
{
	for (auto name : fileNames) { GetSound(name); }
}

std::shared_ptr<KdSoundEffect> KdAudioManager::GetSound(std::string_view name)
{
	if (!m_audioEng) { return nullptr; }
	const auto key = AssetKey(name);
	if (key.empty()) { return nullptr; }
	// 同じ素材の2件目以降はデータを共有する。再生位置や音量は各ハンドルに分けて持たせる。
	const auto found = m_soundMap.find(key);
	if (found != m_soundMap.end()) { return found->second; }

	auto sound = std::make_shared<KdSoundEffect>();
	if (!sound->Load(name, m_audioEng))
	{
		TraceAudio("Could not load WAV / Ogg Vorbis / MP3", name);
		return nullptr;
	}
	m_soundMap.emplace(key, sound);
	return sound;
}

bool KdSoundEffect::Load(std::string_view name, const std::unique_ptr<DirectX::AudioEngine>& engine)
{
	if (!engine) { return false; }
	try
	{
		const auto path = ToWide(name);
		const auto extension = Extension(path);
		if (extension == L".ogg" || extension == L".mp3")
		{
			m_soundEffect = LoadCompressed(engine.get(), path, extension);
		}
		else
		{
			// 元のWAV経路を残し、DirectXTKが対応していたWAVも引き続き再生する。
			m_soundEffect = std::make_unique<DirectX::SoundEffect>(engine.get(), path.c_str());
		}
		return m_soundEffect != nullptr;
	}
	catch (const std::exception&)
	{
		return false;
	}
}

std::unique_ptr<DirectX::SoundEffectInstance> KdSoundEffect::CreateInstance(DirectX::SOUND_EFFECT_INSTANCE_FLAGS flags)
{
	return m_soundEffect ? m_soundEffect->CreateInstance(flags) : nullptr;
}

KdSoundInstance::KdSoundInstance(const std::shared_ptr<KdSoundEffect>& soundEffect) : m_soundData(soundEffect) {}
KdSoundInstance::~KdSoundInstance() = default;

bool KdSoundInstance::CreateInstance()
{
	return CreateVoice(DirectX::SoundEffectInstance_Default);
}

bool KdSoundInstance::CreateVoice(DirectX::SOUND_EFFECT_INSTANCE_FLAGS flags)
{
	if (!m_soundData || (!m_name.empty() && m_engineLifetime.expired())) { return false; }
	auto* effect = m_soundData->GetEffect();
	if (!effect) { return false; }
	m_instance = std::make_unique<KdAudioVoice>(KdAudioManager::Instance().GetAudioEngine().get(), effect->GetFormat(), flags);
	return m_instance != nullptr;
}

void KdSoundInstance::Play(bool loop)
{
	Play(KdSoundOptions{ .loop = loop, .volume = m_options.volume, .pitchSemitones = GetPitchSemitones() });
}

void KdSoundInstance::Play(const KdSoundOptions& options)
{
	const bool managed = !m_name.empty();
	auto& audio = KdAudioManager::Instance();
	// 明示された値、素材ごとの保存値、既定値の順で設定を決定する。
	const auto resolved = audio.ResolveOptions(m_name, m_category, options);
	if (!resolved.loop && resolved.repeatCount <= 0) { return; }
	if (managed && (m_engineLifetime.expired() || !audio.CanStart(*this))) { return; }

	// 開始できる条件を確認したあと、以前の再生や繰り返し予約を片付ける。
	Stop();
	m_options = resolved;
	m_loop = resolved.loop;
	m_pitch = resolved.pitchSemitones / 12.0f;
	m_lastPosition = 0.0;
	// 1回目はここですぐ始める。m_playsLeft にはそのあとに鳴らす回数を入れる。
	m_playsLeft = m_loop ? 0 : m_options.repeatCount - 1;
	m_fadeDuration = m_options.fadeInSeconds;
	m_fadeGain = m_fadeStart = m_fadeDuration > 0.0f ? 0.0f : 1.0f;
	m_fadeTarget = 1.0f;
	m_fadeElapsed = 0.0f;
	try
	{
		if (!StartVoice()) { Stop(); return; }
		m_lastTick = Clock::now();
		if (managed) { audio.AddPlayList(shared_from_this()); }
	}
	catch (const std::exception& error)
	{
		Stop();
		TraceAudio(error.what(), m_name);
	}
}

bool KdSoundInstance::StartVoice(double seconds, bool paused)
{
	auto& audio = KdAudioManager::Instance();
	// BGMは必要な部分を読みながら再生する。SEとボイスはキャッシュからデータを取得する。
	if (m_category == KdAudioCategory::BGM)
	{
		m_stream = std::make_unique<KdAudioStream>(audio.m_audioEng.get(), m_name, m_loop);
		m_duration = m_stream->Duration();
		if (!m_stream->Start(m_options.volume * m_fadeGain * audio.CategoryGain(m_category), m_pitch, seconds, paused))
		{
			TraceAudio("Could not stream WAV / Ogg Vorbis / MP3", m_name);
			return false;
		}
	}
	else
	{
		if (!m_soundData && !m_name.empty()) { m_soundData = audio.GetSound(m_name); }
		if (!CreateInstance()) { return false; }
		auto* effect = m_soundData->GetEffect();
		const auto* format = effect->GetFormat();
		const auto rate = format->nSamplesPerSec;
		const auto total = static_cast<uint64_t>(effect->GetSampleDuration());
		m_duration = static_cast<double>(total) / rate;
		uint64_t frame = static_cast<uint64_t>(seconds * rate);
		// ADPCMは圧縮ブロックの先頭へ丸める。PCMでは1サンプル単位で移動する。
		if (format->wFormatTag == WAVE_FORMAT_ADPCM)
		{
			const auto block = reinterpret_cast<const ADPCMWAVEFORMAT*>(format)->wSamplesPerBlock;
			if (block != 0) { frame -= frame % block; }
		}
		if (frame >= total || total > UINT32_MAX) { return false; }
		XAUDIO2_BUFFER buffer{};
		XAUDIO2_BUFFER_WMA wma{};
#ifdef USING_XAUDIO2_9
		const bool isWma = effect->FillSubmitBuffer(buffer, wma);
		if (isWma && frame != 0) { return false; }
#else
		effect->FillSubmitBuffer(buffer);
		const bool isWma = false;
#endif
		const UINT32 loopStart = buffer.LoopBegin;
		const UINT32 loopEnd = buffer.LoopLength ? loopStart + buffer.LoopLength : static_cast<UINT32>(total);
		// 埋め込みループ領域があるWAVは、その領域を繰り返す。
		const UINT32 firstEnd = m_loop && frame < loopEnd ? loopEnd : static_cast<UINT32>(total);
		buffer.Flags = 0; // サンプルカウンターを維持し、終了はキューの残数で判断する。
		buffer.pContext = nullptr;
		buffer.LoopBegin = buffer.LoopLength = buffer.LoopCount = 0;
		buffer.PlayBegin = static_cast<UINT32>(frame);
		buffer.PlayLength = firstEnd - buffer.PlayBegin;
		m_instance->Submit(buffer, isWma ? &wma : nullptr);
		if (m_loop)
		{
			buffer.PlayBegin = buffer.LoopBegin = loopStart;
			buffer.PlayLength = buffer.LoopLength = loopEnd - loopStart;
			buffer.LoopCount = XAUDIO2_LOOP_INFINITE;
			m_instance->Submit(buffer, isWma ? &wma : nullptr);
		}
		m_instance->ConfigurePosition(static_cast<double>(frame) / rate, static_cast<double>(firstEnd) / rate,
			static_cast<double>(loopStart) / rate, static_cast<double>(loopEnd) / rate, m_loop);
		ApplyVolume();
		m_instance->SetPitch(m_pitch);
		ApplyPosition();
		m_instance->Start(paused);
	}
	m_phase = Phase::Playing;
	m_paused = paused;
	return true;
}

void KdSoundInstance::Tick(Clock::time_point now)
{
	// 一時停止中は再生位置に加えて、フェードと繰り返し間隔のカウントも進めない。
	if (m_phase == Phase::Stopped || m_paused) { return; }
	const float elapsed = std::chrono::duration<float>(now - m_lastTick).count();
	m_lastTick = now;

	if (m_fadeDuration > 0.0f)
	{
		// フェードの進行率を0～1に収め、開始時の倍率から目標の倍率まで直線的に変化させる。
		// フェードアウトの目標は0。そこまで到達したら再生枠も解放する。
		m_fadeElapsed += elapsed;
		const float progress = std::min(1.0f, m_fadeElapsed / m_fadeDuration);
		m_fadeGain = std::lerp(m_fadeStart, m_fadeTarget, progress);
		ApplyVolume();
		if (progress >= 1.0f)
		{
			m_fadeDuration = 0.0f;
			if (m_fadeTarget == 0.0f) { Stop(); return; }
		}
	}

	if (m_phase == Phase::Playing)
	{
		// BGMは空いた領域を補充する。再生が続く3D音には現在の位置関係を反映する。
		if (m_stream && !m_stream->Finished()) { m_stream->Pump(); }
		if (!VoiceFinished()) { ApplyPosition(); return; }
		// 1回分の再生が完了した。次の再生があっても、無音の間は再生枠を手放す。
		m_lastPosition = m_duration;
		ReleaseVoice();
		if (m_playsLeft == 0) { Stop(); m_lastPosition = m_duration; return; }
		m_phase = Phase::Interval;
		m_waitSeconds = m_options.intervalSeconds;
	}
	else
	{
		// 音が終わったのを確認した次のフレームから、無音時間を数える。
		m_waitSeconds -= elapsed;
	}

	// 待ち時間が0なら終了を検出したフレームで次を開始する。開始時に残り回数を減らす。
	if (m_waitSeconds > 0.0f) { return; }
	--m_playsLeft;
	if (!StartVoice()) { Stop(); }
}

bool KdSoundInstance::VoiceFinished()
{
	if (m_stream) { return m_stream->Finished(); }
	return !m_instance || m_instance->Finished();
}

void KdSoundInstance::ReleaseVoice()
{
	// 外部に再生ハンドルが残っていても、音を出すためのXAudio2の枠をここで手放す。
	m_stream.reset();
	m_instance.reset();
}

void KdSoundInstance::Stop()
{
	ReleaseVoice();
	m_lastPosition = 0.0;
	m_phase = Phase::Stopped;
	m_paused = false;
	m_playsLeft = 0;
	m_fadeDuration = 0.0f;
}

void KdSoundInstance::Pause()
{
	if (IsStopped() || m_paused) { return; }
	m_paused = true;
	if (m_stream) { m_stream->Pause(); }
	if (m_instance) { m_instance->Pause(); }
}

void KdSoundInstance::Resume()
{
	if (!m_paused) { return; }
	try
	{
		if (m_stream) { m_stream->Resume(); }
		if (m_instance) { m_instance->Resume(); }
		m_paused = false;
		// 再開時点を基準にし、一時停止していた時間が経過時間に加わるのを防ぐ。
		m_lastTick = Clock::now();
	}
	catch (const std::exception& error)
	{
		Stop();
		TraceAudio(error.what(), m_name);
	}
}

void KdSoundInstance::FadeOut(float seconds)
{
	if (IsStopped()) { return; }
	m_fadeDuration = PositiveSeconds(seconds);
	// 無音待機中は次の再生を取り消す。再生中は今の倍率から下げ、フェード中の音量の飛びを防ぐ。
	if (m_fadeDuration == 0.0f || m_phase == Phase::Interval) { Stop(); return; }
	m_playsLeft = 0;
	m_fadeStart = m_fadeGain;
	m_fadeTarget = 0.0f;
	m_fadeElapsed = 0.0f;
}

void KdSoundInstance::ApplyVolume()
{
	// 個別音量 × カテゴリ音量 × フェードの倍率。マスター音量はエンジン側で掛かる。
	const float categoryGain = m_name.empty() ? 1.0f : KdAudioManager::Instance().CategoryGain(m_category);
	const float gain = m_options.volume * categoryGain * m_fadeGain;
	if (m_stream) { m_stream->SetVolume(gain); }
	if (m_instance) { m_instance->SetVolume(gain); }
}

void KdSoundInstance::SetVolume(float volume)
{
	m_options.volume = UnitVolume(volume);
	ApplyVolume();
}

void KdSoundInstance::SetVolumePercent(float percent) { SetVolume(percent / 100.0f); }

void KdSoundInstance::SetPitch(float pitch)
{
	m_pitch = std::isfinite(pitch) ? std::clamp(pitch, -1.0f, 1.0f) : 0.0f;
	m_options.pitchSemitones = m_pitch * 12.0f;
	if (m_stream) { m_stream->SetPitch(m_pitch); }
	if (m_instance) { m_instance->SetPitch(m_pitch); }
	ApplyPosition();
}

void KdSoundInstance::SetPitchSemitones(float semitones) { SetPitch(semitones / 12.0f); }
void KdSoundInstance::SetPitchCents(float cents) { SetPitch(cents / 1200.0f); }

double KdSoundInstance::GetPlaybackPositionSeconds() const
{
	if (m_stream) { return m_stream->Position(); }
	if (m_instance) { return m_instance->Position(); }
	return m_lastPosition;
}

bool KdSoundInstance::SeekSeconds(double seconds)
{
	if (!std::isfinite(seconds) || m_phase != Phase::Playing || m_duration <= 0.0) { return false; }
	seconds = std::clamp(seconds, 0.0, m_duration);
	const bool paused = m_paused;
	try
	{
		// 再生枠を作り直して、先読み済みの音とサンプルカウンターをまとめてリセットする。
		ReleaseVoice();
		m_lastPosition = seconds;
		if (seconds >= m_duration)
		{
			if (m_loop) { seconds = 0.0; }
			else { m_paused = false; return true; }
		}
		if (!StartVoice(seconds, paused)) { Stop(); return false; }
		m_lastTick = Clock::now();
		return true;
	}
	catch (const std::exception& error)
	{
		Stop();
		TraceAudio(error.what(), m_name);
		return false;
	}
}

bool KdSoundInstance::IsPlaying()
{
	return m_phase == Phase::Playing && !m_paused && !VoiceFinished();
}

bool KdSoundInstance::IsPause()
{
	return m_paused;
}

bool KdSoundInstance::IsStopped()
{
	// 最後の音が鳴り終わった場合も true。次の再生が残っている間は管理対象に残す。
	return m_phase == Phase::Stopped
		|| (m_phase == Phase::Playing && !m_paused && m_playsLeft == 0 && VoiceFinished());
}

KdSoundInstance3D::KdSoundInstance3D(const std::shared_ptr<KdSoundEffect>& soundEffect,
	const DirectX::AudioListener& listener) : KdSoundInstance(soundEffect), m_ownerListener(listener) {}

bool KdSoundInstance3D::CreateInstance()
{
	const auto flags = DirectX::SoundEffectInstance_Use3D | DirectX::SoundEffectInstance_ReverbUseFilters;
	if (!CreateVoice(flags)) { return false; }
	const auto channels = m_instance->GetChannelCount();
	if (channels > 1) { m_emitter.EnableDefaultMultiChannel(channels); }
	return true;
}

void KdSoundInstance3D::SetPos(const Math::Vector3& pos)
{
	// 再生前に座標をセットした場合もエミッターに保持され、最初の再生から反映される。
	m_emitter.SetPosition(pos);
	ApplyPosition();
}

void KdSoundInstance3D::SetCurveDistanceScaler(float value)
{
	if (!std::isfinite(value) || value <= 0.0f) { return; }
	m_emitter.CurveDistanceScaler = value;
	ApplyPosition();
}

void KdSoundInstance3D::ApplyPosition()
{
	if (m_instance) { m_instance->Apply3D(m_ownerListener, m_emitter, false); }
}

namespace
{
	using Json = nlohmann::json;

	bool ValidLibraryName(std::string_view name)
	{
		if (name.empty() || name.size() > 255 || name.find_first_not_of(" \t\r\n") == std::string_view::npos) { return false; }
		for (unsigned char c : name) { if (c < 32 || c == 127) { return false; } }
		return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0) != 0;
	}

	KdSoundSettings MergeOptions(KdSoundSettings s, const KdSoundOptions& options)
	{
		if (options.loop) { s.loop = *options.loop; }
		if (options.repeatCount) { s.repeatCount = *options.repeatCount; }
		if (options.intervalSeconds) { s.intervalSeconds = *options.intervalSeconds; }
		if (options.volume) { s.volume = *options.volume; }
		if (options.fadeInSeconds) { s.fadeInSeconds = *options.fadeInSeconds; }
		if (options.pitchSemitones) { s.pitchSemitones = *options.pitchSemitones; }
		if (options.volumePercent) { s.volume = UnitVolume(*options.volumePercent / 100.0f); }
		return Sanitize(s);
	}

	KdSoundOptions AsOptions(const KdSoundSettings& value)
	{
		return { value.loop, value.repeatCount, value.intervalSeconds, value.volume, value.fadeInSeconds, value.pitchSemitones };
	}

	Json SettingsJson(const KdSoundSettings& s)
	{
		return { {"loop", s.loop}, {"repeatCount", s.repeatCount}, {"intervalSeconds", s.intervalSeconds},
			{"volume", s.volume}, {"fadeInSeconds", s.fadeInSeconds}, {"pitchSemitones", s.pitchSemitones} };
	}

	KdSoundSettings ReadSettings(const Json& j)
	{
		KdSoundSettings s;
		s.loop = j.at("loop").get<bool>();
		s.repeatCount = j.at("repeatCount").get<int>();
		s.intervalSeconds = j.at("intervalSeconds").get<float>();
		s.volume = j.at("volume").get<float>();
		s.fadeInSeconds = j.at("fadeInSeconds").get<float>();
		s.pitchSemitones = j.at("pitchSemitones").get<float>();
		if (s.repeatCount < 1 || !std::isfinite(s.volume) || s.volume < 0.0f || s.volume > 1.0f
			|| !std::isfinite(s.pitchSemitones) || std::abs(s.pitchSemitones) > 12.0f
			|| !std::isfinite(s.intervalSeconds) || s.intervalSeconds < 0.0f
			|| !std::isfinite(s.fadeInSeconds) || s.fadeInSeconds < 0.0f)
		{
			throw std::runtime_error("Invalid audio settings values");
		}
		return s;
	}
}

KdSoundSettings KdAudioManager::GetAssetSettings(std::string_view name, KdAudioCategory category) const
{
	const auto found = m_presets.find(AssetKey(name));
	if (found != m_presets.end()) { return found->second.settings; }
	KdSoundSettings settings;
	settings.loop = category == KdAudioCategory::BGM;
	return settings;
}

KdSoundSettings KdAudioManager::ResolveOptions(std::string_view name, KdAudioCategory category, const KdSoundOptions& options) const
{
	return MergeOptions(GetAssetSettings(name, category), options);
}

void KdAudioManager::SetAssetSettings(std::string_view name, const KdSoundSettings& settings)
{
	const auto key = AssetKey(name);
	if (key.empty()) { return; }
	auto value = Sanitize(settings);
	value.repeatCount = std::max(1, value.repeatCount);
	m_presets[key] = { std::string(name), value };
}

bool KdAudioManager::SaveSettings(std::string_view fileName)
{
	std::filesystem::path temporary;
	try
	{
		Json assets = Json::array();
		for (const auto& entry : m_presets)
		{
			auto j = SettingsJson(entry.second.settings);
			// JSONの文字列はUTF-8。ゲームのパス文字列を変換して日本語ファイル名も保存する。
			j["file"] = wide_to_utf8(ToWide(entry.second.name));
			assets.push_back(std::move(j));
		}
		Json named = Json::array();
		for (const auto& [name, preset] : m_namedPresets)
		{
			auto j = SettingsJson(preset.settings);
			j["name"] = name;
			j["file"] = wide_to_utf8(ToWide(preset.file));
			j["category"] = CategoryIndex(preset.category);
			named.push_back(std::move(j));
		}
		Json lists = Json::array();
		for (const auto& [name, list] : m_playlists)
		{
			lists.push_back({ {"name", name}, {"loop", list.loop}, {"presets", list.presets} });
		}
		const Json root{ {"version", 2}, {"assets", assets}, {"namedPresets", named}, {"playlists", lists}, {"masterVolume", m_masterVolume},
			{"masterMuted", m_masterMuted}, {"categoryVolumes", m_categoryVolumes}, {"categoryMuted", m_categoryMuted} };
		const std::filesystem::path target(ToWide(fileName));
		if (target.empty()) { return false; }
		if (target.has_parent_path()) { std::filesystem::create_directories(target.parent_path()); }
		temporary = target;
		temporary += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
		{
			std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
			output << root.dump(2) << '\n';
			output.flush();
			if (!output) { throw std::runtime_error("Could not write audio settings"); }
			output.close();
			if (!output) { throw std::runtime_error("Could not close audio settings"); }
		}
		// 最後まで書き込めた場合に保存ファイルを差し替える。
		if (!MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		{
			throw std::runtime_error("Could not replace audio settings file");
		}
		m_debugMessage = "Saved " + std::string(fileName);
		return true;
	}
	catch (const std::exception& error)
	{
		std::error_code ignored;
		if (!temporary.empty()) { std::filesystem::remove(temporary, ignored); }
		m_debugMessage = error.what();
		return false;
	}
}

bool KdAudioManager::LoadSettings(std::string_view fileName)
{
	try
	{
		const std::filesystem::path path(ToWide(fileName));
		if (std::filesystem::file_size(path) > 8 * 1024 * 1024) { throw std::runtime_error("Audio settings file too large"); }
		std::ifstream input(path, std::ios::binary);
		if (!input) { throw std::runtime_error("Could not open audio settings"); }
		const auto j = Json::parse(input);
		const int version = j.at("version").get<int>();
		if ((version != 1 && version != 2) || !j.at("assets").is_array()) { throw std::runtime_error("Unsupported audio settings"); }
		auto master = j.at("masterVolume").get<float>();
		const auto masterMuted = j.at("masterMuted").get<bool>();
		const auto volumes = j.at("categoryVolumes").get<std::array<float, 3>>();
		const auto muted = j.at("categoryMuted").get<std::array<bool, 3>>();
		if (!std::isfinite(master) || master < 0.0f || master > 1.0f) { throw std::runtime_error("Invalid master volume"); }
		for (float v : volumes)
		{
			if (!std::isfinite(v) || v < 0.0f || v > 1.0f) { throw std::runtime_error("Invalid category volume"); }
		}
		std::unordered_map<std::wstring, Preset> presets;
		for (const auto& asset : j.at("assets"))
		{
			const auto name = wide_to_sjis(utf8_to_wide(asset.at("file").get<std::string>()));
			const auto key = AssetKey(name);
			if (key.empty() || !presets.emplace(key, Preset{ name, ReadSettings(asset) }).second)
			{
				throw std::runtime_error("Invalid or duplicate audio asset");
			}
		}
		std::map<std::string, KdNamedSound> named;
		std::map<std::string, KdAudioPlaylist> lists;
		if (version == 2)
		{
			if (!j.at("namedPresets").is_array() || !j.at("playlists").is_array()) { throw std::runtime_error("Invalid audio library"); }
			for (const auto& item : j.at("namedPresets"))
			{
				const auto name = item.at("name").get<std::string>();
				const int category = item.at("category").get<int>();
				KdNamedSound preset{ wide_to_sjis(utf8_to_wide(item.at("file").get<std::string>())),
					static_cast<KdAudioCategory>(category), ReadSettings(item) };
				if (!ValidLibraryName(name) || category < 0 || category >= 3 || AssetKey(preset.file).empty()
					|| !named.emplace(name, std::move(preset)).second) { throw std::runtime_error("Invalid named sound setting"); }
			}
			for (const auto& item : j.at("playlists"))
			{
				const auto name = item.at("name").get<std::string>();
				KdAudioPlaylist list{ item.at("presets").get<std::vector<std::string>>(), item.at("loop").get<bool>() };
				for (const auto& preset : list.presets)
				{
					if (named.count(preset) == 0) { throw std::runtime_error("Playlist references an unknown preset"); }
				}
				if (!ValidLibraryName(name) || !lists.emplace(name, std::move(list)).second) { throw std::runtime_error("Invalid playlist"); }
			}
		}
		// 全項目の検証後にまとめて入れ替える。不正なJSONの途中まで設定が反映されるのを防ぐ。
		StopPlaylist();
		m_presets = std::move(presets);
		m_namedPresets = std::move(named);
		m_playlists = std::move(lists);
		m_debugPlaylist = m_playlists.empty() ? std::string() : m_playlists.begin()->first;
		m_debugPlaylistItem = -1;
		m_debugPreset = m_namedPresets.empty() ? std::string() : m_namedPresets.begin()->first;
		m_masterVolume = master;
		m_masterMuted = masterMuted;
		m_categoryVolumes = volumes;
		m_categoryMuted = muted;
		UpdateMix();
		for (const auto& entry : m_playList)
		{
			auto found = m_presets.find(entry.second->m_key);
			if (found == m_presets.end()) { continue; }
			entry.second->SetVolume(found->second.settings.volume);
			entry.second->SetPitchSemitones(found->second.settings.pitchSemitones);
		}
		if (m_debugSound)
		{
			const auto selected = GetNamedPreset(m_debugSound->m_presetName);
			m_debugSettings = selected ? selected->settings : GetAssetSettings(m_debugSound->m_name, m_debugSound->m_category);
			m_debugSound->SetVolume(m_debugSettings.volume);
			m_debugSound->SetPitchSemitones(m_debugSettings.pitchSemitones);
		}
		m_debugMessage = "Loaded " + std::string(fileName);
		return true;
	}
	catch (const std::exception& error) { m_debugMessage = error.what(); return false; }
}

void KdAudioManager::ShowDebugWindow()
{
	if (!ImGui::GetCurrentContext()) { return; }
	// 押したフレームだけ切り替える。キーを押し続けても開閉を繰り返さない。
	if (ImGui::IsKeyPressed(ImGuiKey_F8, false)) { m_debugVisible = !m_debugVisible; }
	if (!m_debugVisible) { return; }
	ShowPlaylistWindow();
	if (!m_debugSound && !m_playList.empty())
	{
		SelectDebugSound(m_playList.begin()->second);
	}
	ImGui::SetNextWindowPos(ImVec2(410, 20), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(680, 760), ImGuiCond_FirstUseEver);
	if (!ImGui::Begin(KD_AUDIO_TEXT("音声調整 (F8)"), &m_debugVisible)) { ImGui::End(); return; }
	float master = m_masterVolume;
	if (VolumePercentControl(KD_AUDIO_TEXT("全体音量"), master)) { SetMasterVolume(master); }
	bool masterMuted = m_masterMuted;
	if (ImGui::Checkbox(KD_AUDIO_TEXT("全体ミュート"), &masterMuted)) { SetMasterMuted(masterMuted); }
	const char* categories[] = { "BGM", "SE", KD_AUDIO_TEXT("ボイス") };
	for (size_t i = 0; i < 3; ++i)
	{
		ImGui::PushID(static_cast<int>(i));
		float volume = m_categoryVolumes[i];
		bool muted = m_categoryMuted[i];
		if (VolumePercentControl(categories[i], volume, 65.0f)) { SetCategoryVolume(static_cast<KdAudioCategory>(i), volume); }
		ImGui::SameLine();
		if (ImGui::Checkbox(KD_AUDIO_TEXT("消音"), &muted)) { SetCategoryMuted(static_cast<KdAudioCategory>(i), muted); }
		ImGui::PopID();
	}
	ImGui::Separator();
	ImGui::TextUnformatted(KD_AUDIO_TEXT("操作する音を選択"));
	ImGui::BeginChild("voices", ImVec2(0, 75), true);
	for (const auto& entry : m_playList)
	{
		const auto& sound = entry.second;
		ImGui::PushID(sound.get());
		const auto label = std::string(categories[CategoryIndex(sound->m_category)]) + " | " + wide_to_utf8(ToWide(sound->m_name));
		if (ImGui::Selectable(label.c_str(), m_debugSound == sound))
		{
			SelectDebugSound(sound);
		}
		ImGui::PopID();
	}
	ImGui::EndChild();
	if (m_debugSound)
	{
		auto& sound = *m_debugSound;
		m_debugSettings.volume = sound.GetVolume();
		m_debugSettings.pitchSemitones = sound.GetPitchSemitones();
		const auto name = wide_to_utf8(ToWide(sound.m_name));
		ImGui::TextUnformatted(name.c_str());
		const auto* state = sound.IsPause() ? KD_AUDIO_TEXT("一時停止中") : sound.IsStopped() ? KD_AUDIO_TEXT("停止")
			: sound.IsPlaying() ? KD_AUDIO_TEXT("再生中") : KD_AUDIO_TEXT("繰り返し待機中");
		ImGui::TextUnformatted(state);
		// 操作ボタンの下に再生バーを置く。離したときに1回だけシークする。
		if (ImGui::Button(KD_AUDIO_TEXT("一時停止"))) { sound.Pause(); }
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("再開"))) { sound.Resume(); }
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("停止")))
		{
			if (m_playlistSound == m_debugSound) { StopPlaylist(); }
			else { sound.Stop(); }
		}
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("先頭から再生")))
		{
			if (m_playlistSound == m_debugSound) { StopPlaylist(); }
			sound.Play(AsOptions(m_debugSettings));
		}
		const auto position = sound.GetPlaybackPositionSeconds();
		const auto duration = sound.GetDurationSeconds();
		ImGui::BeginDisabled(sound.m_phase != KdSoundInstance::Phase::Playing || duration <= 0.0);
		ImGui::SetNextItemWidth(-1.0f);
		ImGui::SliderFloat("##position", &m_debugSeek, 0.0f, static_cast<float>(duration), "%.2f s", ImGuiSliderFlags_AlwaysClamp);
		if (ImGui::IsItemDeactivatedAfterEdit() && !sound.SeekSeconds(m_debugSeek)) { m_debugMessage = "Seek failed"; }
		if (!ImGui::IsItemActive()) { m_debugSeek = static_cast<float>(sound.GetPlaybackPositionSeconds()); }
		ImGui::EndDisabled();
		if (ImGui::IsItemHovered()) { ImGui::SetTooltip("%.2f s", m_debugSeek); }
		ImGui::Text("%02d:%05.2f / %02d:%05.2f", static_cast<int>(position / 60), std::fmod(position, 60.0),
			static_cast<int>(duration / 60), std::fmod(duration, 60.0));
		if (VolumePercentControl(KD_AUDIO_TEXT("音量"), m_debugSettings.volume)) { sound.SetVolume(m_debugSettings.volume); }
		float cents = m_debugSettings.pitchSemitones * 100.0f;
		if (ImGui::SliderFloat(KD_AUDIO_TEXT("ピッチ (cent)"), &cents, -1200.0f, 1200.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp))
		{
			m_debugSettings.pitchSemitones = cents / 100.0f;
			sound.SetPitchCents(cents);
		}
		if (ImGui::InputFloat(KD_AUDIO_TEXT("ピッチ数値 (cent)"), &cents, 1.0f, 10.0f, "%.2f"))
		{
			sound.SetPitchCents(cents);
			m_debugSettings.pitchSemitones = sound.GetPitchSemitones();
		}
		ImGui::Checkbox(KD_AUDIO_TEXT("ループ"), &m_debugSettings.loop);
		if (ImGui::InputInt(KD_AUDIO_TEXT("合計再生回数"), &m_debugSettings.repeatCount)) { m_debugSettings.repeatCount = std::max(1, m_debugSettings.repeatCount); }
		ImGui::InputFloat(KD_AUDIO_TEXT("無音間隔 (秒)"), &m_debugSettings.intervalSeconds, 0.1f, 1.0f, "%.2f");
		ImGui::InputFloat(KD_AUDIO_TEXT("フェードイン (秒)"), &m_debugSettings.fadeInSeconds, 0.1f, 1.0f, "%.2f");
		m_debugSettings = Sanitize(m_debugSettings);
		ImGui::TextUnformatted(KD_AUDIO_TEXT("ループ・回数・間隔・フェード時間は次の再生から反映"));
		ImGui::Separator();
		ImGui::InputText(KD_AUDIO_TEXT("設定名"), m_debugPresetName.data(), m_debugPresetName.size());
		if (ImGui::Button(KD_AUDIO_TEXT("名前付きで保存")))
		{
			if (SetNamedPreset(m_debugPresetName.data(), { sound.m_name, sound.m_category, m_debugSettings }))
			{
				m_debugPreset = m_debugPresetName.data();
				sound.m_presetName = m_debugPreset;
				SaveSettings();
			}
		}
		ImGui::SameLine();
		ImGui::TextUnformatted(KD_AUDIO_TEXT("同じ名前は更新"));
	}
	if (ImGui::Button(KD_AUDIO_TEXT("設定を保存")))
	{
		if (m_debugSound) { SetAssetSettings(m_debugSound->m_name, m_debugSettings); }
		SaveSettings();
	}
	ImGui::SameLine();
	if (ImGui::Button(KD_AUDIO_TEXT("設定を読み込み"))) { LoadSettings(); }
	ImGui::TextWrapped("%s", m_debugMessage.c_str());
	ImGui::End();
}

bool KdAudioManager::SetNamedPreset(std::string_view name, const KdNamedSound& preset)
{
	if (!ValidLibraryName(name) || preset.file.empty() || CategoryIndex(preset.category) >= 3)
	{
		m_debugMessage = KD_AUDIO_TEXT("設定名・音源・分類を確認してください。");
		return false;
	}
	try
	{
		if (AssetKey(preset.file).empty()) { return false; }
		auto value = preset;
		value.settings = Sanitize(value.settings);
		value.settings.repeatCount = std::max(1, value.settings.repeatCount);
		m_namedPresets[std::string(name)] = std::move(value);
		return true;
	}
	catch (const std::exception& error) { m_debugMessage = error.what(); return false; }
}

std::optional<KdNamedSound> KdAudioManager::GetNamedPreset(std::string_view name) const
{
	const auto it = m_namedPresets.find(std::string(name));
	if (it == m_namedPresets.end()) { return std::nullopt; }
	return it->second;
}

std::vector<std::string> KdAudioManager::GetPresetNames() const
{
	std::vector<std::string> names;
	for (const auto& entry : m_namedPresets) { names.push_back(entry.first); }
	return names;
}

bool KdAudioManager::RemoveNamedPreset(std::string_view name)
{
	for (const auto& entry : m_playlists)
	{
		const auto& sounds = entry.second.presets;
		if (std::find(sounds.begin(), sounds.end(), name) != sounds.end())
		{
			m_debugMessage = KD_AUDIO_TEXT("再生リストからこの設定を外してから削除してください。");
			return false;
		}
	}
	return m_namedPresets.erase(std::string(name)) != 0;
}

std::shared_ptr<KdSoundInstance> KdAudioManager::PlayPreset(std::string_view name, const KdSoundOptions& options)
{
	const auto preset = GetNamedPreset(name);
	if (!preset) { m_debugMessage = KD_AUDIO_TEXT("名前付き設定が見つかりません。"); return nullptr; }
	auto sound = Play2D(preset->file, preset->category, AsOptions(MergeOptions(preset->settings, options)));
	if (sound) { sound->m_presetName = name; }
	return sound;
}

bool KdAudioManager::CreatePlaylist(std::string_view name)
{
	if (!ValidLibraryName(name)) { m_debugMessage = KD_AUDIO_TEXT("再生リスト名を入力してください。"); return false; }
	if (!m_playlists.emplace(std::string(name), KdAudioPlaylist{}).second)
	{
		m_debugMessage = KD_AUDIO_TEXT("同じ名前の再生リストがあります。");
		return false;
	}
	m_debugPlaylist = name;
	m_debugPlaylistItem = -1;
	return true;
}

bool KdAudioManager::RemovePlaylist(std::string_view name)
{
	const std::string key(name);
	if (m_playlistName == key) { StopPlaylist(); }
	if (m_playlists.erase(key) == 0) { return false; }
	if (m_debugPlaylist == key) { m_debugPlaylist.clear(); m_debugPlaylistItem = -1; }
	return true;
}

std::optional<KdAudioPlaylist> KdAudioManager::GetPlaylist(std::string_view name) const
{
	const auto it = m_playlists.find(std::string(name));
	if (it == m_playlists.end()) { return std::nullopt; }
	return it->second;
}

std::vector<std::string> KdAudioManager::GetPlaylistNames() const
{
	std::vector<std::string> names;
	for (const auto& entry : m_playlists) { names.push_back(entry.first); }
	return names;
}

bool KdAudioManager::AddToPlaylist(std::string_view listName, std::string_view presetName)
{
	auto list = m_playlists.find(std::string(listName));
	if (list == m_playlists.end() || !GetNamedPreset(presetName)) { return false; }
	list->second.presets.emplace_back(presetName);
	return true;
}

bool KdAudioManager::AddPlaylistFile(std::string_view listName, std::string_view file, KdAudioCategory category)
{
	if (!GetPlaylist(listName)) { return false; }
	try
	{
		const auto key = AssetKey(file);
		const auto base = wide_to_utf8(std::filesystem::path(ToWide(file)).stem().wstring());
		std::string name = base;
		// 同じファイル名でもフォルダーや分類が違う場合は別名にする。
		// ユーザーが作った高音・低音などの別設定とは区別して登録する。
		for (size_t suffix = 2; ; ++suffix)
		{
			const auto existing = GetNamedPreset(name);
			if (!existing)
			{
				if (!SetNamedPreset(name, { std::string(file), category, GetAssetSettings(file, category) })) { return false; }
				break;
			}
			if (AssetKey(existing->file) == key && existing->category == category) { break; }
			name = base + "_" + std::to_string(suffix);
		}
		m_debugPreset = name;
		return AddToPlaylist(listName, name);
	}
	catch (const std::exception& error) { m_debugMessage = error.what(); return false; }
}

bool KdAudioManager::RemovePlaylistItem(std::string_view name, size_t index)
{
	auto list = m_playlists.find(std::string(name));
	if (list == m_playlists.end() || index >= list->second.presets.size()) { return false; }
	list->second.presets.erase(list->second.presets.begin() + index);
	return true;
}

bool KdAudioManager::MovePlaylistItem(std::string_view name, size_t from, size_t to)
{
	auto list = m_playlists.find(std::string(name));
	if (list == m_playlists.end() || from >= list->second.presets.size() || to >= list->second.presets.size()) { return false; }
	auto& sounds = list->second.presets;
	auto sound = sounds[from];
	sounds.erase(sounds.begin() + from);
	sounds.insert(sounds.begin() + to, std::move(sound));
	return true;
}

bool KdAudioManager::SetPlaylistLoop(std::string_view name, bool loop)
{
	auto list = m_playlists.find(std::string(name));
	if (list == m_playlists.end()) { return false; }
	list->second.loop = loop;
	if (m_playlistActive && m_playlistName == name) { m_playlistLoop = loop; }
	return true;
}

void KdAudioManager::SelectDebugSound(const std::shared_ptr<KdSoundInstance>& sound, std::string_view preset)
{
	if (!sound) { return; }
	if (m_debugSound) { SetAssetSettings(m_debugSound->m_name, m_debugSettings); }
	m_debugSound = sound;
	m_debugSettings = sound->m_options;
	m_debugSeek = static_cast<float>(sound->GetPlaybackPositionSeconds());
	// リスト上の名前はUTF-8のまま入力欄へ渡す。
	std::string title(preset);
	if (title.empty()) { title = sound->m_presetName; }
	if (title.empty()) { title = wide_to_utf8(std::filesystem::path(ToWide(sound->m_name)).stem().wstring()); }
	if (m_namedPresets.count(title) != 0) { m_debugPreset = title; }
	std::snprintf(m_debugPresetName.data(), m_debugPresetName.size(), "%s", title.c_str());
}

bool KdAudioManager::PlayPlaylist(std::string_view name, std::optional<bool> loop, size_t startIndex)
{
	const auto list = GetPlaylist(name);
	if (!list || startIndex >= list->presets.size()) { m_debugMessage = KD_AUDIO_TEXT("再生リストに音源を追加してください。"); return false; }
	std::vector<KdNamedSound> queue;
	for (const auto& presetName : list->presets)
	{
		const auto sound = GetNamedPreset(presetName);
		if (!sound) { return false; }
		queue.push_back(*sound);
	}
	StopPlaylist();
	m_playlistQueue = std::move(queue);
	m_playlistQueueNames = list->presets;
	m_playlistName = name;
	m_playlistLoop = loop.value_or(list->loop);
	m_playlistActive = true;
	return StartPlaylistItem(startIndex);
}

bool KdAudioManager::StartPlaylistItem(size_t index)
{
	if (m_playlistSound) { m_playlistSound->Stop(); m_playlistSound.reset(); }
	// 読めない素材を飛ばす。全項目が失敗しても最大1周で停止する。
	for (size_t tried = 0; tried < m_playlistQueue.size(); ++tried, ++index)
	{
		if (index >= m_playlistQueue.size())
		{
			if (!m_playlistLoop) { break; }
			index = 0;
		}
		auto options = m_playlistQueue[index].settings;
		options.loop = false; // 次の音へ進めるよう、項目ごとは有限再生にする。
		const auto& entry = m_playlistQueue[index];
		auto sound = Play2D(entry.file, entry.category, AsOptions(options));
		if (!sound) { m_debugMessage = KD_AUDIO_TEXT("再生できない音源をスキップしました。"); continue; }
		m_playlistSound = sound;
		sound->m_presetName = m_playlistQueueNames[index];
		m_playlistIndex = index;
		SelectDebugSound(sound, m_playlistQueueNames[index]);
		return true;
	}
	StopPlaylist();
	return false;
}

void KdAudioManager::UpdatePlaylist()
{
	if (m_playlistActive && m_playlistSound && m_playlistSound->IsStopped()) { StartPlaylistItem(m_playlistIndex + 1); }
}

void KdAudioManager::StopPlaylist()
{
	m_playlistActive = false;
	if (m_playlistSound) { m_playlistSound->Stop(); }
	m_playlistSound.reset();
}

void KdAudioManager::PausePlaylist() { if (m_playlistSound) { m_playlistSound->Pause(); } }
void KdAudioManager::ResumePlaylist() { if (m_playlistSound) { m_playlistSound->Resume(); } }

bool KdAudioManager::NextPlaylist()
{
	if (!m_playlistActive) { return false; }
	const bool paused = m_playlistSound && m_playlistSound->IsPause();
	const bool success = StartPlaylistItem(m_playlistIndex + 1);
	if (success && paused) { PausePlaylist(); }
	return success;
}

bool KdAudioManager::PreviousPlaylist()
{
	if (!m_playlistActive) { return false; }
	const bool paused = m_playlistSound && m_playlistSound->IsPause();
	size_t previous = m_playlistIndex == 0 ? 0 : m_playlistIndex - 1;
	if (m_playlistIndex == 0 && m_playlistLoop) { previous = m_playlistQueue.size() - 1; }
	const bool success = StartPlaylistItem(previous);
	if (success && paused) { PausePlaylist(); }
	return success;
}

void KdAudioManager::ShowPlaylistWindow()
{
	if (!m_debugVisible || !ImGui::GetCurrentContext()) { return; }
	if (m_playlists.count(m_debugPlaylist) == 0 && !m_playlists.empty()) { m_debugPlaylist = m_playlists.begin()->first; }
	if (m_namedPresets.count(m_debugPreset) == 0 && !m_namedPresets.empty()) { m_debugPreset = m_namedPresets.begin()->first; }
	ImGui::SetNextWindowPos(ImVec2(10, 300), ImGuiCond_FirstUseEver);
	ImGui::SetNextWindowSize(ImVec2(390, std::max(300.0f, ImGui::GetIO().DisplaySize.y - 310.0f)), ImGuiCond_FirstUseEver);
	if (!ImGui::Begin(KD_AUDIO_TEXT("再生リスト (F8)"), &m_debugVisible)) { ImGui::End(); return; }
	ImGui::SetNextItemWidth(-105.0f);
	if (ImGui::BeginCombo("##lists", m_debugPlaylist.empty() ? KD_AUDIO_TEXT("再生リストを選択") : m_debugPlaylist.c_str()))
	{
		for (const auto& entry : m_playlists)
		{
			if (ImGui::Selectable(entry.first.c_str(), m_debugPlaylist == entry.first)) { m_debugPlaylist = entry.first; m_debugPlaylistItem = -1; }
		}
		ImGui::EndCombo();
	}
	ImGui::SameLine();
	if (ImGui::Button(KD_AUDIO_TEXT("リスト削除"))) { RemovePlaylist(m_debugPlaylist); }
	ImGui::SetNextItemWidth(-60.0f);
	ImGui::InputTextWithHint("##new_list", KD_AUDIO_TEXT("新しいリスト名"), m_debugNewPlaylist.data(), m_debugNewPlaylist.size());
	ImGui::SameLine();
	if (ImGui::Button(KD_AUDIO_TEXT("作成")))
	{
		if (CreatePlaylist(m_debugNewPlaylist.data())) { m_debugNewPlaylist.fill(0); }
	}
	ImGui::SetNextItemWidth(-190.0f);
	if (ImGui::BeginCombo("##presets", m_debugPreset.empty() ? KD_AUDIO_TEXT("名前付き設定を選択") : m_debugPreset.c_str()))
	{
		for (const auto& entry : m_namedPresets)
		{
			if (ImGui::Selectable(entry.first.c_str(), m_debugPreset == entry.first)) { m_debugPreset = entry.first; }
		}
		ImGui::EndCombo();
	}
	ImGui::SameLine();
	if (ImGui::Button(KD_AUDIO_TEXT("追加"))) { AddToPlaylist(m_debugPlaylist, m_debugPreset); }
	ImGui::SameLine();
	if (ImGui::Button(KD_AUDIO_TEXT("試聴")))
	{
		StopPlaylist();
		SelectDebugSound(PlayPreset(m_debugPreset), m_debugPreset);
	}
	ImGui::SameLine();
	if (ImGui::Button(KD_AUDIO_TEXT("設定削除"))) { RemoveNamedPreset(m_debugPreset); }

	auto list = GetPlaylist(m_debugPlaylist);
	if (list)
	{
		bool loop = list->loop;
		if (ImGui::Checkbox(KD_AUDIO_TEXT("全体ループ"), &loop)) { SetPlaylistLoop(m_debugPlaylist, loop); }
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("リストを保存"))) { SaveSettings(); }
		if (ImGui::Button(KD_AUDIO_TEXT("連続再生")))
		{
			const size_t start = m_debugPlaylistItem < 0 ? 0 : static_cast<size_t>(m_debugPlaylistItem);
			PlayPlaylist(m_debugPlaylist, std::nullopt, start);
		}
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("前へ"))) { PreviousPlaylist(); }
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("次へ"))) { NextPlaylist(); }
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("リスト停止"))) { StopPlaylist(); }
	}
	if (m_playlistActive)
	{
		const char* state = m_playlistSound && m_playlistSound->IsPause() ? KD_AUDIO_TEXT("一時停止中") : KD_AUDIO_TEXT("再生中");
		ImGui::TextColored(ImVec4(.25f, .95f, .5f, 1), "%s %s", state, m_playlistQueueNames[m_playlistIndex].c_str());
		const size_t next = m_playlistIndex + 1;
		const char* nextName = next < m_playlistQueueNames.size() ? m_playlistQueueNames[next].c_str()
			: m_playlistLoop ? m_playlistQueueNames.front().c_str() : KD_AUDIO_TEXT("リストの最後");
		ImGui::Text("%s %s", KD_AUDIO_TEXT("次に再生"), nextName);
	}
	else { ImGui::TextUnformatted(KD_AUDIO_TEXT("項目をダブルクリックすると、その位置から再生")); }
	ImGui::Separator();
	ImGui::BeginChild("playlist_items", ImVec2(0, -36), true);
	if (list)
	{
		for (size_t i = 0; i < list->presets.size(); ++i)
		{
			const auto& name = list->presets[i];
			const auto preset = GetNamedPreset(name);
			if (!preset) { continue; }
			const bool current = m_playlistActive && m_playlistName == m_debugPlaylist && m_playlistIndex == i
				&& m_playlistQueueNames[m_playlistIndex] == name;
			ImGui::PushID(static_cast<int>(i));
			const auto position = ImGui::GetCursorScreenPos();
			if (ImGui::Selectable("##track", m_debugPlaylistItem == static_cast<int>(i), ImGuiSelectableFlags_AllowDoubleClick, ImVec2(0, 44)))
			{
				m_debugPlaylistItem = static_cast<int>(i);
				m_debugPreset = name;
				if (ImGui::IsMouseDoubleClicked(0)) { PlayPlaylist(m_debugPlaylist, std::nullopt, i); }
			}
			auto* draw = ImGui::GetWindowDrawList();
			const auto color = current ? IM_COL32(70, 230, 120, 255) : ImGui::GetColorU32(ImGuiCol_Text);
			draw->AddText(ImVec2(position.x + 5, position.y + 3), color, current ? ">" : " ");
			draw->AddText(ImVec2(position.x + 22, position.y + 2), color, name.c_str());
			const char* category[] = { "BGM", "SE", KD_AUDIO_TEXT("ボイス") };
			const auto detail = std::string(category[CategoryIndex(preset->category)]) + " | "
				+ wide_to_utf8(std::filesystem::path(ToWide(preset->file)).filename().wstring());
			draw->AddText(ImVec2(position.x + 22, position.y + 23), ImGui::GetColorU32(ImGuiCol_TextDisabled), detail.c_str());
			ImGui::PopID();
		}
	}
	else { ImGui::TextWrapped("%s", KD_AUDIO_TEXT("名前を入力してリストを作成し、名前付き設定を追加してください。")); }
	ImGui::EndChild();
	if (list && m_debugPlaylistItem >= 0 && static_cast<size_t>(m_debugPlaylistItem) < list->presets.size())
	{
		const auto index = static_cast<size_t>(m_debugPlaylistItem);
		if (ImGui::Button(KD_AUDIO_TEXT("上へ")) && index > 0)
		{
			MovePlaylistItem(m_debugPlaylist, index, index - 1); --m_debugPlaylistItem;
		}
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("下へ")) && index + 1 < list->presets.size())
		{
			MovePlaylistItem(m_debugPlaylist, index, index + 1); ++m_debugPlaylistItem;
		}
		ImGui::SameLine();
		if (ImGui::Button(KD_AUDIO_TEXT("項目を外す"))) { RemovePlaylistItem(m_debugPlaylist, index); m_debugPlaylistItem = -1; }
	}
	ImGui::End();
}
