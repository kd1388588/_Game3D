#pragma once

#include <Audio.h>
#include <array>
#include <chrono>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class KdSoundEffect;
class KdSoundInstance;
class KdSoundInstance3D;
class KdAudioStream;
class KdAudioVoice;

// BGM・効果音・セリフを別々に音量調整するための分類。
// 従来の Play() と Play3D() は SE に分類される。
enum class KdAudioCategory { BGM, SE, Voice };

// 再生1件分の設定。たとえば repeatCount を3、intervalSeconds を0.5にすると、
// 「再生 → 0.5秒待つ → 再生 → 0.5秒待つ → 再生」の順になる。
// PlayBGM() で回数を指定するときは loop = false も指定する。
struct KdSoundOptions
{
	std::optional<bool> loop;             // 保存値もない場合はBGMだけループ。true は無限ループ。
	std::optional<int> repeatCount;       // 最初の再生を含む合計回数。既定は1。
	std::optional<float> intervalSeconds; // 前の再生が終わってから次までの秒数。既定は0。
	std::optional<float> volume;          // 0.0～1.0。既定は1。
	std::optional<float> fadeInSeconds;   // 開始時のフェード時間。既定は0。
	std::optional<float> pitchSemitones;  // -12～12半音。小数可。既定は0。
	std::optional<float> volumePercent;   // 0～100%。100が標準。volumeも指定した場合はこちらを優先する。
};

// 省略項目を保存済みの値、次に既定値で補った結果。ImGuiとJSONもこの形で扱う。
struct KdSoundSettings
{
	bool loop = false;
	int repeatCount = 1;
	float intervalSeconds = 0.0f;
	float volume = 1.0f;
	float fadeInSeconds = 0.0f;
	float pitchSemitones = 0.0f;
	// 名前付き設定をコードから作る場合も百分率で指定できる。
	void SetVolumePercent(float percent);
	float GetVolumePercent() const { return volume * 100.0f; }
};

// 同じファイルでも「通常」「高音」などの名前を付け、別の設定として登録できる。
// 設定名と再生リスト名はUTF-8。ファイルパスは従来どおりゲームの文字列形式を使う。
struct KdNamedSound
{
	std::string file;
	KdAudioCategory category = KdAudioCategory::SE;
	KdSoundSettings settings;
};

struct KdAudioPlaylist
{
	std::vector<std::string> presets; // 名前付き設定を再生する順番。同じ設定を複数回登録できる。
	bool loop = false; // 最後の項目が終わったら、リストの先頭へ戻る。
};

// 上限に達した場合、新しい再生要求は nullptr を返す。すでに管理中の音は継続する。
// 一時停止中や繰り返しの間隔中も、再開予定があるため件数に含める。
struct KdAudioLimits
{
	size_t total = 48;
	size_t bgm = 4;
	size_t se = 32;
	size_t voice = 8;
	size_t sameSE = 4; // 同じファイルの2D・3DのSEを合算する。
};

// ゲームスレッドから呼ぶ。Update はメインループで毎フレーム実行する。
class KdAudioManager
{
public:
	// アプリ起動時に音声エンジンを準備する。再生要求より先に呼ぶ。
	void Init();
	// フェード、繰り返し、BGMのデータ補充、終了した再生枠の解放を進める。
	void Update();
	// 3D音を聞く位置と向き。カメラのワールド行列を渡してから Update() を呼ぶ。
	void SetListnerMatrix(const Math::Matrix& mWorld);

	// 既存の呼び出しと、オプション付きの呼び出しの両方に対応する。
	// 成功時は停止や音量変更に使うハンドルを返す。ファイルを開けない場合や上限超過時などは nullptr。
	std::shared_ptr<KdSoundInstance> Play(std::string_view name, bool loop = false);
	std::shared_ptr<KdSoundInstance> Play(std::string_view name, const KdSoundOptions& options);
	// 音源のワールド座標を指定して鳴らす。移動する音源は戻り値の SetPos() で座標を更新できる。
	std::shared_ptr<KdSoundInstance3D> Play3D(std::string_view name, const Math::Vector3& pos, bool loop = false);
	std::shared_ptr<KdSoundInstance3D> Play3D(std::string_view name, const Math::Vector3& pos, const KdSoundOptions& options);

