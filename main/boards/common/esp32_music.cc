#include "esp32_music.h"
#include "board.h"
#include "system_info.h"
#include "audio/audio_codec.h"
#include "application.h"
#include "protocols/protocol.h"
#include "display/display.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_pthread.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <nvs.h>
#include <cJSON.h>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <sstream>
#include <algorithm>
#include <cctype> // 为isdigit函数
#include <thread> // 为线程ID比较
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "Esp32Music"

// ========== 音乐服务配置（配网页面写入 NVS "wifi" 命名空间）==========
// 默认值与编译期保持一致；配网页面一旦保存则优先使用 NVS 中的值。
#define MUSIC_DEFAULT_BASE_URL "http://192.168.68.111:2233"
#define MUSIC_DEFAULT_AUTH_TOKEN "esp32-secret"

// 从 NVS 读取字符串，未配置时返回默认值
static std::string ReadMusicConfig(const char* key, const char* default_value, size_t max_len)
{
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) != ESP_OK)
    {
        return default_value;
    }
    std::vector<char> buffer(max_len + 1, 0);
    size_t length = buffer.size();
    esp_err_t err = nvs_get_str(nvs, key, buffer.data(), &length);
    nvs_close(nvs);
    if (err != ESP_OK || length == 0)
    {
        return default_value;
    }
    return std::string(buffer.data());
}

static std::string GetMusicBaseUrl()
{
    static std::string cached;
    static bool loaded = false;
    if (!loaded)
    {
        cached = ReadMusicConfig("music_base_url", MUSIC_DEFAULT_BASE_URL, 255);
        // 去掉尾部斜杠，避免拼接出双斜杠
        while (!cached.empty() && cached.back() == '/')
        {
            cached.pop_back();
        }
        loaded = true;
        ESP_LOGI(TAG, "Music base URL: %s", cached.c_str());
    }
    return cached;
}

static std::string GetMusicAuthToken()
{
    static std::string cached;
    static bool loaded = false;
    if (!loaded)
    {
        cached = ReadMusicConfig("music_auth", MUSIC_DEFAULT_AUTH_TOKEN, 128);
        loaded = true;
        ESP_LOGI(TAG, "Music auth token loaded (%u bytes)", (unsigned)cached.size());
    }
    return cached;
}

/**
 * @brief 为HTTP请求添加鉴权头
 * @param http HTTP客户端指针
 */
static void add_auth_headers(Http *http)
{
    auto token = GetMusicAuthToken();
    if (http && !token.empty())
    {
        http->SetHeader("Authorization", std::string("Bearer ") + token);
    }
}

// URL编码函数
static std::string url_encode(const std::string &str)
{
    std::string encoded;
    char hex[4];

    for (size_t i = 0; i < str.length(); i++)
    {
        unsigned char c = str[i];

        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~')
        {
            encoded += c;
        }
        else if (c == ' ')
        {
            encoded += '+'; // 空格编码为'+'或'%20'
        }
        else
        {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            encoded += hex;
        }
    }
    return encoded;
}

Esp32Music::Esp32Music() : last_downloaded_data_(), current_music_url_(), current_song_name_(),
                           current_artist_name_(), status_mutex_(), song_name_displayed_(false),
                           current_lyric_url_(), lyrics_(),
                           current_lyric_index_(-1), lyric_thread_(), is_lyric_running_(false),
                           display_mode_(DISPLAY_MODE_LYRICS), is_playing_(false), is_downloading_(false),
                           download_aborted_(false), abort_retry_count_(0),
                           idle_switch_done_(false), playlist_mutex_(), playlist_(), playlist_index_(0),
                           playlist_active_(false), playlist_paused_(false), paused_(false),
                           play_mode_(PlayMode::Sequential), next_scheduled_(false),
                           play_thread_(), download_thread_(), audio_buffer_(), buffer_mutex_(),
                           buffer_cv_(), buffer_size_(0), mp3_decoder_(nullptr), mp3_frame_info_(),
                           mp3_decoder_initialized_(false)
{
    ESP_LOGI(TAG, "Music player initialized with default spectrum display mode");
    InitializeMp3Decoder();
}

// 向音乐服务发送探活请求；code 非空时通过 X-Activation-Code 头一并上报
static void PingMusicService(const std::string& code)
{
    auto base_url = GetMusicBaseUrl();
    if (base_url.empty())
    {
        return;
    }

    auto network = Board::GetInstance().GetNetwork();
    if (!network)
    {
        ESP_LOGW(TAG, "Music check skipped: network not available");
        return;
    }

    auto http = network->CreateHttp(0);
    if (!http)
    {
        ESP_LOGW(TAG, "Music check skipped: failed to create HTTP client");
        return;
    }

    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("X-Device-MAC", SystemInfo::GetMacAddress());
    if (!code.empty())
    {
        http->SetHeader("X-Activation-Code", code);
    }
    add_auth_headers(http.get());

    std::string url = base_url + "/device/ping";
    auto opened = http->Open("GET", url);
    if (!opened)
    {
        ESP_LOGW(TAG, "Music service check failed: %s", opened.error().ToString().c_str());
        return;
    }

    auto status = http->GetStatusCode();
    http->ReadAll();
    http->Close();

    if (status && *status == 200)
    {
        ESP_LOGI(TAG, "Music service connected: %s", base_url.c_str());
    }
    else
    {
        ESP_LOGW(TAG, "Music service check returned status %d", status ? *status : -1);
    }
}

void Esp32Music::CheckConnection()
{
    PingMusicService("");
}

void Esp32Music::ReportActivationCode(const std::string& code)
{
    PingMusicService(code);
}

Esp32Music::~Esp32Music()
{
    ESP_LOGI(TAG, "Destroying music player - stopping all operations");

    // 停止所有操作
    is_downloading_ = false;
    is_playing_ = false;
    is_lyric_running_ = false;

    // 通知所有等待的线程
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }

    // 等待下载线程结束，设置5秒超时
    if (download_thread_.joinable())
    {
        ESP_LOGI(TAG, "Waiting for download thread to finish (timeout: 5s)");
        auto start_time = std::chrono::steady_clock::now();

        // 等待线程结束
        bool thread_finished = false;
        while (!thread_finished)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now() - start_time)
                               .count();

            if (elapsed >= 5)
            {
                ESP_LOGW(TAG, "Download thread join timeout after 5 seconds");
                break;
            }

            // 再次设置停止标志，确保线程能够检测到
            is_downloading_ = false;

            // 通知条件变量
            {
                std::lock_guard<std::mutex> lock(buffer_mutex_);
                buffer_cv_.notify_all();
            }

            // 检查线程是否已经结束
            if (!download_thread_.joinable())
            {
                thread_finished = true;
            }

            // 定期打印等待信息
            if (elapsed > 0 && elapsed % 1 == 0)
            {
                ESP_LOGI(TAG, "Still waiting for download thread to finish... (%ds)", (int)elapsed);
            }
        }

        if (download_thread_.joinable())
        {
            download_thread_.join();
        }
        ESP_LOGI(TAG, "Download thread finished");
    }

    // 等待播放线程结束，设置3秒超时
    if (play_thread_.joinable())
    {
        ESP_LOGI(TAG, "Waiting for playback thread to finish (timeout: 3s)");
        auto start_time = std::chrono::steady_clock::now();

        bool thread_finished = false;
        while (!thread_finished)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now() - start_time)
                               .count();

            if (elapsed >= 3)
            {
                ESP_LOGW(TAG, "Playback thread join timeout after 3 seconds");
                break;
            }

            // 再次设置停止标志
            is_playing_ = false;

            // 通知条件变量
            {
                std::lock_guard<std::mutex> lock(buffer_mutex_);
                buffer_cv_.notify_all();
            }

            // 检查线程是否已经结束
            if (!play_thread_.joinable())
            {
                thread_finished = true;
            }
        }

        if (play_thread_.joinable())
        {
            play_thread_.join();
        }
        ESP_LOGI(TAG, "Playback thread finished");
    }

    // 等待歌词线程结束
    if (lyric_thread_.joinable())
    {
        ESP_LOGI(TAG, "Waiting for lyric thread to finish");
        lyric_thread_.join();
        ESP_LOGI(TAG, "Lyric thread finished");
    }

    // 清理缓冲区和MP3解码器
    ClearAudioBuffer();
    CleanupMp3Decoder();
    if (final_pcm_data_fft != nullptr)
    {
        heap_caps_free(final_pcm_data_fft);
        final_pcm_data_fft = nullptr;
        final_pcm_data_fft_samples_ = 0;
    }

    ESP_LOGI(TAG, "Music player destroyed successfully");
}

