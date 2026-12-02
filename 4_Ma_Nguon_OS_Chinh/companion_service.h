#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

class SesameFaceDisplay;

class CompanionService {
public:
    static CompanionService& GetInstance();

    void Start(SesameFaceDisplay* display);
    void Stop();
    void StopYouTubePlayback();
    void ReleaseYouTubeResources();
    bool IsYouTubeStreamActive() const { return youtube_stream_active_.load(std::memory_order_acquire); }
    bool IsYouTubePaused() const { return youtube_paused_.load(std::memory_order_acquire); }
    void SetYouTubePaused(bool paused) { youtube_paused_.store(paused, std::memory_order_release); }
    void ToggleYouTubePaused() { youtube_paused_.store(!youtube_paused_.load(std::memory_order_acquire), std::memory_order_release); }

    void NotifyFromPhone(const std::string& app, const std::string& message);
    void BroadcastWsStatus();

private:
    CompanionService();
    ~CompanionService();

    void StartHttpServer();
    void StopHttpServer();
    void FetchWeather();
    static void ServiceTask(void* arg);

    static esp_err_t IndexHandler(httpd_req_t* req);
    static esp_err_t NotifyGetHandler(httpd_req_t* req);
    static esp_err_t NotifyPostHandler(httpd_req_t* req);
    static esp_err_t EmotionHandler(httpd_req_t* req);
    static esp_err_t AutoCycleHandler(httpd_req_t* req);
    static esp_err_t ComboHandler(httpd_req_t* req);
    static esp_err_t LockHandler(httpd_req_t* req);
    static esp_err_t VolumeHandler(httpd_req_t* req);
    static esp_err_t SoundHandler(httpd_req_t* req);
    static esp_err_t MusicListHandler(httpd_req_t* req);
    static esp_err_t MusicPlayHandler(httpd_req_t* req);
    static esp_err_t MusicStopHandler(httpd_req_t* req);
    static esp_err_t MusicDeleteHandler(httpd_req_t* req);
    static esp_err_t MusicUploadHandler(httpd_req_t* req);
    static esp_err_t MusicSetGenreHandler(httpd_req_t* req);
    static esp_err_t MusicRescanHandler(httpd_req_t* req);
    static esp_err_t MusicNextHandler(httpd_req_t* req);
    static esp_err_t MusicPrevHandler(httpd_req_t* req);
    static esp_err_t MusicRepeatHandler(httpd_req_t* req);
    static esp_err_t MusicComboHandler(httpd_req_t* req);
    static esp_err_t AiVoiceHandler(httpd_req_t* req);
    static esp_err_t RgbModeHandler(httpd_req_t* req);
    static esp_err_t RgbConfigHandler(httpd_req_t* req);
    static esp_err_t RgbFavSaveHandler(httpd_req_t* req);
    static esp_err_t RgbFavDeleteHandler(httpd_req_t* req);
    static esp_err_t RgbFavApplyHandler(httpd_req_t* req);
    static esp_err_t StatusHandler(httpd_req_t* req);
    static esp_err_t YouTubeHandler(httpd_req_t* req);
    static esp_err_t YouTubeStreamHandler(httpd_req_t* req);
    static void YouTubeSessionFree(void* ctx);
    static void YouTubeAudioTask(void* arg);
    static void YouTubeVideoTask(void* arg);
    static esp_err_t SdFormatHandler(httpd_req_t* req);
    static esp_err_t SdRescanHandler(httpd_req_t* req);
    static esp_err_t AudioDiagSelfTestHandler(httpd_req_t* req);
    static esp_err_t AudioDiagStatusHandler(httpd_req_t* req);
    static esp_err_t AudioDiagMonitorHandler(httpd_req_t* req);
    static esp_err_t AudioDiagResetHandler(httpd_req_t* req);
    static esp_err_t SystemResourcesHandler(httpd_req_t* req);
    static esp_err_t SystemResourceModeHandler(httpd_req_t* req);
    static esp_err_t ScreenSaverStatusHandler(httpd_req_t* req);
    static esp_err_t ScreenSaverControlHandler(httpd_req_t* req);
    static esp_err_t ScreenSaverUploadHandler(httpd_req_t* req);
    static esp_err_t ScreenSaverDeleteHandler(httpd_req_t* req);
    static esp_err_t WallpaperListHandler(httpd_req_t* req);
    static esp_err_t WallpaperSetHandler(httpd_req_t* req);
    static esp_err_t WallpaperUploadHandler(httpd_req_t* req);
    static esp_err_t WallpaperDeleteHandler(httpd_req_t* req);
    static esp_err_t StorageInfoHandler(httpd_req_t* req);
    static esp_err_t OsControlHandler(httpd_req_t* req);
    static esp_err_t MusicPauseHandler(httpd_req_t* req);
    static esp_err_t NavigationHandler(httpd_req_t* req);
    static esp_err_t WsControlHandler(httpd_req_t* req);
    static esp_err_t AuthHandler(httpd_req_t* req);
    static esp_err_t FsListHandler(httpd_req_t* req);
    static esp_err_t FsDownloadHandler(httpd_req_t* req);
    static esp_err_t FsUploadHandler(httpd_req_t* req);
    static esp_err_t FsDeleteHandler(httpd_req_t* req);
    static esp_err_t ScreenshotHandler(httpd_req_t* req);
    static esp_err_t DisplayStatusHandler(httpd_req_t* req);
    static esp_err_t MusicStatusHandler(httpd_req_t* req);
    static esp_err_t NavigationMapFrameHandler(httpd_req_t* req);