	// BGMはストリーミング再生。SEとボイスは読み込んだ音を再利用する。
	// BGMはシーン開始や曲の切り替え時、SEとボイスは対応するイベントの発生時に呼ぶ。
	std::shared_ptr<KdSoundInstance> PlayBGM(std::string_view name, const KdSoundOptions& options = {});
	std::shared_ptr<KdSoundInstance> PlaySE(std::string_view name, const KdSoundOptions& options = {});
	std::shared_ptr<KdSoundInstance> PlayVoice(std::string_view name, const KdSoundOptions& options = {});
	// 管理中のBGMをすべて停止する。秒数を指定するとフェードアウトし、0なら即時停止する。
	void StopBGM(float fadeOutSeconds = 0.0f);

	// マスターは全体、カテゴリは指定した分類に適用する。Volume関数の倍率は0.0～1.0。
	// ミュートの切り替えで設定済みの音量値を保持する。変更は再生中の音にも反映される。
	void SetMasterVolume(float volume);
	// 百分率で指定する入口。0が無音、100が標準。小数も指定できる。
	void SetMasterVolumePercent(float percent);
	float GetMasterVolumePercent() const { return m_masterVolume * 100.0f; }
	void SetMasterMuted(bool muted);
	void SetCategoryVolume(KdAudioCategory category, float volume);
	void SetCategoryVolumePercent(KdAudioCategory category, float percent);
	float GetCategoryVolumePercent(KdAudioCategory category) const { return m_categoryVolumes.at(static_cast<size_t>(category)) * 100.0f; }
	void SetCategoryMuted(KdAudioCategory category, bool muted);
	// 新しい再生要求の判定に使う上限を差し替える。
	void SetVoiceLimits(const KdAudioLimits& limits) { m_limits = limits; }

	// ImGui::NewFrame() と ImGui::Render() の間で毎フレーム呼ぶ。F12で開閉する。
	void ShowDebugWindow();
	bool IsDebugWindowVisible() const { return m_debugVisible; }
	// 保存先は実行時の作業フォルダー基準。Initで既存ファイルを自動読込する。
	bool SaveSettings(std::string_view fileName = "AudioSettings.json");
	bool LoadSettings(std::string_view fileName = "AudioSettings.json");
	void SetAssetSettings(std::string_view name, const KdSoundSettings& settings);
	KdSoundSettings GetAssetSettings(std::string_view name, KdAudioCategory category) const;

	// 登録内容はSaveSettings()でまとめて保存する。既存の名前ならその設定を更新する。
	bool SetNamedPreset(std::string_view name, const KdNamedSound& preset);
	std::optional<KdNamedSound> GetNamedPreset(std::string_view name) const;
	bool RemoveNamedPreset(std::string_view name);
	std::vector<std::string> GetPresetNames() const;
	std::shared_ptr<KdSoundInstance> PlayPreset(std::string_view name, const KdSoundOptions& options = {});
	bool CreatePlaylist(std::string_view name);
	bool RemovePlaylist(std::string_view name);
	std::optional<KdAudioPlaylist> GetPlaylist(std::string_view name) const;
	std::vector<std::string> GetPlaylistNames() const;
	bool AddToPlaylist(std::string_view listName, std::string_view presetName);
	// ファイルから名前付き設定を自動作成して追加する、テスト画面向けの入口。
	bool AddPlaylistFile(std::string_view listName, std::string_view file, KdAudioCategory category);
	bool RemovePlaylistItem(std::string_view name, size_t index);
	bool MovePlaylistItem(std::string_view name, size_t from, size_t to);
	bool SetPlaylistLoop(std::string_view name, bool loop);
	// 開始時点のリストを使い、各音源を有限再生してから次へ進む。
	bool PlayPlaylist(std::string_view name, std::optional<bool> loop = std::nullopt, size_t startIndex = 0);
	void PausePlaylist();
	void ResumePlaylist();
	void StopPlaylist();
	bool NextPlaylist();
	bool PreviousPlaylist();
	bool IsPlaylistActive() const { return m_playlistActive; }
	int GetPlaylistIndex() const { return m_playlistActive ? static_cast<int>(m_playlistIndex) : -1; }
	std::shared_ptr<KdSoundInstance> GetPlaylistSound() const { return m_playlistSound; }
	// ShowDebugWindow()から呼ばれる左下の再生リスト画面。
	void ShowPlaylistWindow();
	std::string GetSelectedPlaylistName() const { return m_debugPlaylist; }