bool Esp32Music::Download(const std::string &song_name, const std::string &artist_name)
{
    return DownloadImpl(song_name, artist_name, true);
}

bool Esp32Music::DownloadImpl(const std::string &song_name, const std::string &artist_name, bool clear_playlist)
{
    // 开始新的下载即退出暂停态（resume/切歌都会走到这里）
    paused_ = false;

    // 单曲点播会清掉歌单；歌单内部切歌不会。
    if (clear_playlist)
    {
        ClearPlaylist();
    }

    ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986");
    ESP_LOGI(TAG, "Starting to get music details for: %s", song_name.c_str());

    // 清空之前的下载数据
    last_downloaded_data_.clear();

    // 歌名/歌手只在 /stream_pcm 成功返回后更新，失败曲目不能占住“当前播放”状态

    // 第一步：请求stream_pcm接口获取音频信息（地址来自配网配置/NVS）
    std::string base_url = GetMusicBaseUrl();
    std::string full_url = base_url + "/stream_pcm?song=" + url_encode(song_name) + "&artist=" + url_encode(artist_name);

    ESP_LOGI(TAG, "Request URL: %s", full_url.c_str());

    // 使用Board提供的HTTP客户端
    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);

    // 设置基本请求头
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "application/json");

    // 添加ESP32认证头
    add_auth_headers(http.get());

    // 打开GET连接
    auto opened = http->Open("GET", full_url);
    if (!opened)
    {
        ESP_LOGE(TAG, "Failed to connect to music API: %s", opened.error().ToString().c_str());
        return false;
    }

    // 检查响应状态码
    auto status_code = http->GetStatusCode();
    if (!status_code || *status_code != 200)
    {
        if (!status_code)
        {
            ESP_LOGE(TAG, "Failed to get music API status: %s", status_code.error().ToString().c_str());
        }
        else
        {
            ESP_LOGE(TAG, "HTTP GET failed with status code: %d", *status_code);
        }
        http->Close();
        return false;
    }

    // 读取响应数据
    last_downloaded_data_ = http->ReadAll();
    http->Close();

    ESP_LOGI(TAG, "HTTP GET Status = %d, content_length = %d", *status_code, last_downloaded_data_.length());
    ESP_LOGD(TAG, "Complete music details response: %s", last_downloaded_data_.c_str());

    // 简单的认证响应检查（可选）
    if (last_downloaded_data_.find("ESP32动态密钥验证失败") != std::string::npos)
    {
        ESP_LOGE(TAG, "Authentication failed for song: %s", song_name.c_str());
        return false;
    }

    if (!last_downloaded_data_.empty())
    {
        // 解析响应JSON以提取音频URL
        cJSON *response_json = cJSON_Parse(last_downloaded_data_.c_str());
        if (response_json)
        {
            // 提取关键信息
            cJSON *artist = cJSON_GetObjectItem(response_json, "artist");
            cJSON *title = cJSON_GetObjectItem(response_json, "title");
            cJSON *audio_url = cJSON_GetObjectItem(response_json, "audio_url");
            cJSON *lyric_url = cJSON_GetObjectItem(response_json, "lyric_url");

            if (cJSON_IsString(artist))
            {
                ESP_LOGI(TAG, "Artist: %s", artist->valuestring);
            }
            if (cJSON_IsString(title))
            {
                ESP_LOGI(TAG, "Title: %s", title->valuestring);
            }
            {
                std::lock_guard<std::mutex> lock(status_mutex_);
                if (cJSON_IsString(title) && title->valuestring)
                {
                    current_song_name_ = title->valuestring;
                }
                if (cJSON_IsString(artist) && artist->valuestring)
                {
                    current_artist_name_ = artist->valuestring;
                }
            }

            // 检查audio_url是否有效
            if (cJSON_IsString(audio_url) && audio_url->valuestring && strlen(audio_url->valuestring) > 0)
            {
                ESP_LOGI(TAG, "Audio URL path: %s", audio_url->valuestring);

                // 第二步：设置音频URL
                std::string audio_path = audio_url->valuestring;

                current_music_url_ = audio_path;

                ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986");
                ESP_LOGI(TAG, "Starting streaming playback for: %s", song_name.c_str());
                song_name_displayed_ = false; // 重置歌名显示标志
                StartStreaming(current_music_url_);

                // 处理歌词URL - 只有在歌词显示模式下才启动歌词
                if (cJSON_IsString(lyric_url) && lyric_url->valuestring && strlen(lyric_url->valuestring) > 0)
                {
                    // 设置歌词URL
                    std::string lyric_path = lyric_url->valuestring;

                    current_lyric_url_ = lyric_path;

                    // 根据显示模式决定是否启动歌词
                    if (display_mode_ == DISPLAY_MODE_LYRICS)
                    {
                        ESP_LOGI(TAG, "Loading lyrics for: %s (lyrics display mode)", song_name.c_str());

                        // 启动歌词下载和显示
                        if (is_lyric_running_)
                        {
                            is_lyric_running_ = false;
                            if (lyric_thread_.joinable())
                            {
                                lyric_thread_.join();
                            }
                        }

                        is_lyric_running_ = true;
                        current_lyric_index_ = -1;
                        lyrics_.clear();

                        lyric_thread_ = std::thread(&Esp32Music::LyricDisplayThread, this);
                    }
                    else
                    {
                        ESP_LOGI(TAG, "Lyric URL found but spectrum display mode is active, skipping lyrics");
                    }
                }
                else
                {
                    ESP_LOGW(TAG, "No lyric URL found for this song");
                }

                cJSON_Delete(response_json);
                return true;
            }
            else
            {
                // audio_url为空或无效
                ESP_LOGE(TAG, "Audio URL not found or empty for song: %s", song_name.c_str());
                ESP_LOGE(TAG, "Failed to find music: 没有找到歌曲 '%s'", song_name.c_str());
                cJSON_Delete(response_json);
                return false;
            }
        }
        else
        {
            ESP_LOGE(TAG, "Failed to parse JSON response");
        }
    }
    else
    {
        ESP_LOGE(TAG, "Empty response from music API");
    }

    return false;
}

std::string Esp32Music::GetDownloadResult()
{
    return last_downloaded_data_;
}

MusicStatus Esp32Music::GetPlaybackStatus()
{
    MusicStatus status;
    status.playing = is_playing_.load();
    status.downloading = is_downloading_.load();

    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status.song = current_song_name_;
        status.artist = current_artist_name_;
    }

    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        status.playlist_total = static_cast<int>(playlist_.size());
        status.playlist_index = (playlist_active_ && status.playlist_total > 0)
                                    ? static_cast<int>(playlist_index_) + 1
                                    : 0;
    }
    status.play_mode = play_mode_.load();

    // 暂停标记独立于歌单：单曲被暂停时也能被大模型识别为"暂停中"
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        status.paused = paused_ && !current_song_name_.empty();
        status.resumable = paused_ && !current_song_name_.empty();
    }

    // 歌单会话在唤醒暂停期间也保持 active，方便大模型回答“还在放歌吗”
    status.active = status.playing || status.downloading || status.playlist_index > 0 || status.paused;
    return status;
}

void Esp32Music::ClearPlaylist()
{
    // 两段锁分开取，避免与 GetPlaybackStatus 的加锁顺序相反导致死锁
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        playlist_.clear();
        playlist_index_ = 0;
        playlist_active_ = false;
        playlist_paused_ = false;
        next_scheduled_ = false;
    }
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        current_song_name_.clear();
        current_artist_name_.clear();
        paused_ = false;
    }
}