    struct YouTubeAudioPacket {
        uint32_t pts_ms = 0;
        int16_t samples[480];
    };

    struct YouTubeVideoFrame {
        uint32_t generation;
        uint32_t pts_ms;
        size_t jpeg_len;
        uint8_t jpeg_data[1];
    };

    struct YouTubeTelemetry {
        uint32_t window_start_ms = 0;
        uint32_t frames_rendered = 0;
        uint32_t frames_dropped = 0;
        uint32_t audio_underruns = 0;
        uint32_t audio_packets_played = 0;
        uint32_t bytes_received = 0;
        uint32_t decode_time_us_total = 0;
        uint32_t decode_time_us_max = 0;
        uint32_t decode_time_us_min = 0xFFFFFFFF;
        uint32_t display_time_us_total = 0;

        uint32_t total_frames_rendered = 0;
        uint32_t total_frames_dropped = 0;
        uint32_t total_audio_underruns = 0;
        uint32_t total_audio_packets = 0;
        float fps_min = 999.0f;
        float fps_max = 0.0f;
        float fps_avg_global = 0.0f;
        uint32_t session_start_ms = 0;

        uint32_t latest_video_pts = 0;
        uint32_t latest_audio_pts = 0;
        int32_t latest_av_sync_offset = 0;
        int32_t av_sync_offset_min = 999;
        int32_t av_sync_offset_max = -999;
        int32_t av_sync_offset_sum = 0;
        uint32_t av_sync_samples = 0;

        void Reset() {
            window_start_ms = 0;
            frames_rendered = 0;
            frames_dropped = 0;
            audio_underruns = 0;
            audio_packets_played = 0;
            bytes_received = 0;
            decode_time_us_total = 0;
            decode_time_us_max = 0;
            decode_time_us_min = 0xFFFFFFFF;
            display_time_us_total = 0;
            total_frames_rendered = 0;
            total_frames_dropped = 0;
            total_audio_underruns = 0;
            total_audio_packets = 0;
            fps_min = 999.0f;
            fps_max = 0.0f;
            fps_avg_global = 0.0f;
            session_start_ms = 0;
            latest_video_pts = 0;
            latest_audio_pts = 0;
            latest_av_sync_offset = 0;
            av_sync_offset_min = 999;
            av_sync_offset_max = -999;
            av_sync_offset_sum = 0;
            av_sync_samples = 0;
        }
    };

    bool InitializeYouTubeWorkers();
    esp_err_t StartYouTubeStream(int socket_fd);
    void StopYouTubeStream(int socket_fd);
    bool StopYouTubeStreamIfIdle(int socket_fd);
    bool StopYouTubeStreamLocked(int socket_fd);
    void ReleaseVideoFrameSlot(YouTubeVideoFrame* frame);
    void RecordVideoTelemetry(int64_t decode_us, int64_t disp_us);

    SesameFaceDisplay* display_ = nullptr;
    httpd_handle_t     server_  = nullptr;
    TaskHandle_t       service_task_handle_ = nullptr;
    bool               service_task_uses_caps_ = false;
    bool               running_ = false;

    static constexpr size_t kMaxYoutubeJpegBytes = 44 * 1024;
    static constexpr size_t kMaxYoutubeWsFrameBytes = 48 * 1024;
    static constexpr size_t kYoutubeAudioQueueLength = 4;
    static constexpr size_t kYoutubeAudioPsramQueueLength = 120; // 2.4s jitter buffer in PSRAM
    static constexpr size_t kYoutubeVideoQueueLength = 6;       // 3 frames queue in PSRAM
    static constexpr size_t kVideoSlotCount = 8;                // 4 preallocated slots
    static constexpr uint32_t kYoutubeStreamIdleTimeoutMs = 30000;
    QueueHandle_t youtube_audio_queue_ = nullptr;
    bool youtube_audio_queue_uses_caps_ = false;
    QueueHandle_t youtube_video_queue_ = nullptr;
    QueueHandle_t youtube_video_free_queue_ = nullptr;
    YouTubeVideoFrame* video_slots_[kVideoSlotCount] = {nullptr};
    YouTubeTelemetry telemetry_;
    TaskHandle_t youtube_audio_task_handle_ = nullptr;
    TaskHandle_t youtube_video_task_handle_ = nullptr;
    SemaphoreHandle_t youtube_display_mutex_ = nullptr;
    std::atomic<bool> youtube_stream_active_{false};
    std::atomic<bool> youtube_paused_{false};
    std::atomic<bool> youtube_stop_music_{false};
    std::atomic<int> youtube_stream_socket_{-1};
    std::atomic<int> youtube_video_socket_{-1};
    uint8_t* youtube_video_ws_buffer_ = nullptr;
    size_t youtube_video_ws_buffer_capacity_ = 0;
    std::atomic<uint32_t> youtube_last_rx_ms_{0};
    std::atomic<uint32_t> youtube_stream_generation_{0};
    std::atomic<uint32_t> audio_master_pts_ms_{0};
    std::atomic<bool> audio_clock_valid_{false};
    std::atomic<bool> audio_starved_{false};
    uint8_t* youtube_ws_buffer_ = nullptr;
    size_t youtube_ws_buffer_capacity_ = 0;
    int ws_client_fds_[4] = {-1, -1, -1, -1};
};