	// Update() の管理対象に加える。通常は Play 系の関数から自動で登録される。
	void AddPlayList(const std::shared_ptr<KdSoundInstance>& sound);
	void StopAllSound();
	void PauseAllSound();
	void ResumeAllSound();
	// すべて停止して読み込み済み音声のキャッシュを空にする。
	void SoundReset();
	// 頻繁に鳴らすSEやボイスを事前に読み込む。PlayBGM() はファイルを別途開く。
	void LoadSoundAssets(std::initializer_list<std::string_view> fileNames);
	// アプリ終了時に再生を止め、音声エンジンを破棄する。
	void Release();

	const std::unique_ptr<DirectX::AudioEngine>& GetAudioEngine() { return m_audioEng; }
	const DirectX::AudioListener& GetListener() { return m_listener; }

	static KdAudioManager& Instance()
	{
		static KdAudioManager instance;
		return instance;
	}

private:
	friend class KdSoundInstance;
	KdAudioManager() = default;
	~KdAudioManager() { Release(); }

	std::shared_ptr<KdSoundEffect> GetSound(std::string_view name);
	std::shared_ptr<KdSoundInstance> Play2D(std::string_view name, KdAudioCategory category, const KdSoundOptions& options);
	std::shared_ptr<KdSoundInstance> Start(const std::shared_ptr<KdSoundInstance>& sound, std::string_view name,
		KdAudioCategory category, const KdSoundOptions& options);
	void RemoveFinished();
	bool CanStart(const KdSoundInstance& sound);
	void UpdateMix();
	float CategoryGain(KdAudioCategory category) const;
	KdSoundSettings ResolveOptions(std::string_view name, KdAudioCategory category, const KdSoundOptions& options) const;
	void UpdatePlaylist();
	bool StartPlaylistItem(size_t index);
	void SelectDebugSound(const std::shared_ptr<KdSoundInstance>& sound, std::string_view preset = {});

	std::unique_ptr<DirectX::AudioEngine> m_audioEng;
	// エンジンの有効期間を識別する印。再生ハンドル側は weak_ptr で参照する。
	std::shared_ptr<int> m_engineLifetime;
	DirectX::AudioListener m_listener;
	// プレイリストは再生ごとの状態、キャッシュはファイルごとの音声データを持つ。
	std::map<const KdSoundInstance*, std::shared_ptr<KdSoundInstance>> m_playList;
	std::unordered_map<std::wstring, std::shared_ptr<KdSoundEffect>> m_soundMap;
	std::array<float, 3> m_categoryVolumes{ 1.0f, 1.0f, 1.0f };
	std::array<bool, 3> m_categoryMuted{};
	float m_masterVolume = 1.0f;
	bool m_masterMuted = false;
	KdAudioLimits m_limits;
	struct Preset { std::string name; KdSoundSettings settings; };
	std::unordered_map<std::wstring, Preset> m_presets;
	bool m_debugVisible = false;
	std::shared_ptr<KdSoundInstance> m_debugSound;
	KdSoundSettings m_debugSettings;
	float m_debugSeek = 0.0f;
	std::string m_debugMessage;
	std::map<std::string, KdNamedSound> m_namedPresets;
	std::map<std::string, KdAudioPlaylist> m_playlists;
	// 編集と再生がぶつからないよう、開始時の設定をコピーして保持する。
	std::vector<KdNamedSound> m_playlistQueue;
	std::vector<std::string> m_playlistQueueNames;
	std::shared_ptr<KdSoundInstance> m_playlistSound;
	std::string m_playlistName;
	size_t m_playlistIndex = 0;
	bool m_playlistActive = false;
	bool m_playlistLoop = false;
	std::string m_debugPlaylist;
	std::string m_debugPreset;
	int m_debugPlaylistItem = -1;
	std::array<char, 256> m_debugPresetName{};
	std::array<char, 256> m_debugNewPlaylist{};
};