bool Esp32Music::FetchPlaylist(const std::string &query, const std::string &artist_name, int count)
{
    if (query.empty() && artist_name.empty())
    {
        ESP_LOGE(TAG, "Playlist query is empty");
        return false;
    }

    count = std::max(1, std::min(count, 20));
    std::string base_url = GetMusicBaseUrl();
    if (base_url.empty())
    {
        ESP_LOGE(TAG, "Music base URL is empty");
        return false;
    }

    std::string full_url = base_url + "/playlist?song=" + url_encode(query) +
                           "&artist=" + url_encode(artist_name) +
                           "&count=" + std::to_string(count);
    ESP_LOGI(TAG, "Fetching playlist: %s", full_url.c_str());

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    if (!http)
    {
        ESP_LOGE(TAG, "Failed to create HTTP client for playlist");
        return false;
    }
    http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
    http->SetHeader("Accept", "application/json");
    add_auth_headers(http.get());

    auto opened = http->Open("GET", full_url);
    if (!opened)
    {
        ESP_LOGE(TAG, "Failed to connect to playlist API: %s", opened.error().ToString().c_str());
        return false;
    }
    auto status_code = http->GetStatusCode();
    if (!status_code || *status_code != 200)
    {
        ESP_LOGE(TAG, "Playlist API status: %d", status_code ? *status_code : -1);
        http->Close();
        return false;
    }

    auto body = http->ReadAll();
    http->Close();

    cJSON *root = cJSON_Parse(body.c_str());
    if (!root)
    {
        ESP_LOGE(TAG, "Failed to parse playlist JSON");
        return false;
    }

    cJSON *array = cJSON_GetObjectItem(root, "playlist");
    std::vector<MusicTrack> tracks;
    if (cJSON_IsArray(array))
    {
        int size = cJSON_GetArraySize(array);
        for (int i = 0; i < size; ++i)
        {
            cJSON *item = cJSON_GetArrayItem(array, i);
            cJSON *song = cJSON_GetObjectItem(item, "song");
            cJSON *artist = cJSON_GetObjectItem(item, "artist");
            if (cJSON_IsString(song) && song->valuestring && song->valuestring[0] != '\0')
            {
                tracks.push_back({song->valuestring,
                                  cJSON_IsString(artist) && artist->valuestring ? artist->valuestring : ""});
            }
        }
    }
    cJSON_Delete(root);

    if (tracks.empty())
    {
        ESP_LOGW(TAG, "Playlist is empty");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        playlist_ = std::move(tracks);
        playlist_index_ = 0;
        playlist_active_ = true;
        playlist_paused_ = false;
        next_scheduled_ = false;
    }
    ESP_LOGI(TAG, "Playlist loaded: %d tracks", (int)playlist_.size());

    return PlayPlaylistTrack(0);
}

bool Esp32Music::PlayPlaylistTrack(size_t index)
{
    MusicTrack track;
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        if (!playlist_active_ || index >= playlist_.size())
        {
            return false;
        }
        playlist_index_ = index;
        playlist_paused_ = false;
        track = playlist_[index];
    }

    ESP_LOGI(TAG, "Playing playlist track %u/%u: %s - %s",
             (unsigned)(index + 1), (unsigned)playlist_.size(),
             track.song.c_str(), track.artist.c_str());
    return DownloadImpl(track.song, track.artist, false);
}

bool Esp32Music::PlayNextTrack()
{
    next_scheduled_ = false;
    size_t next_index = 0;
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        if (!playlist_active_)
        {
            return false;
        }
        if (playlist_index_ + 1 >= playlist_.size())
        {
            ESP_LOGI(TAG, "Playlist finished");
            playlist_active_ = false;
            playlist_paused_ = false;
            return false;
        }
        next_index = playlist_index_ + 1;
    }
    return PlayPlaylistTrack(next_index);
}

bool Esp32Music::PlayPrevTrack()
{
    size_t prev_index = 0;
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        if (!playlist_active_ || playlist_.empty())
        {
            return false;
        }
        prev_index = playlist_index_ > 0 ? playlist_index_ - 1 : 0;
    }
    return PlayPlaylistTrack(prev_index);
}

// 停止并回收下载/播放线程（调用方必须持有 stream_mutex_）
void Esp32Music::StopStreamingThreadsLocked()
{
    // 通知所有等待在条件变量上的线程退出
    is_downloading_ = false;
    is_playing_ = false;
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }

    // 逐段回收线程：HTTP 读取与解码线程都可能在阻塞点等待，
    // 这里总是等待其自然退出，绝不使用 detach（避免 use-after-free）。
    if (download_thread_.joinable())
    {
        download_thread_.join();
    }
    if (play_thread_.joinable())
    {
        play_thread_.join();
    }
}

// 等待设备回到 Idle 后再干活：TTS 播报期间让出 CPU/内存，避免 TTS 卡顿。
// 下载线程与播放线程共用此方法；Listening 时主动切回 Idle，且只切一次。
// 返回 false 表示超时或线程已被要求停止。
bool Esp32Music::WaitForIdleState(const char* caller, std::atomic<bool>& running_flag)
{
    auto& app = Application::GetInstance();
    int idle_wait_ms = 0;
    const int idle_wait_timeout_ms = 20000;
    while (running_flag && app.GetDeviceState() != kDeviceStateIdle)
    {
        if (idle_wait_ms >= idle_wait_timeout_ms)
        {
            ESP_LOGW(TAG, "%s: timeout waiting for idle state (%d ms)", caller, idle_wait_ms);
            running_flag = false;
            return false;
        }

        DeviceState state = app.GetDeviceState();
        if (state == kDeviceStateListening && !idle_switch_done_.exchange(true))
        {
            // TTS 已播完、设备进入聆听态：关闭音频通道回到 Idle，只切一次避免抖动。
            ESP_LOGI(TAG, "%s: TTS finished (state=listening), switching device back to idle", caller);
            app.ToggleChatState();
        }

        if (idle_wait_ms % 1000 == 0)
        {
            ESP_LOGI(TAG, "%s: waiting for idle state, state=%d, %d ms", caller,
                     (int)state, idle_wait_ms);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        idle_wait_ms += 100;
    }
    return running_flag.load();
}

// 开始流式播放
bool Esp32Music::StartStreaming(const std::string &music_url)
{
    if (music_url.empty())
    {
        ESP_LOGE(TAG, "Music URL is empty");
        return false;
    }

    ESP_LOGD(TAG, "Starting streaming for URL: %s", music_url.c_str());

    // 与 StopStreaming 串行化，避免换歌时两条路径同时操作线程对象
    std::lock_guard<std::mutex> lock(stream_mutex_);

    // 停止并回收上一次的播放
    StopStreamingThreadsLocked();

    // 清空缓冲区
    ClearAudioBuffer();
    download_aborted_ = false;  // 新一轮播放，清除上一首的网络异常标记
    idle_switch_done_ = false;  // 新一轮播放，允许再次主动切 Idle

    // 配置线程栈大小以避免栈溢出
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 8192; // 8KB栈大小
    // 降低优先级，避免 MP3 下载/解码抢占 TTS 与音频输出任务的 CPU（防止"好的马上播放"卡顿）
    cfg.prio = 3;
    cfg.thread_name = "audio_stream";
    esp_pthread_set_cfg(&cfg);

    // 开始下载线程
    is_downloading_ = true;
    download_thread_ = std::thread(&Esp32Music::DownloadAudioStream, this, music_url);

    // 开始播放线程（会等待缓冲区有足够数据）
    is_playing_ = true;
    play_thread_ = std::thread(&Esp32Music::PlayAudioStream, this);

    ESP_LOGI(TAG, "Streaming threads started successfully");

    return true;
}

// 明确停止播放：停音频并清空歌单
bool Esp32Music::StopStreaming()
{
    ClearPlaylist();
    return PauseStreaming();
}

// 暂停音频但保留歌单：唤醒设备说话、TTS 插播时使用
bool Esp32Music::PauseStreaming()
{
    ESP_LOGI(TAG, "Pausing music streaming - current state: downloading=%d, playing=%d",
             is_downloading_.load(), is_playing_.load());

    bool was_streaming = is_playing_.load() || is_downloading_.load();

    // 取消已经排期但尚未执行的自动下一首，避免唤醒后被强行切歌
    next_scheduled_ = false;
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        if (playlist_active_)
        {
            playlist_paused_ = true;
        }
    }
    // 只有确实中断了正在播放/下载的曲目才标记可恢复；单曲场景同样适用
    if (was_streaming)
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        paused_ = !current_song_name_.empty();
    }

    // 与 StartStreaming 串行化，避免在换歌时序中同时操作线程对象
    std::lock_guard<std::mutex> lock(stream_mutex_);

    // 重置采样率到原始值
    ResetSampleRate();

    // 检查是否有流式播放正在进行
    if (!is_playing_ && !is_downloading_)
    {
        ESP_LOGW(TAG, "No streaming in progress");
        return true;
    }

    // 停止并回收下载/播放线程
    StopStreamingThreadsLocked();

    // 清空歌名显示
    auto &board = Board::GetInstance();
    auto display = board.GetDisplay();
    if (display)
    {
        display->SetMusicInfo(""); // 清空歌名显示
        ESP_LOGI(TAG, "Cleared song name display");

        // 在线程完全结束后，只在频谱模式下停止FFT显示
        if (display_mode_ == DISPLAY_MODE_SPECTRUM)
        {
            display->stopFft();
            ESP_LOGI(TAG, "Stopped FFT display in StopStreaming (spectrum mode)");
        }
    }

    ESP_LOGI(TAG, "Music streaming stopped");
    return true;
}

