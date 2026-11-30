#ifndef MUSIC_H
#define MUSIC_H

#include <string>
#include <vector>

struct MusicTrack {
    std::string song;
    std::string artist;
};

// 歌单播放模式
enum class PlayMode {
    Sequential = 0,  // 顺序播放，播完停止
    LoopAll = 1,     // 列表循环
    LoopOne = 2,     // 单曲循环
    Shuffle = 3      // 随机播放
};

struct MusicStatus {
    bool active = false;       // 有单曲或歌单会话（含被暂停）
    bool playing = false;      // 播放线程正在运行
    bool paused = false;       // 当前曲目被暂停（唤醒或用户主动），可恢复
    bool downloading = false;  // 下载线程正在运行
    bool resumable = false;    // 有可恢复的曲目（暂停或上一首播过的单曲）
    std::string song;
    std::string artist;
    int playlist_index = 0;    // 从 1 开始；无歌单为 0
    int playlist_total = 0;
    PlayMode play_mode = PlayMode::Sequential;
};

class Music {
public:
    virtual ~Music() = default;  // 添加虚析构函数
    
    virtual bool Download(const std::string& song_name, const std::string& artist_name = "") = 0;
    virtual std::string GetDownloadResult() = 0;
    virtual MusicStatus GetPlaybackStatus() = 0;

    // 连续播放：服务端生成歌单，固件逐首调用 Download
    virtual bool FetchPlaylist(const std::string& query, const std::string& artist_name, int count) = 0;
    virtual bool PlayNextTrack() = 0;
    virtual bool PlayPrevTrack() = 0;
    virtual void ClearPlaylist() = 0;
    
    // 新增流式播放相关方法
    virtual bool StartStreaming(const std::string& music_url) = 0;
    virtual bool StopStreaming() = 0;  // 明确停止播放，并清空歌单
    virtual bool PauseStreaming() = 0; // 暂停音频但保留歌单（唤醒/用户主动暂停）
    virtual bool ResumeStreaming() = 0; // 恢复当前暂停的曲目（不切歌，从头重播）
    virtual void SetPlayMode(PlayMode mode) = 0;
    virtual PlayMode GetPlayMode() const = 0;
    virtual size_t GetBufferSize() const = 0;
    virtual bool IsDownloading() const = 0;
    virtual int16_t* GetAudioData() = 0;
    // 网络就绪后主动向音乐服务探活（默认空实现，由具体播放器覆盖）
    virtual void CheckConnection() {}
    // 获取到激活验证码后上报给音乐服务
    virtual void ReportActivationCode(const std::string& code) {}
};

#endif // MUSIC_H 