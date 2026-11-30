#ifndef ESP32_MUSIC_H
#define ESP32_MUSIC_H

#include <string>
#include <thread>
#include <atomic>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <vector>

#include "music.h"

// MP3解码器支持
extern "C" {
#include "mp3dec.h"
}

// 音频数据块结构
struct AudioChunk {
    uint8_t* data;
    size_t size;
    
    AudioChunk() : data(nullptr), size(0) {}
    AudioChunk(uint8_t* d, size_t s) : data(d), size(s) {}
};

class Esp32Music : public Music {
public:
    // 显示模式控制 - 移动到public区域
    enum DisplayMode {
        DISPLAY_MODE_SPECTRUM = 0,  // 默认显示频谱
        DISPLAY_MODE_LYRICS = 1     // 显示歌词
    };

private:
    std::string last_downloaded_data_;
    std::string current_music_url_;
    std::string current_song_name_;
    std::string current_artist_name_;
    mutable std::mutex status_mutex_;  // 保护当前歌名/歌手状态
    bool song_name_displayed_;
    
    // 歌词相关
    std::string current_lyric_url_;
    std::vector<std::pair<int, std::string>> lyrics_;  // 时间戳和歌词文本
    std::mutex lyrics_mutex_;  // 保护lyrics_数组的互斥锁
    std::atomic<int> current_lyric_index_;
    std::thread lyric_thread_;
    std::atomic<bool> is_lyric_running_;
    
    std::atomic<DisplayMode> display_mode_;
    std::atomic<bool> is_playing_;
    std::atomic<bool> is_downloading_;
    std::atomic<bool> download_aborted_;  // 下载是否因网络错误异常中断（非正常 EOF）
    std::atomic<int> abort_retry_count_;  // 同一曲目因网络异常已重试次数（防止无限重试）
    std::atomic<bool> idle_switch_done_;  // 等待 Idle 时是否已主动切过状态（两线程共享，只切一次）

    // 连续播放歌单
    std::mutex playlist_mutex_;
    std::vector<MusicTrack> playlist_;
    size_t playlist_index_;
    bool playlist_active_;
    bool playlist_paused_;     // 歌单会话被唤醒暂停，不自动切下一首
    std::atomic<bool> paused_; // 当前曲目被暂停（含单曲），resume 可恢复
    std::atomic<PlayMode> play_mode_; // 歌单播放模式
    std::atomic<bool> next_scheduled_;

    // 串行化 StartStreaming / StopStreaming 对播放线程的创建与回收
    std::mutex stream_mutex_;
    std::thread play_thread_;
    std::thread download_thread_;
    int64_t current_play_time_ms_;  // 当前播放时间(毫秒)
    int64_t last_frame_time_ms_;    // 上一帧的时间戳
    int total_frames_decoded_;      // 已解码的帧数

    // 音频缓冲区
    std::queue<AudioChunk> audio_buffer_;
    std::mutex buffer_mutex_;
    std::condition_variable buffer_cv_;
    size_t buffer_size_;
    static constexpr size_t MAX_BUFFER_SIZE = 256 * 1024;  // 256KB缓冲区（降低以减少brownout风险）
    static constexpr size_t MIN_BUFFER_SIZE = 32 * 1024;   // 32KB最小播放缓冲（降低以减少brownout风险）
    
    // MP3解码器相关
    HMP3Decoder mp3_decoder_;
    MP3FrameInfo mp3_frame_info_;
    bool mp3_decoder_initialized_;
    
    // 私有方法
    bool DownloadImpl(const std::string& song_name, const std::string& artist_name, bool clear_playlist);
    bool PlayPlaylistTrack(size_t index);
    void DownloadAudioStream(const std::string& music_url);
    void PlayAudioStream();
    void ClearAudioBuffer();
    void StopStreamingThreadsLocked();  // 在持有 stream_mutex_ 时停止并回收线程
    bool WaitForIdleState(const char* caller, std::atomic<bool>& running_flag);  // 等设备回到 Idle（TTS 播完）后再干活
    bool InitializeMp3Decoder();
    void CleanupMp3Decoder();
    void ResetSampleRate();  // 重置采样率到原始值
    void RetryCurrentTrack(); // 下载网络异常中断时重播当前曲目（不切下一首）
    void ScheduleNextTrackAfterPlayback(); // 正常播放结束后按模式切下一首
    
    // 歌词相关私有方法
    bool DownloadLyrics(const std::string& lyric_url);
    bool ParseLyrics(const std::string& lyric_content);
    void LyricDisplayThread();
    void UpdateLyricDisplay(int64_t current_time_ms);
    
    // ID3标签处理
    size_t SkipId3Tag(uint8_t* data, size_t size);

    int16_t* final_pcm_data_fft = nullptr;
    size_t final_pcm_data_fft_samples_ = 0;

public:
    Esp32Music();
    ~Esp32Music();

    virtual bool Download(const std::string& song_name, const std::string& artist_name) override;

    virtual bool FetchPlaylist(const std::string& query, const std::string& artist_name, int count) override;
    virtual bool PlayNextTrack() override;
    virtual bool PlayPrevTrack() override;
    virtual void ClearPlaylist() override;

    virtual std::string GetDownloadResult() override;
    virtual MusicStatus GetPlaybackStatus() override;
    
    // 新增方法
    virtual bool StartStreaming(const std::string& music_url) override;
    virtual bool StopStreaming() override;  // 明确停止播放，并清空歌单
    virtual bool PauseStreaming() override; // 暂停音频但保留歌单
    virtual bool ResumeStreaming() override; // 恢复当前暂停的曲目（不切歌）
    virtual void SetPlayMode(PlayMode mode) override { play_mode_.store(mode); }
    virtual PlayMode GetPlayMode() const override { return play_mode_.load(); }
    virtual size_t GetBufferSize() const override { return buffer_size_; }
    virtual bool IsDownloading() const override { return is_downloading_; }
    virtual int16_t* GetAudioData() override { return final_pcm_data_fft; }
    void CheckConnection() override;
    void ReportActivationCode(const std::string& code) override;

    // 显示模式控制方法
    void SetDisplayMode(DisplayMode mode);
    DisplayMode GetDisplayMode() const { return display_mode_.load(); }
};

#endif // ESP32_MUSIC_H