// 网络异常中断后重播当前曲目（不切下一首）。由播放线程结束处 Schedule 到主任务调用。
void Esp32Music::RetryCurrentTrack()
{
    std::string song, artist;
    bool has_playlist = false;
    size_t index = 0;
    {
        std::lock_guard<std::mutex> lock(status_mutex_);
        song = current_song_name_;
        artist = current_artist_name_;
    }
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        has_playlist = playlist_active_ && playlist_index_ < playlist_.size();
        index = playlist_index_;
    }

    ESP_LOGW(TAG, "Retrying current track after network error (%d/%d): %s - %s",
             abort_retry_count_.load(), 3, song.c_str(), artist.c_str());

    // 重新请求 /stream_pcm 并从头播放（服务端缓存已就绪时会直接复用）
    if (has_playlist)
    {
        PlayPlaylistTrack(index);
    }
    else if (!song.empty())
    {
        Download(song, artist);
    }
}

// 恢复当前暂停的曲目：歌单内重播当前索引，单曲则按保存的歌名/歌手重新点播。
// 注意 PauseStreaming 已停线程并清空缓冲，因此是从头重播，不是断点续播。
bool Esp32Music::ResumeStreaming()
{
    std::string song, artist;
    bool has_playlist = false;
    size_t index = 0;
    size_t playlist_size = 0;
    {
        std::lock_guard<std::mutex> status_lock(status_mutex_);
        song = current_song_name_;
        artist = current_artist_name_;
    }
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        has_playlist = playlist_active_ && playlist_index_ < playlist_.size();
        index = playlist_index_;
        playlist_size = playlist_.size();
    }

    if (!has_playlist && song.empty())
    {
        ESP_LOGW(TAG, "Nothing to resume");
        return false;
    }

    // ResumeStreaming 由 MCP 工具回调触发，需切回主任务执行（与 PlayNextTrack 一致）
    if (has_playlist)
    {
        ESP_LOGI(TAG, "Resuming playlist track %u/%u: %s - %s",
                 (unsigned)(index + 1), (unsigned)playlist_size,
                 song.c_str(), artist.c_str());
        return PlayPlaylistTrack(index);
    }

    ESP_LOGI(TAG, "Resuming single track: %s - %s", song.c_str(), artist.c_str());
    return Download(song, artist);
}

// 流式下载音频数据
void Esp32Music::DownloadAudioStream(const std::string &music_url)
{
    ESP_LOGD(TAG, "Starting audio stream download from: %s", music_url.c_str());

    // 验证URL有效性
    if (music_url.empty() || music_url.find("http") != 0)
    {
        ESP_LOGE(TAG, "Invalid URL format: %s", music_url.c_str());
        is_downloading_ = false;
        return;
    }

    // 等设备回到 Idle（TTS "好喔，继续播放"播完）再拉流：
    // 避免下载抢占 TTS 解码的 CPU/内存，导致提示音断断续续。
    if (!WaitForIdleState("download", is_downloading_))
    {
        ESP_LOGW(TAG, "Download thread stopped while waiting for idle");
        return;
    }

    auto network = Board::GetInstance().GetNetwork();
    size_t total_downloaded = 0;
    const int MAX_RECONNECT_RETRIES = 5; // 网络抖动时最多续传重试次数

    // 建立（或重建）音频流连接。offset>0 时用 Range 从断点续传。
    // 服务端 /audio 支持 Range/206，重连后接着已下载的数据继续，不会重复或从头播。
    auto open_stream = [&](size_t offset) -> std::unique_ptr<Http> {
        auto h = network->CreateHttp(0);
        if (!h)
        {
            ESP_LOGE(TAG, "Failed to create HTTP client for audio stream");
            return h;
        }
        h->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        h->SetHeader("Accept", "*/*");
        char range[64];
        snprintf(range, sizeof(range), "bytes=%u-", (unsigned)offset);
        h->SetHeader("Range", range); // 断点续传（首次 offset=0 也兼容）
        add_auth_headers(h.get());

        auto opened = h->Open("GET", music_url);
        if (!opened)
        {
            ESP_LOGE(TAG, "Failed to connect to music stream URL: %s", opened.error().ToString().c_str());
            return std::unique_ptr<Http>();
        }
        auto code = h->GetStatusCode();
        if (!code || (*code != 200 && *code != 206))
        {
            if (!code)
            {
                ESP_LOGE(TAG, "Failed to get stream status: %s", code.error().ToString().c_str());
            }
            else
            {
                ESP_LOGE(TAG, "HTTP GET failed with status code: %d", *code);
            }
            h->Close();
            return std::unique_ptr<Http>();
        }
        return h;
    };

    auto http = open_stream(0);
    if (!http)
    {
        is_downloading_ = false;
        download_aborted_ = true;
        return;
    }
    ESP_LOGI(TAG, "Started downloading audio stream, status: %d", *http->GetStatusCode());

    // 分块读取音频数据（使用堆分配，避免任务栈溢出）
    const size_t chunk_size = 4096; // 4KB每块
    char* buffer = (char*)heap_caps_malloc(chunk_size, MALLOC_CAP_8BIT);
    if (!buffer)
    {
        ESP_LOGE(TAG, "Failed to allocate HTTP read buffer");
        http->Close();
        is_downloading_ = false;
        download_aborted_ = true;
        return;
    }

    int reconnect_retries = 0;
    while (is_downloading_ && is_playing_)
    {
        // 上一轮重连失败时 http 为空，本轮先重试建连
        if (!http)
        {
            reconnect_retries++;
            if (reconnect_retries > MAX_RECONNECT_RETRIES)
            {
                ESP_LOGE(TAG, "Audio stream reconnect exhausted, abort current track");
                download_aborted_ = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(300 * reconnect_retries));
            http = open_stream(total_downloaded);
            if (http)
            {
                ESP_LOGI(TAG, "Audio stream resumed from offset %u, status: %d",
                         (unsigned)total_downloaded, *http->GetStatusCode());
            }
            continue;
        }

        auto read_result = http->Read(buffer, chunk_size);
        if (!read_result)
        {
            // 网络读失败：不要当成播放结束，重建连接按 Range 续传。
            // 播放线程看到 is_downloading_ 仍为 true，会继续等数据而不是切下一首。
            reconnect_retries++;
            ESP_LOGW(TAG, "Failed to read audio data: %s, reconnect %d/%d from offset %u",
                     read_result.error().ToString().c_str(), reconnect_retries,
                     MAX_RECONNECT_RETRIES, (unsigned)total_downloaded);
            http->Close();
            if (reconnect_retries > MAX_RECONNECT_RETRIES)
            {
                ESP_LOGE(TAG, "Audio stream reconnect exhausted, abort current track");
                download_aborted_ = true;
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(300 * reconnect_retries)); // 递增退避
            auto reconnected = open_stream(total_downloaded);
            if (!reconnected)
            {
                ESP_LOGW(TAG, "Reconnect failed, will retry");
                // 保留 http 为空，下一轮 Read 会再次失败并继续重试
                http = std::unique_ptr<Http>();
                continue;
            }
            http = std::move(reconnected);
            ESP_LOGI(TAG, "Audio stream resumed from offset %u, status: %d",
                     (unsigned)total_downloaded, *http->GetStatusCode());
            continue;
        }
        int bytes_read = *read_result;
        if (bytes_read == 0)
        {
            ESP_LOGI(TAG, "Audio stream download completed (EOF), total: %d bytes", total_downloaded);
            break;
        }
        // 读成功则清零重试计数
        reconnect_retries = 0;

        // 打印数据块信息
        // ESP_LOGI(TAG, "Downloaded chunk: %d bytes at offset %d", bytes_read, total_downloaded);

        // 安全地打印数据块的十六进制内容（前16字节）
        if (bytes_read >= 16)
        {
            // ESP_LOGI(TAG, "Data: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X ...",
            //         (unsigned char)buffer[0], (unsigned char)buffer[1], (unsigned char)buffer[2], (unsigned char)buffer[3],
            //         (unsigned char)buffer[4], (unsigned char)buffer[5], (unsigned char)buffer[6], (unsigned char)buffer[7],
            //         (unsigned char)buffer[8], (unsigned char)buffer[9], (unsigned char)buffer[10], (unsigned char)buffer[11],
            //         (unsigned char)buffer[12], (unsigned char)buffer[13], (unsigned char)buffer[14], (unsigned char)buffer[15]);
        }
        else
        {
            ESP_LOGI(TAG, "Data chunk too small: %d bytes", bytes_read);
        }

        // 只接受固件能解码的 MP3；AAC/M4A/WAV/FLAC/OGG 直接停止，
        // 否则无效帧会让 MP3 解码器反复失败，甚至破坏内存导致重启。
        if (total_downloaded == 0 && bytes_read >= 4)
        {
            bool is_mp3 = false;
            if (memcmp(buffer, "ID3", 3) == 0)
            {
                ESP_LOGI(TAG, "Detected MP3 file with ID3 tag");
                is_mp3 = true;
            }
            else if ((unsigned char)buffer[0] == 0xFF && ((unsigned char)buffer[1] & 0xE0) == 0xE0)
            {
                ESP_LOGI(TAG, "Detected MP3 file header");
                is_mp3 = true;
            }
            else if (memcmp(buffer, "RIFF", 4) == 0)
            {
                ESP_LOGW(TAG, "Detected WAV file (unsupported)");
            }
            else if (memcmp(buffer, "fLaC", 4) == 0)
            {
                ESP_LOGW(TAG, "Detected FLAC file (unsupported)");
            }
            else if (memcmp(buffer, "OggS", 4) == 0)
            {
                ESP_LOGW(TAG, "Detected OGG file (unsupported)");
            }
            else
            {
                ESP_LOGE(TAG, "Unknown audio format, first 4 bytes: %02X %02X %02X %02X",
                         (unsigned char)buffer[0], (unsigned char)buffer[1],
                         (unsigned char)buffer[2], (unsigned char)buffer[3]);
            }

            if (!is_mp3)
            {
                ESP_LOGE(TAG, "Unsupported audio format, stopping playback");
                heap_caps_free(buffer);
                http->Close();
                is_downloading_ = false;
                is_playing_ = false;
                {
                    std::lock_guard<std::mutex> lock(buffer_mutex_);
                    buffer_cv_.notify_all();
                }
                return;
            }
        }

        // 创建音频数据块
        uint8_t *chunk_data = (uint8_t *)heap_caps_malloc(bytes_read, MALLOC_CAP_8BIT);
        if (!chunk_data)
        {
            ESP_LOGE(TAG, "Failed to allocate memory for audio chunk");
            break;
        }
        memcpy(chunk_data, buffer, bytes_read);

        // 等待缓冲区有空间
        {
            std::unique_lock<std::mutex> lock(buffer_mutex_);
            buffer_cv_.wait(lock, [this]
                            { return buffer_size_ < MAX_BUFFER_SIZE || !is_downloading_; });

            if (is_downloading_)
            {
                audio_buffer_.push(AudioChunk(chunk_data, bytes_read));
                buffer_size_ += bytes_read;
                total_downloaded += bytes_read;

                // 通知播放线程有新数据
                buffer_cv_.notify_one();

                if (total_downloaded % (256 * 1024) == 0)
                { // 每256KB打印一次进度
                    ESP_LOGI(TAG, "Downloaded %d bytes, buffer size: %d", total_downloaded, buffer_size_);
                }
            }
            else
            {
                heap_caps_free(chunk_data);
                break;
            }
        }
    }

    if (http)
    {
        http->Close();
    }
    heap_caps_free(buffer);
    is_downloading_ = false;

    // 通知播放线程下载完成
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }

    ESP_LOGI(TAG, "Audio stream download thread finished");
}