// Play 系の戻り値。再生1件分の音量、フェード、残り回数などを管理する。
class KdSoundInstance : public std::enable_shared_from_this<KdSoundInstance>
{
public:
	explicit KdSoundInstance(const std::shared_ptr<KdSoundEffect>& soundEffect);
	virtual ~KdSoundInstance();
	virtual bool CreateInstance();
	// このハンドルの音を先頭から再生し直す。現在位置からの再開には Resume() を使う。
	virtual void Play(bool loop = false);
	void Play(const KdSoundOptions& options);
	// 再生枠を解放し、待機中の繰り返しも取り消す。
	void Stop();
	// 現在位置、フェードの進み具合、次の再生までの待ち時間を保ったまま一時停止する。
	void Pause();
	void Resume();
	// この1件の音量を設定する。分類やゲーム全体の音量はマネージャーで設定する。
	void SetVolume(float volume);
	// この音1件を0～100%で設定する。75.25などの小数も指定できる。
	void SetVolumePercent(float percent);
	float GetVolumePercent() const { return m_options.volume * 100.0f; }
	void SetPitch(float pitch);
	// 半音の100分の1が1セント。音程を上げると再生速度も上がる。
	void SetPitchSemitones(float semitones);
	void SetPitchCents(float cents);
	float GetPitchSemitones() const { return m_pitch * 12.0f; }
	float GetPitchCents() const { return m_pitch * 1200.0f; }
	float GetVolume() const { return m_options.volume; }
	// 音源の先頭からの秒数。実際に処理済みのサンプル数から計算する。
	double GetPlaybackPositionSeconds() const;
	double GetDurationSeconds() const { return m_duration; }
	// 再生中・一時停止中の位置を変更。末尾へ移動した場合は、その回の再生を完了させる。
	bool SeekSeconds(double seconds);
	void FadeOut(float seconds); // 音量を徐々に下げて停止する。

	bool IsPlaying(); // 実際に音を再生中。
	bool IsPause();
	bool IsStopped(); // 無音間隔で次の再生を待っている間は false。

protected:
	virtual void ApplyPosition() {}
	bool CreateVoice(DirectX::SOUND_EFFECT_INSTANCE_FLAGS flags);
	std::shared_ptr<KdSoundEffect> m_soundData;
	std::unique_ptr<KdAudioVoice> m_instance;

private:
	friend class KdAudioManager;
	using Clock = std::chrono::steady_clock;
	// Interval は前の音が終わり、次の再生を待っている状態。一時停止は m_paused で別に管理する。
	enum class Phase { Stopped, Playing, Interval };

	void Tick(Clock::time_point now);
	bool StartVoice(double seconds = 0.0, bool paused = false);
	bool VoiceFinished();
	void ReleaseVoice();
	void ApplyVolume();

	std::unique_ptr<KdAudioStream> m_stream;
	std::string m_name;
	std::string m_presetName;
	// 表記をそろえたパス。同じSEの再生数を数えるときに使う。
	std::wstring m_key;
	KdAudioCategory m_category = KdAudioCategory::SE;
	std::weak_ptr<int> m_engineLifetime;
	KdSoundSettings m_options;
	Phase m_phase = Phase::Stopped;
	bool m_loop = false;
	bool m_paused = false;
	// 現在の再生を除き、あと何回先頭から鳴らすか。待機中は次の再生も含む。
	int m_playsLeft = 0;
	float m_waitSeconds = 0.0f;
	float m_pitch = 0.0f;
	// フェードで掛ける倍率。音量設定を保ったまま、時間に応じて0.0～1.0の間を動かす。
	float m_fadeGain = 1.0f;
	float m_fadeStart = 1.0f;
	float m_fadeTarget = 1.0f;
	float m_fadeDuration = 0.0f;
	float m_fadeElapsed = 0.0f;
	Clock::time_point m_lastTick{};
	double m_duration = 0.0;
	double m_lastPosition = 0.0;
};

// 音源と聞き手の位置関係から、左右の聞こえ方や距離による減衰を反映する再生ハンドル。
class KdSoundInstance3D : public KdSoundInstance
{
public:
	KdSoundInstance3D(const std::shared_ptr<KdSoundEffect>& soundEffect, const DirectX::AudioListener& listener);
	bool CreateInstance() override;
	void SetPos(const Math::Vector3& pos);
	void SetCurveDistanceScaler(float value);

protected:
	void ApplyPosition() override;
	DirectX::AudioEmitter m_emitter;
	const DirectX::AudioListener& m_ownerListener;
};

// キャッシュに格納する音声データ。同じ素材から複数の再生ハンドルを作れる。
class KdSoundEffect
{
public:
	std::unique_ptr<DirectX::SoundEffectInstance> CreateInstance(DirectX::SOUND_EFFECT_INSTANCE_FLAGS flags);
	bool Load(std::string_view name, const std::unique_ptr<DirectX::AudioEngine>& engine);
	DirectX::SoundEffect* GetEffect() const { return m_soundEffect.get(); }

private:
	std::unique_ptr<DirectX::SoundEffect> m_soundEffect;
};