// 流式播放音频数据
void Esp32Music::PlayAudioStream()
{
    ESP_LOGI(TAG, "Starting audio stream playback");

    auto &app = Application::GetInstance();

    // 初始化时间跟踪变量
    current_play_time_ms_ = 0;
    last_frame_time_ms_ = 0;
    total_frames_decoded_ = 0;

    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec)
    {
        ESP_LOGE(TAG, "Audio codec not available");
        is_playing_ = false;
        return;
    }
    // 换歌时 TTS 播完后省电定时器可能已关闭输出，这里主动重新启用，
    // 不能因为瞬间 output_enabled=false 就退出（否则换歌后永久无声）。
    if (!codec->output_enabled())
    {
        ESP_LOGI(TAG, "Re-enabling audio output for music playback");
        codec->EnableOutput(true);
    }

    if (!mp3_decoder_initialized_)
    {
        ESP_LOGE(TAG, "MP3 decoder not initialized");
        is_playing_ = false;
        return;
    }

    // 等待缓冲区有足够数据开始播放
    {
        std::unique_lock<std::mutex> lock(buffer_mutex_);
        buffer_cv_.wait(lock, [this]
                        { return buffer_size_ >= MIN_BUFFER_SIZE || !is_playing_ ||
                                 (!is_downloading_ && !audio_buffer_.empty()); });
    }

    ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986");
    ESP_LOGI(TAG, "Starting playback with buffer size: %d", buffer_size_);

    size_t total_played = 0;
    uint8_t *mp3_input_buffer = nullptr;
    int bytes_left = 0;
    uint8_t *read_ptr = nullptr;

    // 分配MP3输入缓冲区
    mp3_input_buffer = (uint8_t *)heap_caps_malloc(8192, MALLOC_CAP_8BIT);
    if (!mp3_input_buffer)
    {
        ESP_LOGE(TAG, "Failed to allocate MP3 input buffer");
        is_playing_ = false;
        return;
    }

    // MP3 解码输出缓冲区放到堆上，避免超过任务栈帧限制
    auto pcm_buffer = (int16_t *)heap_caps_malloc(2304 * sizeof(int16_t), MALLOC_CAP_8BIT);
    if (!pcm_buffer)
    {
        ESP_LOGE(TAG, "Failed to allocate PCM decode buffer");
        heap_caps_free(mp3_input_buffer);
        is_playing_ = false;
        return;
    }

    // 标记是否已经处理过ID3标签
    bool id3_processed = false;

    while (is_playing_)
    {
        // 等待设备回到 Idle 后再送 PCM（AddAudioData 在非 Idle 会丢弃 PCM）。
        // 与下载线程共用等待逻辑：TTS 播完前不解码不送音频，避免抢占 TTS。
        if (!WaitForIdleState("playback", is_playing_))
        {
            break;
        }

        // 防止异常帧让解码器把长度改坏，进而写越界缓冲区
        if (bytes_left < 0 || bytes_left > 8192)
        {
            ESP_LOGW(TAG, "Reset invalid decoder buffer length: %d", bytes_left);
            bytes_left = 0;
            read_ptr = mp3_input_buffer;
        }

        // 设备状态检查通过，显示当前播放的歌名
        std::string display_song_name;
        {
            std::lock_guard<std::mutex> lock(status_mutex_);
            display_song_name = current_song_name_;
        }
        if (!song_name_displayed_ && !display_song_name.empty())
        {
            auto &board = Board::GetInstance();
            auto display = board.GetDisplay();
            if (display)
            {
                // 格式化歌名显示为《歌名》播放中...
                std::string formatted_song_name = "《" + display_song_name + "》播放中...";
                display->SetMusicInfo(formatted_song_name.c_str());
                ESP_LOGI(TAG, "Displaying song name: %s", formatted_song_name.c_str());
                song_name_displayed_ = true;
            }

            // 根据显示模式启动相应的显示功能
            if (display)
            {
                if (display_mode_ == DISPLAY_MODE_SPECTRUM)
                {
                    display->start();
                    ESP_LOGI(TAG, "Display start() called for spectrum visualization");
                }
                else
                {
                    ESP_LOGI(TAG, "Lyrics display mode active, FFT visualization disabled");
                }
            }
        }

        // 如果需要更多MP3数据，从缓冲区读取
        if (bytes_left < 4096)
        { // 保持至少4KB数据用于解码
            AudioChunk chunk;

            // 从缓冲区获取音频数据
            {
                std::unique_lock<std::mutex> lock(buffer_mutex_);
                if (audio_buffer_.empty())
                {
                    if (!is_downloading_)
                    {
                        // 下载完成且缓冲区为空，播放结束
                        ESP_LOGI(TAG, "Playback finished, total played: %d bytes", total_played);
                        break;
                    }
                    // 等待新数据
                    buffer_cv_.wait(lock, [this]
                                    { return !audio_buffer_.empty() || !is_downloading_; });
                    if (audio_buffer_.empty())
                    {
                        continue;
                    }
                }

                chunk = audio_buffer_.front();
                audio_buffer_.pop();
                buffer_size_ -= chunk.size;

                // 通知下载线程缓冲区有空间
                buffer_cv_.notify_one();
            }

            // 将新数据添加到MP3输入缓冲区
            if (chunk.data && chunk.size > 0)
            {
                // 移动剩余数据到缓冲区开头
                if (bytes_left > 0 && read_ptr != mp3_input_buffer)
                {
                    memmove(mp3_input_buffer, read_ptr, bytes_left);
                }

                // 检查缓冲区空间
                size_t space_available = 8192 - bytes_left;
                size_t copy_size = std::min(chunk.size, space_available);

                // 复制新数据
                memcpy(mp3_input_buffer + bytes_left, chunk.data, copy_size);
                bytes_left += copy_size;
                read_ptr = mp3_input_buffer;

                // 检查并跳过ID3标签（仅在开始时处理一次）
                if (!id3_processed && bytes_left >= 10)
                {
                    size_t id3_skip = SkipId3Tag(read_ptr, bytes_left);
                    if (id3_skip > 0)
                    {
                        read_ptr += id3_skip;
                        bytes_left -= id3_skip;
                        ESP_LOGI(TAG, "Skipped ID3 tag: %u bytes", (unsigned int)id3_skip);
                    }
                    id3_processed = true;
                }

                // 释放chunk内存
                heap_caps_free(chunk.data);
            }
        }

        // 尝试找到MP3帧同步
        int sync_offset = MP3FindSyncWord(read_ptr, bytes_left);
        if (sync_offset < 0)
        {
            ESP_LOGW(TAG, "No MP3 sync word found, skipping %d bytes", bytes_left);
            bytes_left = 0;
            continue;
        }

        // 跳过到同步位置
        if (sync_offset > 0)
        {
            read_ptr += sync_offset;
            bytes_left -= sync_offset;
        }

        // 解码MP3帧
        int decode_result = MP3Decode(mp3_decoder_, &read_ptr, &bytes_left, pcm_buffer, 0);

        if (decode_result == 0)
        {
            // 解码成功，获取帧信息
            MP3GetLastFrameInfo(mp3_decoder_, &mp3_frame_info_);
            total_frames_decoded_++;

            // 基本的帧信息有效性检查，防止除零错误
            if (mp3_frame_info_.samprate == 0 || mp3_frame_info_.nChans == 0)
            {
                ESP_LOGW(TAG, "Invalid frame info: rate=%d, channels=%d, skipping",
                         mp3_frame_info_.samprate, mp3_frame_info_.nChans);
                continue;
            }

            // 计算当前帧的持续时间(毫秒)
            int frame_duration_ms = (mp3_frame_info_.outputSamps * 1000) /
                                    (mp3_frame_info_.samprate * mp3_frame_info_.nChans);

            // 更新当前播放时间
            current_play_time_ms_ += frame_duration_ms;

            ESP_LOGD(TAG, "Frame %d: time=%lldms, duration=%dms, rate=%d, ch=%d",
                     total_frames_decoded_, current_play_time_ms_, frame_duration_ms,
                     mp3_frame_info_.samprate, mp3_frame_info_.nChans);

            // 更新歌词显示
            int buffer_latency_ms = 600; // 实测调整值
            UpdateLyricDisplay(current_play_time_ms_ + buffer_latency_ms);

            // 将PCM数据发送到Application的音频解码队列
            if (mp3_frame_info_.outputSamps > 0)
            {
                int16_t *final_pcm_data = pcm_buffer;
                int final_sample_count = mp3_frame_info_.outputSamps;
                std::vector<int16_t> mono_buffer;

                // 如果是双通道，转换为单通道混合
                if (mp3_frame_info_.nChans == 2)
                {
                    // 双通道转单通道：将左右声道混合
                    int stereo_samples = mp3_frame_info_.outputSamps; // 包含左右声道的总样本数
                    int mono_samples = stereo_samples / 2;            // 实际的单声道样本数

                    mono_buffer.resize(mono_samples);

                    for (int i = 0; i < mono_samples; ++i)
                    {
                        // 混合左右声道 (L + R) / 2
                        int left = pcm_buffer[i * 2];      // 左声道
                        int right = pcm_buffer[i * 2 + 1]; // 右声道
                        mono_buffer[i] = (int16_t)((left + right) / 2);
                    }

                    final_pcm_data = mono_buffer.data();
                    final_sample_count = mono_samples;

                    ESP_LOGD(TAG, "Converted stereo to mono: %d -> %d samples",
                             stereo_samples, mono_samples);
                }
                else if (mp3_frame_info_.nChans == 1)
                {
                    // 已经是单声道，无需转换
                    ESP_LOGD(TAG, "Already mono audio: %d samples", final_sample_count);
                }
                else
                {
                    ESP_LOGW(TAG, "Unsupported channel count: %d, treating as mono",
                             mp3_frame_info_.nChans);
                }

                // 创建AudioStreamPacket
                AudioStreamPacket packet;
                packet.sample_rate = mp3_frame_info_.samprate;
                packet.frame_duration = 60; // 使用Application默认的帧时长
                packet.timestamp = 0;

                // 将int16_t PCM数据转换为uint8_t字节数组
                size_t pcm_size_bytes = final_sample_count * sizeof(int16_t);
                packet.payload.resize(pcm_size_bytes);
                memcpy(packet.payload.data(), final_pcm_data, pcm_size_bytes);

                if (final_pcm_data_fft == nullptr || final_pcm_data_fft_samples_ < final_sample_count)
                {
                    if (final_pcm_data_fft != nullptr)
                    {
                        heap_caps_free(final_pcm_data_fft);
                    }
                    final_pcm_data_fft = (int16_t *)heap_caps_malloc(
                        final_sample_count * sizeof(int16_t),
                        MALLOC_CAP_8BIT);
                    final_pcm_data_fft_samples_ = final_pcm_data_fft ? final_sample_count : 0;
                }

                if (final_pcm_data_fft != nullptr)
                {
                    memcpy(final_pcm_data_fft, final_pcm_data,
                           final_sample_count * sizeof(int16_t));
                }

                ESP_LOGD(TAG, "Sending %d PCM samples (%d bytes, rate=%d, channels=%d->1) to Application",
                         final_sample_count, pcm_size_bytes, mp3_frame_info_.samprate, mp3_frame_info_.nChans);

                // 发送到Application的音频解码队列
                app.AddAudioData(std::move(packet));
                total_played += pcm_size_bytes;

                // 打印播放进度
                if (total_played % (128 * 1024) == 0)
                {
                    ESP_LOGI(TAG, "Played %d bytes, buffer size: %d", total_played, buffer_size_);
                }
            }
        }
        else
        {
            // 解码失败
            ESP_LOGW(TAG, "MP3 decode failed with error: %d", decode_result);

            // 跳过一些字节继续尝试
            if (bytes_left > 1)
            {
                read_ptr++;
                bytes_left--;
            }
            else
            {
                bytes_left = 0;
            }
        }
    }

    // 清理
    if (mp3_input_buffer)
    {
        heap_caps_free(mp3_input_buffer);
    }
    if (pcm_buffer)
    {
        heap_caps_free(pcm_buffer);
    }

    // 播放结束时进行基本清理，但不调用StopStreaming避免线程自我等待
    ESP_LOGI(TAG, "Audio stream playback finished, total played: %d bytes", total_played);
    ESP_LOGI(TAG, "Performing basic cleanup from play thread");

    // 停止播放标志
    is_playing_ = false;

    // 只在频谱显示模式下才停止FFT显示
    if (display_mode_ == DISPLAY_MODE_SPECTRUM)
    {
        auto &board = Board::GetInstance();
        auto display = board.GetDisplay();
        if (display)
        {
            display->stopFft();
            ESP_LOGI(TAG, "Stopped FFT display from play thread (spectrum mode)");
        }
    }
    else
    {
        ESP_LOGI(TAG, "Not in spectrum mode, skipping FFT stop");
    }

    // 网络异常中断（非正常 EOF）：不要当成播放完成去切下一首，
    // 而是重播当前曲目，最多重试 3 次，避免无限循环。
    if (download_aborted_.load())
    {
        int retries = abort_retry_count_.load();
        if (retries < 3)
        {
            abort_retry_count_ = retries + 1;
            ESP_LOGW(TAG, "Playback ended by network error, retry current track (%d/3)", retries + 1);
            Application::GetInstance().Schedule([this]() {
                if (!is_playing_ && !is_downloading_)
                {
                    RetryCurrentTrack();
                }
            });
        }
        else
        {
            ESP_LOGE(TAG, "Network retry exhausted, skip to next track");
            abort_retry_count_ = 0;
            // 重试耗尽，按正常结束处理，切下一首
            ScheduleNextTrackAfterPlayback();
        }
        return;
    }

    // 正常 EOF：重置网络重试计数，按模式切下一首
    abort_retry_count_ = 0;
    ScheduleNextTrackAfterPlayback();
}

// 正常播放结束后，按歌单模式调度下一首（主任务执行）
void Esp32Music::ScheduleNextTrackAfterPlayback()
{
    // 歌单自动续播：不能在播放线程里直接切歌（StartStreaming 会 join 自己），
    // 必须切回主任务执行。next_scheduled_ 防止重复排期。
    bool has_next = false;
    size_t next_index = 0;
    {
        std::lock_guard<std::mutex> lock(playlist_mutex_);
        if (playlist_active_ && !playlist_paused_ && !playlist_.empty())
        {
            switch (play_mode_.load())
            {
            case PlayMode::LoopOne:
                next_index = playlist_index_;
                has_next = true;
                break;
            case PlayMode::Shuffle:
                next_index = esp_random() % playlist_.size();
                if (playlist_.size() > 1 && next_index == playlist_index_)
                {
                    next_index = (next_index + 1) % playlist_.size();
                }
                has_next = true;
                break;
            case PlayMode::LoopAll:
                next_index = (playlist_index_ + 1) % playlist_.size();
                has_next = true;
                break;
            case PlayMode::Sequential:
            default:
                if (playlist_index_ + 1 < playlist_.size())
                {
                    next_index = playlist_index_ + 1;
                    has_next = true;
                }
                else
                {
                    ESP_LOGI(TAG, "Playlist finished");
                    playlist_active_ = false;
                }
                break;
            }
        }
    }
    if (has_next && !next_scheduled_.exchange(true))
    {
        ESP_LOGI(TAG, "Scheduling next playlist track (mode=%d)", (int)play_mode_.load());
        Application::GetInstance().Schedule([this, next_index]() {
            // PauseStreaming() 会把 next_scheduled_ 置 false，用于取消唤醒后仍排队切歌
            if (next_scheduled_.exchange(false) && !is_playing_ && !is_downloading_)
            {
                PlayPlaylistTrack(next_index);
            }
        });
    }
}

// 清空音频缓冲区
void Esp32Music::ClearAudioBuffer()
{
    std::lock_guard<std::mutex> lock(buffer_mutex_);

    while (!audio_buffer_.empty())
    {
        AudioChunk chunk = audio_buffer_.front();
        audio_buffer_.pop();
        if (chunk.data)
        {
            heap_caps_free(chunk.data);
        }
    }

    buffer_size_ = 0;
    ESP_LOGI(TAG, "Audio buffer cleared");
}

// 初始化MP3解码器
bool Esp32Music::InitializeMp3Decoder()
{
    mp3_decoder_ = MP3InitDecoder();
    if (mp3_decoder_ == nullptr)
    {
        ESP_LOGE(TAG, "Failed to initialize MP3 decoder");
        mp3_decoder_initialized_ = false;
        return false;
    }

    mp3_decoder_initialized_ = true;
    ESP_LOGI(TAG, "MP3 decoder initialized successfully");
    return true;
}

// 清理MP3解码器
void Esp32Music::CleanupMp3Decoder()
{
    if (mp3_decoder_ != nullptr)
    {
        MP3FreeDecoder(mp3_decoder_);
        mp3_decoder_ = nullptr;
    }
    mp3_decoder_initialized_ = false;
    ESP_LOGI(TAG, "MP3 decoder cleaned up");
}

// 重置采样率到原始值
void Esp32Music::ResetSampleRate()
{
    auto &board = Board::GetInstance();
    auto codec = board.GetAudioCodec();
    if (codec && codec->original_output_sample_rate() > 0 &&
        codec->output_sample_rate() != codec->original_output_sample_rate())
    {
        ESP_LOGI(TAG, "重置采样率：从 %d Hz 重置到原始值 %d Hz",
                 codec->output_sample_rate(), codec->original_output_sample_rate());
        if (codec->SetOutputSampleRate(-1))
        { // -1 表示重置到原始值
            ESP_LOGI(TAG, "成功重置采样率到原始值: %d Hz", codec->output_sample_rate());
        }
        else
        {
            ESP_LOGW(TAG, "无法重置采样率到原始值");
        }
    }
}

// 跳过MP3文件开头的ID3标签
size_t Esp32Music::SkipId3Tag(uint8_t *data, size_t size)
{
    if (!data || size < 10)
    {
        return 0;
    }

    // 检查ID3v2标签头 "ID3"
    if (memcmp(data, "ID3", 3) != 0)
    {
        return 0;
    }

    // 计算标签大小（synchsafe integer格式）
    uint32_t tag_size = ((uint32_t)(data[6] & 0x7F) << 21) |
                        ((uint32_t)(data[7] & 0x7F) << 14) |
                        ((uint32_t)(data[8] & 0x7F) << 7) |
                        ((uint32_t)(data[9] & 0x7F));

    // ID3v2头部(10字节) + 标签内容
    size_t total_skip = 10 + tag_size;

    // 确保不超过可用数据大小
    if (total_skip > size)
    {
        total_skip = size;
    }

    ESP_LOGI(TAG, "Found ID3v2 tag, skipping %u bytes", (unsigned int)total_skip);
    return total_skip;
}

// 下载歌词
bool Esp32Music::DownloadLyrics(const std::string &lyric_url)
{
    ESP_LOGI(TAG, "Downloading lyrics from: %s", lyric_url.c_str());

    // 检查URL是否为空
    if (lyric_url.empty())
    {
        ESP_LOGE(TAG, "Lyric URL is empty!");
        return false;
    }

    // 添加重试逻辑
    const int max_retries = 3;
    int retry_count = 0;
    bool success = false;
    std::string lyric_content;
    std::string current_url = lyric_url;
    int redirect_count = 0;
    const int max_redirects = 5; // 最多允许5次重定向

    while (retry_count < max_retries && !success && redirect_count < max_redirects)
    {
        if (retry_count > 0)
        {
            ESP_LOGI(TAG, "Retrying lyric download (attempt %d of %d)", retry_count + 1, max_retries);
            // 重试前暂停一下
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }

        // 使用Board提供的HTTP客户端
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        if (!http)
        {
            ESP_LOGE(TAG, "Failed to create HTTP client for lyric download");
            retry_count++;
            continue;
        }

        // 设置基本请求头
        http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        http->SetHeader("Accept", "text/plain");

        // 添加ESP32认证头
        add_auth_headers(http.get());

        // 打开GET连接
        ESP_LOGI(TAG, "小智开源音乐固件qq交流群:826072986");
        auto lyric_opened = http->Open("GET", current_url);
        if (!lyric_opened)
        {
            ESP_LOGE(TAG, "Failed to open HTTP connection for lyrics: %s",
                     lyric_opened.error().ToString().c_str());
            retry_count++;
            continue;
        }

        // 检查HTTP状态码
        auto status_code = http->GetStatusCode();
        if (!status_code)
        {
            ESP_LOGE(TAG, "Failed to get lyric status: %s", status_code.error().ToString().c_str());
            http->Close();
            retry_count++;
            continue;
        }
        ESP_LOGI(TAG, "Lyric download HTTP status code: %d", *status_code);

        // 处理重定向 - 由于Http类没有GetHeader方法，我们只能根据状态码判断
        if (*status_code == 301 || *status_code == 302 || *status_code == 303 ||
            *status_code == 307 || *status_code == 308)
        {
            ESP_LOGW(TAG, "Received redirect status %d but cannot follow redirect (no GetHeader method)",
                     *status_code);
            http->Close();
            retry_count++;
            continue;
        }

        // 非200系列状态码视为错误
        if (*status_code < 200 || *status_code >= 300)
        {
            ESP_LOGE(TAG, "HTTP GET failed with status code: %d", *status_code);
            http->Close();
            retry_count++;
            continue;
        }

        // 读取响应
        lyric_content.clear();
        char buffer[1024];
        bool read_error = false;
        int total_read = 0;

        ESP_LOGD(TAG, "Starting to read lyric content");

        while (true)
        {
            auto read_result = http->Read(buffer, sizeof(buffer) - 1);
            if (!read_result)
            {
                // 读取失败时，如果已经拿到部分数据就按成功处理
                if (!lyric_content.empty())
                {
                    ESP_LOGW(TAG, "Lyric HTTP read failed (%s), keeping %d bytes",
                             read_result.error().ToString().c_str(), lyric_content.length());
                    success = true;
                }
                else
                {
                    ESP_LOGE(TAG, "Failed to read lyric data: %s",
                             read_result.error().ToString().c_str());
                    read_error = true;
                }
                break;
            }

            int bytes_read = *read_result;
            if (bytes_read > 0)
            {
                buffer[bytes_read] = '\0';
                lyric_content += buffer;
                total_read += bytes_read;

                if (total_read % 4096 == 0)
                {
                    ESP_LOGD(TAG, "Downloaded %d bytes so far", total_read);
                }
            }
            else
            {
                ESP_LOGD(TAG, "Lyric download completed, total bytes: %d", total_read);
                success = true;
                break;
            }
        }

        http->Close();

        if (read_error)
        {
            retry_count++;
            continue;
        }

        // 如果成功读取数据，跳出重试循环
        if (success)
        {
            break;
        }
    }

    // 检查是否超过了最大重试次数
    if (retry_count >= max_retries)
    {
        ESP_LOGE(TAG, "Failed to download lyrics after %d attempts", max_retries);
        return false;
    }

    // 记录前几个字节的数据，帮助调试
    if (!lyric_content.empty())
    {
        size_t preview_size = std::min(lyric_content.size(), size_t(50));
        std::string preview = lyric_content.substr(0, preview_size);
        ESP_LOGD(TAG, "Lyric content preview (%d bytes): %s", lyric_content.length(), preview.c_str());
    }
    else
    {
        ESP_LOGE(TAG, "Failed to download lyrics or lyrics are empty");
        return false;
    }

    ESP_LOGI(TAG, "Lyrics downloaded successfully, size: %d bytes", lyric_content.length());
    return ParseLyrics(lyric_content);
}

// 解析歌词
bool Esp32Music::ParseLyrics(const std::string &lyric_content)
{
    ESP_LOGI(TAG, "Parsing lyrics content");

    // 使用锁保护lyrics_数组访问
    std::lock_guard<std::mutex> lock(lyrics_mutex_);

    lyrics_.clear();

    // 按行分割歌词内容
    std::istringstream stream(lyric_content);
    std::string line;

    while (std::getline(stream, line))
    {
        // 去除行尾的回车符
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }

        // 跳过空行
        if (line.empty())
        {
            continue;
        }

        // 解析LRC格式: [mm:ss.xx]歌词文本
        if (line.length() > 10 && line[0] == '[')
        {
            size_t close_bracket = line.find(']');
            if (close_bracket != std::string::npos)
            {
                std::string tag_or_time = line.substr(1, close_bracket - 1);
                std::string content = line.substr(close_bracket + 1);

                // 检查是否是元数据标签而不是时间戳
                // 元数据标签通常是 [ti:标题], [ar:艺术家], [al:专辑] 等
                size_t colon_pos = tag_or_time.find(':');
                if (colon_pos != std::string::npos)
                {
                    std::string left_part = tag_or_time.substr(0, colon_pos);

                    // 检查冒号左边是否是时间（数字）
                    bool is_time_format = true;
                    for (char c : left_part)
                    {
                        if (!isdigit(c))
                        {
                            is_time_format = false;
                            break;
                        }
                    }

                    // 如果不是时间格式，跳过这一行（元数据标签）
                    if (!is_time_format)
                    {
                        // 可以在这里处理元数据，例如提取标题、艺术家等信息
                        ESP_LOGD(TAG, "Skipping metadata tag: [%s]", tag_or_time.c_str());
                        continue;
                    }

                    // 是时间格式，解析时间戳（不用异常，IDF 默认 -fno-exceptions）
                    int minutes = 0;
                    float seconds = 0.0f;
                    if (sscanf(tag_or_time.c_str(), "%d:%f", &minutes, &seconds) == 2)
                    {
                        int timestamp_ms = minutes * 60 * 1000 + (int)(seconds * 1000);

                        // 安全处理歌词文本，确保UTF-8编码正确
                        std::string safe_lyric_text;
                        if (!content.empty())
                        {
                            safe_lyric_text = content;
                            safe_lyric_text.shrink_to_fit();
                        }

                        lyrics_.push_back(std::make_pair(timestamp_ms, safe_lyric_text));

                        if (!safe_lyric_text.empty())
                        {
                            size_t log_len = std::min(safe_lyric_text.length(), size_t(50));
                            std::string log_text = safe_lyric_text.substr(0, log_len);
                            ESP_LOGD(TAG, "Parsed lyric: [%d ms] %s", timestamp_ms, log_text.c_str());
                        }
                        else
                        {
                            ESP_LOGD(TAG, "Parsed lyric: [%d ms] (empty)", timestamp_ms);
                        }
                    }
                    else
                    {
                        ESP_LOGW(TAG, "Failed to parse time: %s", tag_or_time.c_str());
                    }
                }
            }
        }
    }

    // 按时间戳排序
    std::sort(lyrics_.begin(), lyrics_.end());

    ESP_LOGI(TAG, "Parsed %d lyric lines", lyrics_.size());
    return !lyrics_.empty();
}

// 歌词显示线程
void Esp32Music::LyricDisplayThread()
{
    ESP_LOGI(TAG, "Lyric display thread started");

    if (!DownloadLyrics(current_lyric_url_))
    {
        ESP_LOGE(TAG, "Failed to download or parse lyrics");
        is_lyric_running_ = false;
        return;
    }

    // 定期检查是否需要更新显示(频率可以降低)
    while (is_lyric_running_ && is_playing_)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    ESP_LOGI(TAG, "Lyric display thread finished");
}

void Esp32Music::UpdateLyricDisplay(int64_t current_time_ms)
{
    std::lock_guard<std::mutex> lock(lyrics_mutex_);

    if (lyrics_.empty())
    {
        return;
    }

    // 查找当前应该显示的歌词
    int new_lyric_index = -1;

    // 从当前歌词索引开始查找，提高效率
    int start_index = (current_lyric_index_.load() >= 0) ? current_lyric_index_.load() : 0;

    // 正向查找：找到最后一个时间戳小于等于当前时间的歌词
    for (int i = start_index; i < (int)lyrics_.size(); i++)
    {
        if (lyrics_[i].first <= current_time_ms)
        {
            new_lyric_index = i;
        }
        else
        {
            break; // 时间戳已超过当前时间
        }
    }

    // 如果没有找到(可能当前时间比第一句歌词还早)，显示空
    if (new_lyric_index == -1)
    {
        new_lyric_index = -1;
    }

    // 如果歌词索引发生变化，更新显示
    if (new_lyric_index != current_lyric_index_)
    {
        current_lyric_index_ = new_lyric_index;

        auto &board = Board::GetInstance();
        auto display = board.GetDisplay();
        if (display)
        {
            std::string lyric_text;

            if (current_lyric_index_ >= 0 && current_lyric_index_ < (int)lyrics_.size())
            {
                lyric_text = lyrics_[current_lyric_index_].second;
            }

            // 显示歌词
            display->SetChatMessage("lyric", lyric_text.c_str());

            ESP_LOGD(TAG, "Lyric update at %lldms: %s",
                     current_time_ms,
                     lyric_text.empty() ? "(no lyric)" : lyric_text.c_str());
        }
    }
}

// 删除复杂的认证初始化方法，使用简单的静态函数

// 删除复杂的类方法，使用简单的静态函数

// 显示模式控制方法实现
void Esp32Music::SetDisplayMode(DisplayMode mode)
{
    DisplayMode old_mode = display_mode_.load();
    display_mode_ = mode;

    ESP_LOGI(TAG, "Display mode changed from %s to %s",
             (old_mode == DISPLAY_MODE_SPECTRUM) ? "SPECTRUM" : "LYRICS",
             (mode == DISPLAY_MODE_SPECTRUM) ? "SPECTRUM" : "LYRICS");
}
