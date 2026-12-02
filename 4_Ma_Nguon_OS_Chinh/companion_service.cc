#include "companion_service.h"
#include "ble_companion_service.h"
#include "resource_manager.h"
#include "audio_diagnostic.h"
#include "application.h"
#include "assets/lang_config.h"
#include "audio_codec.h"
#include "board.h"
#include "config.h"
#include "gif_manager.h"
#include "music_player.h"
#include "sesame_face_display.h"
#include "settings.h"
#include "smart_os_manager.h"
#include "wallpaper_manager.h"
#include <esp_lvgl_port.h>


#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_sleep.h>
#include <esp_vfs_fat.h>
#include <esp_wifi.h>
#include <freertos/idf_additions.h>
#include <dirent.h>
#include <sdmmc_cmd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wifi_manager.h>


#include <cJSON.h>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <sys/time.h>
#include <cstring>
#include <new>
#include <sstream>
#include <vector>


#define TAG "CompanionService"

struct YouTubeSessionContext {
    CompanionService* service;
    int socket_fd;
    bool stopped = false;
};

static std::string GetActiveBoardIp() {
    std::string ip = WifiManager::GetInstance().GetIpAddress();
    if (!ip.empty() && ip != "0.0.0.0") {
        return ip;
    }
    for (esp_netif_t* netif = esp_netif_next_unsafe(NULL); netif != NULL;
         netif = esp_netif_next_unsafe(netif)) {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
            char buf[32];
            esp_ip4addr_ntoa(&ip_info.ip, buf, sizeof(buf));
            if (strcmp(buf, "0.0.0.0") != 0 && strcmp(buf, "127.0.0.1") != 0) {
                return std::string(buf);
            }
        }
    }
    return "";
}

#include "smart_os_manager.h"
#include "web_index_gz.h"

static std::string UrlDecode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%') {
            if (i + 2 < in.size()) {
                char hex[3] = {in[i + 1], in[i + 2], '\0'};
                char* end = nullptr;
                long val = strtol(hex, &end, 16);
                if (end == hex + 2) {
                    out += static_cast<char>(val);
                    i += 2;
                } else {
                    out += '%';
                }
            } else {
                out += '%';
            }
        } else if (in[i] == '+') {
            out += ' ';
        } else {
            out += in[i];
        }
    }
    return out;
}

CompanionService::CompanionService() = default;
CompanionService::~CompanionService() { Stop(); }

CompanionService& CompanionService::GetInstance() {
    static CompanionService instance;
    return instance;
}

void CompanionService::Start(SesameFaceDisplay* display) {
    if (running_)
        return;
    display_ = display;
    running_ = true;

    // Keep the long-lived service stack in PSRAM so audio and network tasks retain internal RAM.
    service_task_uses_caps_ =
        xTaskCreatePinnedToCoreWithCaps(&CompanionService::ServiceTask, "companion_task", 6144,
                                        this, 3, &service_task_handle_, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    if (!service_task_uses_caps_) {
        service_task_handle_ = nullptr;
        ESP_LOGW(TAG, "Unable to allocate companion task in PSRAM; trying internal RAM");
        xTaskCreatePinnedToCore(&CompanionService::ServiceTask, "companion_task", 6144, this, 3,
                                &service_task_handle_, 0);
    }
    if (service_task_handle_ == nullptr) {
        running_ = false;
        ESP_LOGE(TAG, "Unable to create companion service task");
        return;
    }
    // Không bật HTTP server ngay tại boot để tránh assert lwIP chưa khởi tạo
    ESP_LOGI(TAG, "CompanionService task spawned");
}

void CompanionService::Stop() {
    if (!running_) {
        StopYouTubeStream(-1);
        return;
    }
    running_ = false;

    StopHttpServer();
    StopYouTubeStream(-1);

    if (service_task_handle_ != nullptr) {
        if (service_task_uses_caps_) {
            vTaskDeleteWithCaps(service_task_handle_);
            service_task_uses_caps_ = false;
        } else {
            vTaskDelete(service_task_handle_);
        }
        service_task_handle_ = nullptr;
    }
}

void CompanionService::NotifyFromPhone(const std::string& app, const std::string& message) {
    if (display_ != nullptr) {
        display_->SetNotification(app, message);
    }
}

void CompanionService::StartHttpServer() {
    if (server_ != nullptr)
        return;

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.max_uri_handlers = 96;
    config.stack_size = 8192;
    config.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    config.lru_purge_enable = true;
    config.max_open_sockets = 7;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;

    esp_err_t err = httpd_start(&server_, &config);
    if (err != ESP_OK) {
        config.stack_size = 6144;
        config.task_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        err = httpd_start(&server_, &config);
    }

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Companion Web Server started successfully on port 80");
        const httpd_uri_t all_uris[] = {
            {"/",                         HTTP_GET,    IndexHandler,               this},
            {"/notify",                   HTTP_GET,    NotifyGetHandler,           this},
            {"/api/notify",               HTTP_POST,   NotifyPostHandler,          this},
            {"/api/emotion",              HTTP_GET,    EmotionHandler,             this},
            {"/api/autocycle",            HTTP_GET,    AutoCycleHandler,           this},
            {"/api/combo",                HTTP_GET,    ComboHandler,               this},
            {"/api/lock",                 HTTP_GET,    LockHandler,                this},
            {"/api/volume",               HTTP_GET,    VolumeHandler,              this},
            {"/api/sound",                HTTP_GET,    SoundHandler,               this},
            {"/api/music/list",           HTTP_GET,    MusicListHandler,           this},
            {"/api/music/play",           HTTP_GET,    MusicPlayHandler,           this},
            {"/api/music/stop",           HTTP_GET,    MusicStopHandler,           this},
            {"/api/music/delete",         HTTP_GET,    MusicDeleteHandler,         this},
            {"/api/music/upload",         HTTP_POST,   MusicUploadHandler,         this},
            {"/api/music/set_genre",      HTTP_GET,    MusicSetGenreHandler,       this},
            {"/api/music/rescan",         HTTP_GET,    MusicRescanHandler,         this},
            {"/api/music/next",           HTTP_GET,    MusicNextHandler,           this},
            {"/api/music/prev",           HTTP_GET,    MusicPrevHandler,           this},
            {"/api/music/repeat",         HTTP_GET,    MusicRepeatHandler,         this},
            {"/api/music/combo",          HTTP_POST,   MusicComboHandler,          this},
            {"/api/ai_voice",             HTTP_GET,    AiVoiceHandler,             this},
            {"/api/rgb_mode",             HTTP_GET,    RgbModeHandler,             this},
            {"/api/rgb/config",           HTTP_GET,    RgbConfigHandler,           this},
            {"/api/rgb/config",           HTTP_POST,   RgbConfigHandler,           this},
            {"/api/rgb/favorite/save",    HTTP_POST,   RgbFavSaveHandler,          this},
            {"/api/rgb/favorite/delete",  HTTP_POST,   RgbFavDeleteHandler,        this},
            {"/api/rgb/favorite/delete",  HTTP_GET,    RgbFavDeleteHandler,        this},
            {"/api/rgb/favorite/apply",   HTTP_POST,   RgbFavApplyHandler,         this},
            {"/api/rgb/favorite/apply",   HTTP_GET,    RgbFavApplyHandler,         this},
            {"/api/status",               HTTP_GET,    StatusHandler,              this},
            {"/api/youtube",              HTTP_GET,    YouTubeHandler,             this},
            {"/api/sd/format",            HTTP_GET,    SdFormatHandler,            this},
            {"/api/sd/rescan",            HTTP_GET,    SdRescanHandler,            this},
            {"/api/audio/diag/selftest",  HTTP_GET,    AudioDiagSelfTestHandler,   this},
            {"/api/audio/diag/selftest",  HTTP_POST,   AudioDiagSelfTestHandler,   this},
            {"/api/audio/diag/status",    HTTP_GET,    AudioDiagStatusHandler,     this},
            {"/api/audio/diag/monitor",   HTTP_GET,    AudioDiagMonitorHandler,    this},
            {"/api/audio/diag/reset",     HTTP_GET,    AudioDiagResetHandler,      this},
            {"/api/audio/diag/reset",     HTTP_POST,   AudioDiagResetHandler,      this},
            {"/api/system/resources",     HTTP_GET,    SystemResourcesHandler,     this},
            {"/api/system/resource_mode", HTTP_POST,   SystemResourceModeHandler,  this},
            {"/api/screensaver/status",   HTTP_GET,    ScreenSaverStatusHandler,   this},
            {"/api/screensaver/control",  HTTP_GET,    ScreenSaverControlHandler,  this},
            {"/api/screensaver/control",  HTTP_POST,   ScreenSaverControlHandler,  this},
            {"/api/screensaver/upload",   HTTP_POST,   ScreenSaverUploadHandler,   this},
            {"/api/screensaver/delete",   HTTP_GET,    ScreenSaverDeleteHandler,   this},
            {"/api/screensaver/delete",   HTTP_POST,   ScreenSaverDeleteHandler,   this},
            {"/api/screenshot",           HTTP_GET,    ScreenshotHandler,          this},
            {"/api/display/status",       HTTP_GET,    DisplayStatusHandler,       this},
            {"/api/music/status",         HTTP_GET,    MusicStatusHandler,         this},
            {"/api/music/play",           HTTP_POST,   MusicPlayHandler,           this},
            {"/api/music/stop",           HTTP_POST,   MusicStopHandler,           this},
            {"/api/music/next",           HTTP_POST,   MusicNextHandler,           this},
            {"/api/music/prev",           HTTP_POST,   MusicPrevHandler,           this},
            {"/api/music/pause",          HTTP_GET,    MusicPauseHandler,          this},
            {"/api/music/pause",          HTTP_POST,   MusicPauseHandler,          this},
            {"/api/music/resume",         HTTP_GET,    MusicPauseHandler,          this},
            {"/api/music/resume",         HTTP_POST,   MusicPauseHandler,          this},
            {"/api/wallpaper/list",       HTTP_GET,    WallpaperListHandler,       this},
            {"/api/wallpaper/current",    HTTP_GET,    WallpaperListHandler,       this},
            {"/api/wallpaper/set",        HTTP_GET,    WallpaperSetHandler,        this},
            {"/api/wallpaper/set",        HTTP_POST,   WallpaperSetHandler,        this},
            {"/api/wallpaper/apply",      HTTP_GET,    WallpaperSetHandler,        this},
            {"/api/wallpaper/apply",      HTTP_POST,   WallpaperSetHandler,        this},
            {"/api/wallpaper/upload",     HTTP_POST,   WallpaperUploadHandler,     this},
            {"/api/wallpaper/delete",     HTTP_GET,    WallpaperDeleteHandler,     this},
            {"/api/wallpaper/delete",     HTTP_POST,   WallpaperDeleteHandler,     this},
            {"/api/wallpaper/delete",     HTTP_DELETE, WallpaperDeleteHandler,     this},
            {"/api/storage/info",         HTTP_GET,    StorageInfoHandler,         this},
            {"/api/os/control",           HTTP_GET,    OsControlHandler,           this},
            {"/api/os/control",           HTTP_POST,   OsControlHandler,           this},
            {"/api/youtube",              HTTP_POST,   YouTubeHandler,             this},
            {"/api/navigation",           HTTP_GET,    NavigationHandler,          this},
            {"/api/navigation",           HTTP_POST,   NavigationHandler,          this},
            {"/api/navigation/map_frame", HTTP_POST,   NavigationMapFrameHandler,  this},
            {"/api/auth/login",           HTTP_POST,   AuthHandler,                this},
            {"/api/auth/pin",             HTTP_POST,   AuthHandler,                this},
            {"/api/fs/list",              HTTP_GET,    FsListHandler,              this},
            {"/api/fs/download",          HTTP_GET,    FsDownloadHandler,          this},
            {"/api/fs/upload",            HTTP_POST,   FsUploadHandler,            this},
            {"/api/fs/delete",            HTTP_GET,    FsDeleteHandler,            this},
            {"/api/fs/delete",            HTTP_POST,   FsDeleteHandler,            this},
        };
        for (const auto& u : all_uris) {
            httpd_register_uri_handler(server_, &u);
        }

        httpd_uri_t youtube_stream_uri = {
            .uri = "/api/youtube/stream",
            .method = HTTP_GET,
            .handler = YouTubeStreamHandler,
            .user_ctx = this,
            .is_websocket = true,
            .handle_ws_control_frames = false,
        };
        httpd_register_uri_handler(server_, &youtube_stream_uri);

        httpd_uri_t ws_ctrl_uri = {
            .uri = "/api/ws",
            .method = HTTP_GET,
            .handler = WsControlHandler,
            .user_ctx = this,
            .is_websocket = true,
            .handle_ws_control_frames = false,
        };
        httpd_register_uri_handler(server_, &ws_ctrl_uri);

        ESP_LOGI(TAG, "Companion Web Server started on port 80");

    } else {
        ESP_LOGE(TAG, "Failed to start Companion Web Server: %d (%s)", err, esp_err_to_name(err));
    }
}

void CompanionService::StopHttpServer() {
    if (server_ != nullptr) {
        httpd_stop(server_);
        server_ = nullptr;
    }
}

esp_err_t CompanionService::IndexHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");

    // Allow optional SD-card Web Manager override (/sdcard/config/web/index.html)
    FILE* sd_html = fopen("/sdcard/config/web/index.html", "rb");
    if (sd_html != nullptr) {
        char* buf = static_cast<char*>(
            heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf != nullptr) {
            size_t n = 0;
            while ((n = fread(buf, 1, 4096, sd_html)) > 0) {
                esp_err_t err = httpd_resp_send_chunk(req, buf, n);
                if (err != ESP_OK) {
                    heap_caps_free(buf);
                    fclose(sd_html);
                    return err;
                }
            }
            heap_caps_free(buf);
            fclose(sd_html);
            return httpd_resp_send_chunk(req, nullptr, 0);
        }
        fclose(sd_html);
    }

    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    const char* p = reinterpret_cast<const char*>(kHtmlIndexGz);
    size_t remaining = kHtmlIndexGzSize;
    const size_t chunk_size = 4096;
    while (remaining > 0) {
        size_t to_send = (remaining > chunk_size) ? chunk_size : remaining;
        esp_err_t err = httpd_resp_send_chunk(req, p, to_send);
        if (err != ESP_OK) {
            return err;
        }
        p += to_send;
        remaining -= to_send;
    }
    return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t CompanionService::NotifyGetHandler(httpd_req_t* req) {
    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char app_buf[64] = {0};
        char msg_buf[192] = {0};

        httpd_query_key_value(query, "app", app_buf, sizeof(app_buf));
        httpd_query_key_value(query, "msg", msg_buf, sizeof(msg_buf));

        std::string app = UrlDecode(app_buf[0] ? app_buf : "Thông báo");
        std::string msg = UrlDecode(msg_buf[0] ? msg_buf : "");

        auto* service = static_cast<CompanionService*>(req->user_ctx);
        if (service) {
            service->NotifyFromPhone(app, msg);
        }
    }

    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::NotifyPostHandler(httpd_req_t* req) {
    char content[512] = {0};
    int total_len = req->content_len;
    int cur_len = 0;
    if (total_len >= sizeof(content)) {
        total_len = sizeof(content) - 1;
    }

    while (cur_len < total_len) {
        int received = httpd_req_recv(req, content + cur_len, total_len - cur_len);
        if (received <= 0)
            break;
        cur_len += received;
    }
    content[cur_len] = '\0';

    std::string app = "Thông báo";
    std::string msg = "";

    cJSON* root = cJSON_Parse(content);
    if (root) {
        cJSON* app_json = cJSON_GetObjectItem(root, "app");
        cJSON* msg_json = cJSON_GetObjectItem(root, "message");
        if (!msg_json)
            msg_json = cJSON_GetObjectItem(root, "msg");

        if (app_json && app_json->valuestring)
            app = app_json->valuestring;
        if (msg_json && msg_json->valuestring)
            msg = msg_json->valuestring;
        cJSON_Delete(root);
    }

    auto* service = static_cast<CompanionService*>(req->user_ctx);
    if (service && !msg.empty()) {
        service->NotifyFromPhone(app, msg);
    }

    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static cJSON* BuildCommonStatusJson(SesameFaceDisplay* disp, bool yt_active) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddStringToObject(root, "type", "status");
    std::string ip_str = GetActiveBoardIp();
    cJSON_AddStringToObject(root, "ip", ip_str.c_str());
    auto* codec = Board::GetInstance().GetAudioCodec();
    int vol = codec ? codec->output_volume() : 80;
    cJSON_AddNumberToObject(root, "vol", vol);
    cJSON_AddNumberToObject(root, "volume", vol);
    int batt = 100;
    bool chg = false, dchg = false;
    Board::GetInstance().GetBatteryLevel(batt, chg, dchg);
    cJSON_AddNumberToObject(root, "batt", batt);
    if (disp) {
        cJSON_AddBoolToObject(root, "autocycle", disp->GetAutoCycle());
        cJSON_AddBoolToObject(root, "locked", disp->IsLockedSingleEmotion());
        cJSON_AddNumberToObject(root, "rgb_mode", (int)disp->GetRgbMode());
        cJSON_AddStringToObject(root, "rgb_hex", disp->GetRgbHexColor().c_str());
        cJSON_AddNumberToObject(root, "rgb_bri", disp->GetRgbBrightness());
        cJSON_AddNumberToObject(root, "rgb_spd", disp->GetRgbSpeed());
    }
    auto& mp = MusicPlayer::GetInstance();
    cJSON_AddBoolToObject(root, "music_playing", mp.IsPlaying());
    cJSON_AddBoolToObject(root, "music_paused", mp.IsPaused());
    cJSON_AddNumberToObject(root, "music_permille", mp.GetProgressPermille());
    cJSON_AddNumberToObject(root, "elapsed_sec", mp.GetElapsedSec());
    cJSON_AddNumberToObject(root, "duration_sec", mp.GetTotalDurationSec());
    cJSON_AddStringToObject(root, "repeat_mode", mp.GetRepeatModeString());
    cJSON_AddStringToObject(root, "song", MusicPlayer::SanitizeUtf8(mp.GetCurrentSong()).c_str());
    cJSON_AddStringToObject(root, "artist", MusicPlayer::SanitizeUtf8(mp.GetCurrentArtist()).c_str());
    cJSON_AddStringToObject(root, "last_error", MusicPlayer::SanitizeUtf8(mp.GetLastError()).c_str());

    auto& os = SmartOsManager::GetInstance();
    auto& gm = GifManager::GetInstance();
    cJSON_AddStringToObject(root, "os_state", os.GetCurrentStateName());
    cJSON_AddStringToObject(root, "os_app", os.GetCurrentStateName());
    cJSON_AddBoolToObject(root, "dark_mode", os.IsDarkMode());
    cJSON_AddNumberToObject(root, "brightness", os.GetBrightness());
    cJSON_AddNumberToObject(root, "rssi", os.GetWifiRssi());
    cJSON_AddBoolToObject(root, "sd_mounted", os.IsSdMounted());
    uint64_t sd_tot = 0, sd_free = 0;
    os.GetSdStorageBytes(&sd_tot, &sd_free);
    cJSON_AddNumberToObject(root, "sd_total_mb", (double)(sd_tot / (1024ULL * 1024ULL)));
    cJSON_AddNumberToObject(root, "sd_free_mb", (double)(sd_free / (1024ULL * 1024ULL)));
    cJSON_AddStringToObject(root, "wallpaper", WallpaperManager::GetInstance().GetActiveWallpaper().c_str());
    cJSON_AddStringToObject(root, "ss_state", gm.GetStateString());
    cJSON_AddStringToObject(root, "saver_state", gm.GetStateString());
    cJSON_AddStringToObject(root, "ss_gif", gm.GetCurrentGif().c_str());
    cJSON_AddStringToObject(root, "saver_gif", gm.GetCurrentGif().c_str());
    cJSON_AddStringToObject(root, "ss_mode",
                            gm.GetPlayMode() == GifPlayMode::SINGLE_GIF ? "single" : "rotate");
    cJSON_AddNumberToObject(root, "ss_timeout", os.GetScreenSaverTimeoutSec());

    cJSON_AddBoolToObject(root, "nav_active", false);
    cJSON_AddNumberToObject(root, "phone_req_seq", os.GetPhoneRequestSeq());
    cJSON_AddStringToObject(root, "phone_yt_req", os.GetLastPhoneYtRequest().c_str());

    size_t free_sram_b = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    size_t free_psram_b = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    cJSON_AddNumberToObject(root, "sram_free_kb", (int)(free_sram_b / 1024));
    cJSON_AddNumberToObject(root, "psram_free_kb", (int)(free_psram_b / 1024));
    cJSON_AddNumberToObject(root, "free_sram", (double)free_sram_b);
    cJSON_AddNumberToObject(root, "free_psram", (double)free_psram_b);
    cJSON_AddNumberToObject(root, "largest_free_block", (double)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddBoolToObject(root, "ble_connected", BleCompanionService::GetInstance().IsConnected());
    cJSON_AddBoolToObject(root, "yt_streaming", yt_active);
    cJSON_AddBoolToObject(root, "yt_paused", CompanionService::GetInstance().IsYouTubePaused());
    return root;
}

esp_err_t CompanionService::StatusHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    cJSON* root = BuildCommonStatusJson(self ? self->display_ : nullptr,
                                        self ? self->IsYouTubeStreamActive() : false);
    char* rendered = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered) free(rendered);
    cJSON_Delete(root);
    return res;
}

esp_err_t CompanionService::YouTubeHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    if (req->method == HTTP_POST && req->content_len > 0 && req->content_len < 8192) {
        // ?thumb=N with a raw 60x44 RGB565-LE body: thumbnail pushed by the PC gateway.
        int thumb_idx = -1;
        char tq[24] = {0};
        if (httpd_req_get_url_query_str(req, tq, sizeof(tq)) == ESP_OK) {
            char n[4] = {0};
            if (httpd_query_key_value(tq, "thumb", n, sizeof(n)) == ESP_OK) thumb_idx = atoi(n);
        }
        char* body = static_cast<char*>(heap_caps_malloc(req->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (body != nullptr) {
            int got = 0;
            while (got < static_cast<int>(req->content_len)) {
                int r = httpd_req_recv(req, body + got, req->content_len - got);
                if (r <= 0) break;
                got += r;
            }
            body[got] = '\0';
            if (thumb_idx >= 0) {
                if (got == 60 * 44 * 2) {
                    SmartOsManager::GetInstance().SetYoutubeThumb(thumb_idx, reinterpret_cast<const uint16_t*>(body));
                }
            } else if (cJSON* root = cJSON_Parse(body)) {
                cJSON* jq = cJSON_GetObjectItem(root, "query");
                cJSON* jgw = cJSON_GetObjectItem(root, "gateway");
                if (jgw && cJSON_IsString(jgw) && jgw->valuestring[0]) {
                    SmartOsManager::GetInstance().SetGatewayHost(jgw->valuestring);
                }
                cJSON* arr = cJSON_GetObjectItem(root, "results");
                if (cJSON_IsArray(arr)) {
                    std::vector<OsYoutubeItem> items;
                    int n = std::min(cJSON_GetArraySize(arr), 8);
                    for (int i = 0; i < n; ++i) {
                        cJSON* it = cJSON_GetArrayItem(arr, i);
                        cJSON* jid = cJSON_GetObjectItem(it, "id");
                        cJSON* jti = cJSON_GetObjectItem(it, "title");
                        cJSON* jch = cJSON_GetObjectItem(it, "channel");
                        cJSON* jdu = cJSON_GetObjectItem(it, "duration");
                        if (jid && cJSON_IsString(jid) && jti && cJSON_IsString(jti)) {
                            OsYoutubeItem v;
                            v.id = jid->valuestring;
                            v.title = SesameFaceDisplay::SanitizeText(jti->valuestring);
                            v.channel = (jch && cJSON_IsString(jch))
                                            ? SesameFaceDisplay::SanitizeText(jch->valuestring)
                                            : "YouTube";
                            v.duration = (jdu && cJSON_IsString(jdu)) ? jdu->valuestring : "YouTube";
                            items.push_back(std::move(v));
                        }
                    }
                    SmartOsManager::GetInstance().SetYoutubeSearchResults(
                        items, (jq && cJSON_IsString(jq)) ? jq->valuestring : "");
                } else if (jq && cJSON_IsString(jq) && jq->valuestring[0]) {
                    SmartOsManager::GetInstance().TriggerYoutubeSearch(jq->valuestring);
                }
                cJSON_Delete(root);
            }
            heap_caps_free(body);
        }
        return httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    }

    char query[512] = {0};
    std::string url_str;
    std::string title_str;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char q_buf[192] = {0};
        char sel_buf[16] = {0};
        char list_buf[8] = {0};
        char act_buf[16] = {0};
        if (httpd_query_key_value(query, "action", act_buf, sizeof(act_buf)) == ESP_OK && act_buf[0]) {
            auto* svc = static_cast<CompanionService*>(req->user_ctx);
            if (svc) {
                if (strcmp(act_buf, "pause") == 0) svc->SetYouTubePaused(true);
                else if (strcmp(act_buf, "resume") == 0) svc->SetYouTubePaused(false);
                else if (strcmp(act_buf, "toggle") == 0) svc->ToggleYouTubePaused();
                else if (strcmp(act_buf, "stop") == 0) svc->StopYouTubePlayback();
            }
            SmartOsManager::GetInstance().NotifyStageUpdated();
            return httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
        }
        if (httpd_query_key_value(query, "q", q_buf, sizeof(q_buf)) == ESP_OK && q_buf[0]) {
            SmartOsManager::GetInstance().TriggerYoutubeSearch(UrlDecode(q_buf));
            return httpd_resp_sendstr(req, "{\"status\":\"ok\",\"searching\":true}");
        }
        if (httpd_query_key_value(query, "select", sel_buf, sizeof(sel_buf)) == ESP_OK && sel_buf[0]) {
            SmartOsManager::GetInstance().SelectYoutubeVideo(static_cast<size_t>(atoi(sel_buf)));
            return httpd_resp_sendstr(req, "{\"status\":\"ok\",\"selected\":true}");
        }
        if (httpd_query_key_value(query, "list", list_buf, sizeof(list_buf)) == ESP_OK && list_buf[0] == '1') {
            auto items = SmartOsManager::GetInstance().GetYoutubeSearchResults();
            cJSON* root = cJSON_CreateObject();
            cJSON* arr = cJSON_CreateArray();
            for (const auto& v : items) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", v.id.c_str());
                cJSON_AddStringToObject(o, "title", v.title.c_str());
                cJSON_AddStringToObject(o, "channel", v.channel.c_str());
                cJSON_AddStringToObject(o, "duration", v.duration.c_str());
                cJSON_AddItemToArray(arr, o);
            }
            cJSON_AddItemToObject(root, "results", arr);
            char* s = cJSON_PrintUnformatted(root);
            esp_err_t res = httpd_resp_sendstr(req, s ? s : "{}");
            if (s) cJSON_free(s);
            cJSON_Delete(root);
            return res;
        }

        char url_buf[256] = {0};
        char title_buf[128] = {0};
        httpd_query_key_value(query, "url", url_buf, sizeof(url_buf));
        httpd_query_key_value(query, "title", title_buf, sizeof(title_buf));
        url_str = UrlDecode(url_buf);
        title_str = UrlDecode(title_buf[0] ? title_buf : "Video YouTube");
    }

    auto* service = static_cast<CompanionService*>(req->user_ctx);
    if (service && service->display_ && !url_str.empty()) {
        if (MusicPlayer::GetInstance().IsPlaying()) {
            MusicPlayer::GetInstance().Stop();
        }
        service->display_->ShowNotification("\xF0\x9F\x93\xBA YouTube\n" + title_str, 5000);
        ESP_LOGI(TAG, "YouTube HTTP: url=%s title=%s", url_str.c_str(), title_str.c_str());
    }

    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::YouTubeStreamHandler(httpd_req_t* req) {
    auto* service = static_cast<CompanionService*>(req->user_ctx);
    if (service == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    if (req->method == HTTP_GET) {
        ESP_LOGI(TAG, "YouTube WebSocket handshake completed (fd=%d)", httpd_req_to_sockfd(req));
        return ESP_OK;
    }

    httpd_ws_frame_t frame = {};
    esp_err_t err = httpd_ws_recv_frame(req, &frame, 0);
    if (err != ESP_OK) {
        return err;
    }

    if (frame.len > kMaxYoutubeWsFrameBytes) {
        ESP_LOGW(TAG, "Dropping oversized YouTube stream frame: %u bytes",
                 static_cast<unsigned>(frame.len));
        // The HTTP server has consumed only the frame header. Returning an error closes this
        // session, avoiding an unbounded allocation or a desynchronized next-frame read.
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t required_capacity = frame.len + 1;
    if (required_capacity > service->youtube_ws_buffer_capacity_) {
        size_t new_capacity = std::max<size_t>(1024, service->youtube_ws_buffer_capacity_);
        const size_t max_capacity = kMaxYoutubeWsFrameBytes + 1;
        while (new_capacity < required_capacity) {
            new_capacity = std::min(new_capacity * 2, max_capacity);
        }

        auto* new_buffer = static_cast<uint8_t*>(
            heap_caps_malloc(new_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (new_buffer == nullptr) {
            new_buffer = static_cast<uint8_t*>(heap_caps_malloc(new_capacity, MALLOC_CAP_8BIT));
        }
        if (new_buffer == nullptr) {
            ESP_LOGW(TAG, "Unable to allocate bounded YouTube receive buffer (%u bytes)",
                     static_cast<unsigned>(new_capacity));
            return ESP_ERR_NO_MEM;
        }

        if (service->youtube_ws_buffer_ != nullptr) {
            heap_caps_free(service->youtube_ws_buffer_);
        }
        service->youtube_ws_buffer_ = new_buffer;
        service->youtube_ws_buffer_capacity_ = new_capacity;
    }

    if (frame.len > 0) {
        frame.payload = service->youtube_ws_buffer_;
        err = httpd_ws_recv_frame(req, &frame, service->youtube_ws_buffer_capacity_);
        if (err != ESP_OK) {
            return err;
        }
        service->youtube_ws_buffer_[frame.len] = '\0';
    } else if (service->youtube_ws_buffer_ != nullptr) {
        service->youtube_ws_buffer_[0] = '\0';
    }

    const int socket_fd = httpd_req_to_sockfd(req);
    auto* session = static_cast<YouTubeSessionContext*>(req->sess_ctx);
    if (session == nullptr) {
        int nodelay_val = 1;
        setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay_val, sizeof(nodelay_val));
        struct timeval tv = {};
        tv.tv_sec = 60;
        tv.tv_usec = 0;
        setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        session = new (std::nothrow) YouTubeSessionContext{service, socket_fd};
        if (session == nullptr) {
            return ESP_ERR_NO_MEM;
        }
        req->sess_ctx = session;
        req->free_ctx = YouTubeSessionFree;
    }

    if (session->stopped) {
        if (frame.type == HTTPD_WS_TYPE_BINARY) {
            session->stopped = false;
        } else {
            return ESP_OK;
        }
    }

    if (frame.type == HTTPD_WS_TYPE_PING) {
        const uint32_t current_tick_ms =
            static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
        service->youtube_last_rx_ms_.store(current_tick_ms, std::memory_order_release);
        httpd_ws_frame_t pong = {};
        pong.type = HTTPD_WS_TYPE_PONG;
        pong.payload = frame.payload;
        pong.len = frame.len;
        httpd_ws_send_frame(req, &pong);
        return ESP_OK;
    }

    if (frame.type == HTTPD_WS_TYPE_PONG) {
        const uint32_t current_tick_ms =
            static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
        service->youtube_last_rx_ms_.store(current_tick_ms, std::memory_order_release);
        return ESP_OK;
    }

    if (frame.type == HTTPD_WS_TYPE_TEXT) {
        if (frame.len <= 128) {
            cJSON* command = cJSON_Parse(reinterpret_cast<const char*>(service->youtube_ws_buffer_));
            const cJSON* type = command != nullptr
                                    ? cJSON_GetObjectItemCaseSensitive(command, "type")
                                    : nullptr;
            if (cJSON_IsString(type) && type->valuestring != nullptr) {
                if (strcmp(type->valuestring, "stop") == 0) {
                    session->stopped = true;
                    service->StopYouTubeStream(socket_fd);
                } else if (strcmp(type->valuestring, "pause") == 0) {
                    service->youtube_paused_.store(true, std::memory_order_release);
                } else if (strcmp(type->valuestring, "resume") == 0) {
                    service->youtube_paused_.store(false, std::memory_order_release);
                }
            }
            cJSON_Delete(command);
        }
        return ESP_OK;
    }

    if (frame.type != HTTPD_WS_TYPE_BINARY || frame.len == 0) {
        return ESP_OK;
    }

    const uint32_t current_tick_ms =
        static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
    service->youtube_last_rx_ms_.store(current_tick_ms, std::memory_order_release);

    const uint8_t tag = service->youtube_ws_buffer_[0];
    if (tag == 0x56) {
        const bool has_pts = (frame.len > 6 && service->youtube_ws_buffer_[5] == 0xFF && service->youtube_ws_buffer_[6] == 0xD8);
        const size_t header_len = has_pts ? 5 : 1;
        const size_t jpeg_len = frame.len > header_len ? frame.len - header_len : 0;
        if (jpeg_len == 0 || jpeg_len > kMaxYoutubeJpegBytes) {
            return ESP_OK;
        }
        const esp_err_t start_err = service->StartYouTubeStream(socket_fd);
        if (start_err != ESP_OK) {
            return start_err;
        }

        uint32_t pts_ms = 0;
        if (has_pts) {
            pts_ms = (static_cast<uint32_t>(service->youtube_ws_buffer_[1]) << 24) |
                     (static_cast<uint32_t>(service->youtube_ws_buffer_[2]) << 16) |
                     (static_cast<uint32_t>(service->youtube_ws_buffer_[3]) << 8) |
                     static_cast<uint32_t>(service->youtube_ws_buffer_[4]);
        }

        service->telemetry_.bytes_received += frame.len;

        YouTubeVideoFrame* slot = nullptr;
        if (service->youtube_video_free_queue_ != nullptr) {
            if (xQueueReceive(service->youtube_video_free_queue_, &slot, 0) != pdTRUE || slot == nullptr) {
                YouTubeVideoFrame* oldest = nullptr;
                if (service->youtube_video_queue_ != nullptr &&
                    xQueueReceive(service->youtube_video_queue_, &oldest, 0) == pdTRUE && oldest != nullptr) {
                    service->telemetry_.frames_dropped++;
                    service->telemetry_.total_frames_dropped++;
                    slot = oldest;
                }
            }
        }

        if (slot != nullptr) {
            slot->generation = service->youtube_stream_generation_.load(std::memory_order_acquire);
            slot->pts_ms = pts_ms;
            slot->jpeg_len = jpeg_len;
            memcpy(slot->jpeg_data, service->youtube_ws_buffer_ + header_len, jpeg_len);
            if (service->youtube_video_queue_ == nullptr ||
                xQueueSend(service->youtube_video_queue_, &slot, 0) != pdTRUE) {
                service->ReleaseVideoFrameSlot(slot);
            }
        } else {
            service->telemetry_.frames_dropped++;
            service->telemetry_.total_frames_dropped++;
        }
        return ESP_OK;
    }

    if (tag == 0x41) {
        constexpr size_t kChunkBytes = 480 * sizeof(int16_t);
        const bool has_pts = (frame.len > 5 && (frame.len - 5) % kChunkBytes == 0);
        const size_t header_len = has_pts ? 5 : 1;
        const size_t pcm_bytes = frame.len > header_len ? frame.len - header_len : 0;
        if (pcm_bytes < kChunkBytes) {
            return ESP_OK;
        }
        const esp_err_t start_err = service->StartYouTubeStream(socket_fd);
        if (start_err != ESP_OK) {
            return start_err;
        }

        uint32_t pts_ms = 0;
        if (has_pts) {
            pts_ms = (static_cast<uint32_t>(service->youtube_ws_buffer_[1]) << 24) |
                     (static_cast<uint32_t>(service->youtube_ws_buffer_[2]) << 16) |
                     (static_cast<uint32_t>(service->youtube_ws_buffer_[3]) << 8) |
                     static_cast<uint32_t>(service->youtube_ws_buffer_[4]);
        }

        service->telemetry_.bytes_received += frame.len;

        const uint8_t* pcm_ptr = service->youtube_ws_buffer_ + header_len;
        size_t remaining = pcm_bytes;
        uint32_t chunk_idx = 0;
        while (remaining >= kChunkBytes) {
            YouTubeAudioPacket packet = {};
            packet.pts_ms = pts_ms + (chunk_idx * 20);
            memcpy(packet.samples, pcm_ptr, kChunkBytes);
            if (xQueueSend(service->youtube_audio_queue_, &packet, 0) != pdTRUE) {
                YouTubeAudioPacket discarded = {};
                xQueueReceive(service->youtube_audio_queue_, &discarded, 0);
                xQueueSend(service->youtube_audio_queue_, &packet, 0);
            }
            pcm_ptr += kChunkBytes;
            remaining -= kChunkBytes;
            chunk_idx++;
        }
    }

    return ESP_OK;
}

void CompanionService::YouTubeSessionFree(void* ctx) {
    auto* session = static_cast<YouTubeSessionContext*>(ctx);
    if (session != nullptr) {
        if (session->service != nullptr) {
            session->service->StopYouTubeStream(session->socket_fd);
        }
        delete session;
    }
}

bool CompanionService::InitializeYouTubeWorkers() {
    if (youtube_audio_queue_ != nullptr && youtube_video_queue_ != nullptr &&
        youtube_video_free_queue_ != nullptr &&
        youtube_audio_task_handle_ != nullptr && youtube_video_task_handle_ != nullptr &&
        youtube_display_mutex_ != nullptr) {
        return true;
    }

    auto cleanup_partial = [this]() {
        if (youtube_video_task_handle_ != nullptr) {
            vTaskDelete(youtube_video_task_handle_);
            youtube_video_task_handle_ = nullptr;
        }
        if (youtube_video_queue_ != nullptr) {
            vQueueDelete(youtube_video_queue_);
            youtube_video_queue_ = nullptr;
        }
        if (youtube_video_free_queue_ != nullptr) {
            vQueueDelete(youtube_video_free_queue_);
            youtube_video_free_queue_ = nullptr;
        }
        for (size_t i = 0; i < kVideoSlotCount; ++i) {
            if (video_slots_[i] != nullptr) {
                heap_caps_free(video_slots_[i]);
                video_slots_[i] = nullptr;
            }
        }
        if (youtube_audio_queue_ != nullptr) {
            if (youtube_audio_queue_uses_caps_) {
                vQueueDeleteWithCaps(youtube_audio_queue_);
            } else {
                vQueueDelete(youtube_audio_queue_);
            }
            youtube_audio_queue_ = nullptr;
            youtube_audio_queue_uses_caps_ = false;
        }
        if (youtube_display_mutex_ != nullptr) {
            vSemaphoreDelete(youtube_display_mutex_);
            youtube_display_mutex_ = nullptr;
        }
        if (youtube_ws_buffer_ != nullptr) {
            heap_caps_free(youtube_ws_buffer_);
            youtube_ws_buffer_ = nullptr;
            youtube_ws_buffer_capacity_ = 0;
        }
    };

    youtube_audio_queue_ = xQueueCreateWithCaps(
        kYoutubeAudioPsramQueueLength, sizeof(YouTubeAudioPacket),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (youtube_audio_queue_ != nullptr) {
        youtube_audio_queue_uses_caps_ = true;
        ESP_LOGI(TAG, "YouTube audio jitter buffer: %u packets in PSRAM (%u ms, %u bytes)",
                 static_cast<unsigned>(kYoutubeAudioPsramQueueLength),
                 static_cast<unsigned>(kYoutubeAudioPsramQueueLength * 20),
                 static_cast<unsigned>(kYoutubeAudioPsramQueueLength *
                                       sizeof(YouTubeAudioPacket)));
    } else {
        youtube_audio_queue_ = xQueueCreate(kYoutubeAudioQueueLength, sizeof(YouTubeAudioPacket));
        if (youtube_audio_queue_ != nullptr) {
            ESP_LOGW(TAG, "PSRAM audio queue unavailable; using %u-packet internal fallback",
                     static_cast<unsigned>(kYoutubeAudioQueueLength));
        }
    }
    if (youtube_audio_queue_ == nullptr) {
        ESP_LOGW(TAG, "Unable to create YouTube audio queue");
        cleanup_partial();
        return false;
    }

    youtube_video_queue_ = xQueueCreate(kYoutubeVideoQueueLength, sizeof(YouTubeVideoFrame*));
    if (youtube_video_queue_ == nullptr) {
        ESP_LOGW(TAG, "Unable to create YouTube video queue");
        cleanup_partial();
        return false;
    }

    // Preallocate video frame pool in PSRAM (zero runtime malloc)
    youtube_video_free_queue_ = xQueueCreate(kVideoSlotCount, sizeof(YouTubeVideoFrame*));
    if (youtube_video_free_queue_ == nullptr) {
        ESP_LOGW(TAG, "Unable to create YouTube video free queue");
        cleanup_partial();
        return false;
    }
    for (size_t i = 0; i < kVideoSlotCount; ++i) {
        if (video_slots_[i] == nullptr) {
            const size_t alloc_sz = sizeof(YouTubeVideoFrame) + kMaxYoutubeJpegBytes;
            video_slots_[i] = static_cast<YouTubeVideoFrame*>(
                heap_caps_malloc(alloc_sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (video_slots_[i] == nullptr) {
                video_slots_[i] = static_cast<YouTubeVideoFrame*>(
                    heap_caps_malloc(alloc_sz, MALLOC_CAP_8BIT));
            }
        }
        if (video_slots_[i] != nullptr) {
            YouTubeVideoFrame* slot = video_slots_[i];
            xQueueSend(youtube_video_free_queue_, &slot, 0);
        }
    }

    youtube_display_mutex_ = xSemaphoreCreateMutex();
    if (youtube_display_mutex_ == nullptr) {
        ESP_LOGW(TAG, "Unable to create YouTube display mutex");
        cleanup_partial();
        return false;
    }

    // Video Task: Pin to Core 1, priority 4 (prefer PSRAM stack to save ~8KB critical internal SRAM)
    if (xTaskCreatePinnedToCoreWithCaps(YouTubeVideoTask, "youtube_video", 8192, this, 4,
                                        &youtube_video_task_handle_, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCore(YouTubeVideoTask, "youtube_video", 8192, this, 4,
                                    &youtube_video_task_handle_, 1) != pdPASS) {
            youtube_video_task_handle_ = nullptr;
            ESP_LOGW(TAG, "Unable to create YouTube video task");
            cleanup_partial();
            return false;
        }
    }

    // Audio Task: Pin to Core 0, priority 5 (prefer PSRAM stack to save ~4KB critical internal SRAM)
    if (xTaskCreatePinnedToCoreWithCaps(YouTubeAudioTask, "youtube_audio", 4096, this, 5,
                                        &youtube_audio_task_handle_, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreatePinnedToCore(YouTubeAudioTask, "youtube_audio", 4096, this, 5,
                                    &youtube_audio_task_handle_, 0) != pdPASS) {
            youtube_audio_task_handle_ = nullptr;
            ESP_LOGW(TAG, "Unable to create YouTube audio task");
            cleanup_partial();
            return false;
        }
    }

    return true;
}

esp_err_t CompanionService::StartYouTubeStream(int socket_fd) {
    if (!InitializeYouTubeWorkers()) {
        return ESP_ERR_NO_MEM;
    }

    const int active_socket = youtube_stream_socket_.load(std::memory_order_acquire);
    if (active_socket != socket_fd) {
        if (active_socket >= 0) {
            ESP_LOGW(TAG, "[PLAYBACK] New YouTube socket %d switching from old socket %d", socket_fd, active_socket);
            if (server_ != nullptr) {
                httpd_sess_trigger_close(server_, active_socket);
            }
        }
        youtube_stream_socket_.store(socket_fd, std::memory_order_release);
        // Seamlessly switch streams: invalidate previous generation and flush queues
        youtube_stream_generation_.fetch_add(1, std::memory_order_acq_rel);
        audio_master_pts_ms_.store(0, std::memory_order_release);
        audio_clock_valid_.store(false, std::memory_order_release);
        if (youtube_audio_queue_ != nullptr) {
            xQueueReset(youtube_audio_queue_);
        }
        if (youtube_video_queue_ != nullptr) {
            YouTubeVideoFrame* queued_frame = nullptr;
            while (xQueueReceive(youtube_video_queue_, &queued_frame, 0) == pdTRUE) {
                ReleaseVideoFrameSlot(queued_frame);
            }
        }
    }

    youtube_last_rx_ms_.store(
        static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS), std::memory_order_release);
    const bool stream_started = !youtube_stream_active_.exchange(true, std::memory_order_acq_rel);
    if (stream_started) {
        youtube_paused_.store(false, std::memory_order_release);
        youtube_stream_generation_.fetch_add(1, std::memory_order_acq_rel);
        youtube_stop_music_.store(true, std::memory_order_release);
        Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
        esp_wifi_set_ps(WIFI_PS_NONE);
        ESP_LOGI(TAG, "YouTube video stream started on LCD (WiFi PS NONE)");
        Application::GetInstance().Schedule([this]() {
            if (display_ != nullptr) {
                display_->ShowYoutubeWaiting();
            }
            ResourceManager::GetInstance().SwitchToMode(AppResourceMode::YOUTUBE_PLAYBACK);
            Application::GetInstance().EnterMediaPlayback();
        });
    }
    return ESP_OK;
}

bool CompanionService::StopYouTubeStreamLocked(int socket_fd) {
    const int active_socket = youtube_stream_socket_.load(std::memory_order_acquire);
    if (socket_fd >= 0 && active_socket != socket_fd) {
        return false;
    }

    const bool stream_was_active =
        youtube_stream_active_.exchange(false, std::memory_order_acq_rel);
    youtube_paused_.store(false, std::memory_order_release);
    youtube_stop_music_.store(false, std::memory_order_release);
    youtube_stream_socket_.store(-1, std::memory_order_release);
    youtube_last_rx_ms_.store(0, std::memory_order_release);
    youtube_stream_generation_.fetch_add(1, std::memory_order_acq_rel);
    audio_master_pts_ms_.store(0, std::memory_order_release);
    audio_clock_valid_.store(false, std::memory_order_release);
    audio_starved_.store(false, std::memory_order_release);
    AudioDiagnostic::GetInstance().StopLiveMonitoring();
    if (youtube_audio_queue_ != nullptr) {
        xQueueReset(youtube_audio_queue_);
    }
    if (youtube_video_queue_ != nullptr) {
        YouTubeVideoFrame* queued_frame = nullptr;
        while (xQueueReceive(youtube_video_queue_, &queued_frame, 0) == pdTRUE) {
            ReleaseVideoFrameSlot(queued_frame);
        }
    }
    telemetry_.Reset();
    // Keep Wi-Fi responsive for Web Companion and Gateway requests
    esp_wifi_set_ps(WIFI_PS_NONE);
    ReleaseYouTubeResources();
    if (display_ != nullptr) {
        display_->HideYoutubeOverlay();
    }
    ResourceManager::GetInstance().SwitchToMode(AppResourceMode::HOME_IDLE);
    return stream_was_active;
}

void CompanionService::StopYouTubeStream(int socket_fd) {
    const bool stream_was_active = StopYouTubeStreamLocked(socket_fd);
    if (stream_was_active) {
        Application::GetInstance().ExitMediaPlayback();
    }
}

bool CompanionService::StopYouTubeStreamIfIdle(int socket_fd) {
    const int active_socket = youtube_stream_socket_.load(std::memory_order_acquire);
    const bool stream_active = youtube_stream_active_.load(std::memory_order_acquire);
    const uint32_t last_rx_ms = youtube_last_rx_ms_.load(std::memory_order_acquire);
    const uint32_t now_ms =
        static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
    const uint32_t idle_ms = static_cast<uint32_t>(now_ms - last_rx_ms);
    if (socket_fd < 0 || active_socket != socket_fd || !stream_active || last_rx_ms == 0 ||
        idle_ms <= kYoutubeStreamIdleTimeoutMs) {
        return false;
    }

    ESP_LOGW(TAG, "YouTube stream idle for %u ms; restoring home screen",
             static_cast<unsigned>(idle_ms));
    const bool stream_was_active = StopYouTubeStreamLocked(socket_fd);
    if (stream_was_active && server_ != nullptr) {
        httpd_sess_trigger_close(server_, socket_fd);
    }

    if (stream_was_active) {
        Application::GetInstance().ExitMediaPlayback();
    }
    return stream_was_active;
}

void CompanionService::StopYouTubePlayback() {
    const int socket_fd = youtube_stream_socket_.load(std::memory_order_acquire);
    const bool stream_was_active = youtube_stream_active_.load(std::memory_order_acquire);
    StopYouTubeStream(socket_fd);

    if (server_ != nullptr && socket_fd >= 0) {
        httpd_sess_trigger_close(server_, socket_fd);
    }
    if (!stream_was_active) {
        if (display_ != nullptr) {
            display_->HideYoutubeOverlay();
        }
        Application::GetInstance().ExitMediaPlayback();
    }
}

void CompanionService::ReleaseVideoFrameSlot(YouTubeVideoFrame* frame) {
    if (frame != nullptr && youtube_video_free_queue_ != nullptr) {
        xQueueSend(youtube_video_free_queue_, &frame, 0);
    }
}

void CompanionService::ReleaseYouTubeResources() {
    if (youtube_display_mutex_ != nullptr) {
        xSemaphoreTake(youtube_display_mutex_, portMAX_DELAY);
    }
    // Retain youtube_ws_buffer_ in PSRAM across streams to eliminate
    // heap fragmentation and race conditions during active streaming.
    if (youtube_video_queue_ != nullptr) {
        YouTubeVideoFrame* queued_frame = nullptr;
        while (xQueueReceive(youtube_video_queue_, &queued_frame, 0) == pdTRUE) {
            ReleaseVideoFrameSlot(queued_frame);
        }
    }
    if (youtube_audio_queue_ != nullptr) {
        xQueueReset(youtube_audio_queue_);
    }
    if (youtube_display_mutex_ != nullptr) {
        xSemaphoreGive(youtube_display_mutex_);
    }
}

void CompanionService::RecordVideoTelemetry(int64_t decode_us, int64_t disp_us) {
    telemetry_.frames_rendered++;
    telemetry_.total_frames_rendered++;
    telemetry_.decode_time_us_total += (uint32_t)decode_us;
    telemetry_.display_time_us_total += (uint32_t)disp_us;

    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (telemetry_.session_start_ms == 0) {
        telemetry_.session_start_ms = now_ms;
        telemetry_.window_start_ms = now_ms;
    }

    if (now_ms - telemetry_.window_start_ms >= 2000) {
        uint32_t elapsed_ms = now_ms - telemetry_.window_start_ms;
        float current_fps = (telemetry_.frames_rendered * 1000.0f) / elapsed_ms;
        ESP_LOGI("YT_PERF", "FPS: %.1f | Rendered: %lu | Drop: %lu | AV-Sync: %ldms",
                 current_fps, (unsigned long)telemetry_.total_frames_rendered,
                 (unsigned long)telemetry_.total_frames_dropped,
                 (long)telemetry_.latest_av_sync_offset);

        telemetry_.window_start_ms = now_ms;
        telemetry_.frames_rendered = 0;
        telemetry_.frames_dropped = 0;
        telemetry_.bytes_received = 0;
        telemetry_.decode_time_us_total = 0;
        telemetry_.display_time_us_total = 0;
    }
}

void CompanionService::YouTubeAudioTask(void* arg) {
    auto* service = static_cast<CompanionService*>(arg);
    std::vector<int16_t> pcm(480);
    bool prebuffered = false;
    uint32_t last_gen = 0;

    while (true) {
        if (!service->youtube_stream_active_.load(std::memory_order_acquire)) {
            prebuffered = false;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        if (service->youtube_paused_.load(std::memory_order_acquire)) {
            service->youtube_last_rx_ms_.store(
                static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS),
                std::memory_order_release);
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }

        const uint32_t cur_gen = service->youtube_stream_generation_.load(std::memory_order_acquire);
        if (cur_gen != last_gen) {
            last_gen = cur_gen;
            prebuffered = false;
        }

        if (!prebuffered && service->youtube_audio_queue_ != nullptr) {
            UBaseType_t queued = uxQueueMessagesWaiting(service->youtube_audio_queue_);
            const size_t min_prebuf = service->youtube_audio_queue_uses_caps_ ? 6 : 2;
            if (queued < min_prebuf) {
                vTaskDelay(pdMS_TO_TICKS(15));
                const uint32_t now_ms =
                    static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
                const uint32_t last_rx_ms = service->youtube_last_rx_ms_.load(std::memory_order_acquire);
                if (last_rx_ms != 0 && static_cast<uint32_t>(now_ms - last_rx_ms) > kYoutubeStreamIdleTimeoutMs) {
                    const int socket_fd = service->youtube_stream_socket_.load(std::memory_order_acquire);
                    service->StopYouTubeStreamIfIdle(socket_fd);
                }
                continue;
            }
            prebuffered = true;
        }

        YouTubeAudioPacket packet = {};
        BaseType_t received = pdFALSE;
        if (service->youtube_audio_queue_ != nullptr) {
            received = xQueueReceive(service->youtube_audio_queue_, &packet, pdMS_TO_TICKS(60));
        } else {
            vTaskDelay(pdMS_TO_TICKS(60));
        }

        if (service->youtube_stop_music_.exchange(false, std::memory_order_acq_rel) &&
            service->youtube_stream_active_.load(std::memory_order_acquire)) {
            MusicPlayer::GetInstance().Stop();
        }

        const uint32_t now_ms =
            static_cast<uint32_t>(xTaskGetTickCount() * portTICK_PERIOD_MS);
        const uint32_t last_rx_ms = service->youtube_last_rx_ms_.load(std::memory_order_acquire);
        if (service->youtube_stream_active_.load(std::memory_order_acquire) && last_rx_ms != 0 &&
            static_cast<uint32_t>(now_ms - last_rx_ms) >
                kYoutubeStreamIdleTimeoutMs) {
            const int socket_fd = service->youtube_stream_socket_.load(std::memory_order_acquire);
            if (service->StopYouTubeStreamIfIdle(socket_fd)) {
                prebuffered = false;
                continue;
            }
        }

        if (service->youtube_stream_active_.load(std::memory_order_acquire)) {
            if (received != pdTRUE) {
                prebuffered = false;
                service->telemetry_.audio_underruns++;
                service->telemetry_.total_audio_underruns++;
                service->audio_clock_valid_.store(false, std::memory_order_release);
                service->audio_starved_.store(true, std::memory_order_release);
                continue;
            }
        } else {
            prebuffered = false;
            continue;
        }

        auto* codec = Board::GetInstance().GetAudioCodec();
        if (codec == nullptr) {
            continue;
        }
        if (!codec->output_enabled()) {
            codec->EnableOutput(true);
        }

        service->audio_starved_.store(false, std::memory_order_release);
        service->audio_master_pts_ms_.store(packet.pts_ms, std::memory_order_release);
        service->audio_clock_valid_.store(true, std::memory_order_release);

        std::copy(packet.samples, packet.samples + 480, pcm.begin());
        codec->OutputData(pcm);
        AudioDiagnostic::GetInstance().NotifyPlaybackChunk(pcm.data(), pcm.size());
        service->telemetry_.audio_packets_played++;
        service->telemetry_.total_audio_packets++;
    }
}

void CompanionService::YouTubeVideoTask(void* arg) {
    auto* service = static_cast<CompanionService*>(arg);
    size_t display_buf_idx = 0;

    while (true) {
        YouTubeVideoFrame* frame = nullptr;
        if (service->youtube_video_queue_ == nullptr ||
            xQueueReceive(service->youtube_video_queue_, &frame, portMAX_DELAY) != pdTRUE ||
            frame == nullptr) {
            continue;
        }

        const uint32_t frame_generation = frame->generation;
        const bool current_stream =
            service->youtube_stream_active_.load(std::memory_order_acquire) &&
            frame_generation ==
                service->youtube_stream_generation_.load(std::memory_order_acquire);

        if (!current_stream || service->display_ == nullptr) {
            service->ReleaseVideoFrameSlot(frame);
            continue;
        }

        // === REAL-TIME AUDIO MASTER CLOCK SYNCHRONIZATION ===
        const bool clock_valid = service->audio_clock_valid_.load(std::memory_order_acquire);
        if (clock_valid && frame->pts_ms > 0) {
            const uint32_t audio_pts = service->audio_master_pts_ms_.load(std::memory_order_acquire);
            // I2S DMA FIFO is 1440 samples (60 ms). Samples written to codec now play from speaker 60 ms later.
            const int32_t speaker_pts = (audio_pts >= 60) ? static_cast<int32_t>(audio_pts - 60) : 0;
            const int32_t delta_ms = static_cast<int32_t>(frame->pts_ms) - speaker_pts;

            service->telemetry_.latest_video_pts = frame->pts_ms;
            service->telemetry_.latest_audio_pts = speaker_pts;
            service->telemetry_.latest_av_sync_offset = delta_ms;
            service->telemetry_.av_sync_offset_sum += delta_ms;
            service->telemetry_.av_sync_samples++;
            if (delta_ms < service->telemetry_.av_sync_offset_min) {
                service->telemetry_.av_sync_offset_min = delta_ms;
            }
            if (delta_ms > service->telemetry_.av_sync_offset_max) {
                service->telemetry_.av_sync_offset_max = delta_ms;
            }

            // Case 1: Video is significantly LATE (delta_ms < -60 ms)
            // Drop frame immediately without decoding to catch up with audio!
            if (delta_ms < -220) {
                service->telemetry_.frames_dropped++;
                service->telemetry_.total_frames_dropped++;
                service->ReleaseVideoFrameSlot(frame);
                continue;
            }

            // Case 2: Video is EARLY (delta_ms > 25 ms)
            // Delay rendering so frame appears exactly when speaker emits the corresponding audio.
            // Decode and DMA transfer take ~15 ms combined, so target leading by ~15 ms.
            if (delta_ms > 20) {
                int32_t wait_ms = delta_ms - 15;
                if (wait_ms > 80) {
                    wait_ms = 80;
                }
                vTaskDelay(pdMS_TO_TICKS(wait_ms));
            }
        }

        int64_t t0 = esp_timer_get_time();
        bool ok = service->display_->DecodeYoutubeFrameDirect(frame->jpeg_data, frame->jpeg_len, display_buf_idx);
        int64_t t_decode = esp_timer_get_time() - t0;
        service->ReleaseVideoFrameSlot(frame);

        if (!ok) {
            service->telemetry_.frames_dropped++;
            service->telemetry_.total_frames_dropped++;
            continue;
        }

        int64_t t1 = esp_timer_get_time();
        xSemaphoreTake(service->youtube_display_mutex_, portMAX_DELAY);
        const bool still_current =
            service->youtube_stream_active_.load(std::memory_order_acquire) &&
            frame_generation ==
                service->youtube_stream_generation_.load(std::memory_order_acquire);
        if (still_current) {
            service->display_->ShowYoutubeFrameDirect(display_buf_idx);
        }
        xSemaphoreGive(service->youtube_display_mutex_);
        int64_t t_disp = esp_timer_get_time() - t1;

        service->RecordVideoTelemetry(t_decode, t_disp);
        display_buf_idx = 1 - display_buf_idx;
    }
}

static void CleanDirectory(const char* path) {
    DIR* dir = opendir(path);
    if (!dir)
        return;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;
        char sub[320];
        snprintf(sub, sizeof(sub), "%s/%s", path, entry->d_name);
        struct stat st;
        if (stat(sub, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                CleanDirectory(sub);
                rmdir(sub);
            } else {
                unlink(sub);
            }
        }
    }
    closedir(dir);
}

esp_err_t CompanionService::SdRescanHandler(httpd_req_t* req) {
    auto& mp = MusicPlayer::GetInstance();
    mp.InvalidateCache();
    auto songs = mp.GetSongList();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    cJSON_AddNumberToObject(root, "count", (int)songs.size());

    char* rendered = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered)
        free(rendered);
    cJSON_Delete(root);
    return res;
}

esp_err_t CompanionService::SdFormatHandler(httpd_req_t* req) {
    auto* service = static_cast<CompanionService*>(req->user_ctx);
    if (MusicPlayer::GetInstance().IsPlaying()) {
        MusicPlayer::GetInstance().Stop();
    }

    // Làm sạch thư mục /sdcard/music và xóa các file thư viện cache
    CleanDirectory("/sdcard/music");
    unlink("/sdcard/music/library.json");
    unlink("/sdcard/library.json");

    // Đảm bảo các thư mục cần thiết được tạo lại
    mkdir("/sdcard/music", 0775);
    mkdir("/sdcard/ai_offline", 0775);
    mkdir("/sdcard/ai_offline/voices", 0775);

    
    if (service && service->display_) {
        service->display_->ShowNotification("\xF0\x9F\x94\x84 Da lam moi the nho", 4000);
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "success", true);
    cJSON_AddStringToObject(root, "message", "Đã dọn dẹp và làm mới kho nhạc thẻ nhớ");

    char* rendered = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered)
        free(rendered);
    cJSON_Delete(root);
    return res;
}


esp_err_t CompanionService::AudioDiagSelfTestHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    AudioSelfTestResult res = AudioDiagnostic::GetInstance().RunSelfTest();
    char resp[512];
    snprintf(resp, sizeof(resp),
        "{\"status\":\"%s\",\"passed\":%s,\"noise_floor_rms\":%.1f,"
        "\"snr_low_db\":%.1f,\"snr_mid_db\":%.1f,\"snr_high_db\":%.1f,"
        "\"pulse_accuracy_pct\":%.1f,\"details\":\"%s\"}",
        res.passed ? "ok" : "failed",
        res.passed ? "true" : "false",
        res.ambient_noise_rms,
        res.tone_low_snr, res.tone_mid_snr, res.tone_high_snr,
        res.pulse_accuracy_pct, res.details
    );
    httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

esp_err_t CompanionService::AudioDiagStatusHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    std::string report = AudioDiagnostic::GetInstance().GenerateJsonReport();
    httpd_resp_send(req, report.c_str(), report.length());
    return ESP_OK;
}

esp_err_t CompanionService::AudioDiagMonitorHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    char query[32] = {};
    bool enable = true;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val[16] = {};
        if (httpd_query_key_value(query, "enable", val, sizeof(val)) == ESP_OK) {
            enable = (strcmp(val, "1") == 0 || strcmp(val, "true") == 0);
        }
    }
    if (enable) {
        AudioDiagnostic::GetInstance().StartLiveMonitoring();
    } else {
        AudioDiagnostic::GetInstance().StopLiveMonitoring();
    }
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

esp_err_t CompanionService::AudioDiagResetHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    AudioDiagnostic::GetInstance().ResetMetrics();
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
    return ESP_OK;
}

esp_err_t CompanionService::SystemResourcesHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    std::string report = ResourceManager::GetInstance().GenerateJsonReport();
    httpd_resp_send(req, report.c_str(), report.length());
    return ESP_OK;
}

esp_err_t CompanionService::SystemResourceModeHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    char content[128] = {0};
    int ret = httpd_req_recv(req, content, std::min<size_t>(req->content_len, sizeof(content) - 1));
    if (ret <= 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    cJSON* root = cJSON_Parse(content);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }
    cJSON* mode_item = cJSON_GetObjectItem(root, "mode");
    if (cJSON_IsString(mode_item) && mode_item->valuestring) {
        std::string mode_str = mode_item->valuestring;
        AppResourceMode target = AppResourceMode::HOME_IDLE;
        if (mode_str == "YOUTUBE_PLAYBACK") target = AppResourceMode::YOUTUBE_PLAYBACK;
        else if (mode_str == "MUSIC_PLAYBACK") target = AppResourceMode::MUSIC_PLAYBACK;
        else if (mode_str == "AUDIO_DIAGNOSTIC") target = AppResourceMode::AUDIO_DIAGNOSTIC;
        else if (mode_str == "CAMERA") target = AppResourceMode::CAMERA;
        else if (mode_str == "SETTINGS") target = AppResourceMode::SETTINGS;
        else target = AppResourceMode::HOME_IDLE;

        ResourceManager::GetInstance().SwitchToMode(target);
    }
    cJSON_Delete(root);

    std::string report = ResourceManager::GetInstance().GenerateJsonReport();
    httpd_resp_send(req, report.c_str(), report.length());
    return ESP_OK;
}

esp_err_t CompanionService::EmotionHandler(httpd_req_t* req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char emo_buf[32] = {0};
        char lock_buf[8] = {0};
        httpd_query_key_value(query, "name", emo_buf, sizeof(emo_buf));
        httpd_query_key_value(query, "lock", lock_buf, sizeof(lock_buf));
        auto* service = static_cast<CompanionService*>(req->user_ctx);
        if (service && service->display_ && emo_buf[0]) {
            if (lock_buf[0] == '0' || lock_buf[0] == 'f') {
                service->display_->SetLockSingleEmotion(false);
                service->display_->SetEmotion(emo_buf);
            } else {
                service->display_->SetLockSingleEmotion(true, emo_buf);
            }
        }
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::AutoCycleHandler(httpd_req_t* req) {
    char query[32] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val_buf[16] = {0};
        httpd_query_key_value(query, "enable", val_buf, sizeof(val_buf));
        auto* service = static_cast<CompanionService*>(req->user_ctx);
        if (service && service->display_) {
            if (strcmp(val_buf, "toggle") == 0) {
                bool cur = service->display_->GetAutoCycle();
                service->display_->SetAutoCycle(!cur);
                if (!cur)
                    service->display_->SetLockSingleEmotion(false);
            } else {
                bool en = (val_buf[0] == '1' || val_buf[0] == 't');
                service->display_->SetAutoCycle(en);
                if (en)
                    service->display_->SetLockSingleEmotion(false);
            }
        }
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::ComboHandler(httpd_req_t* req) {
    char query[1024] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char list_buf[960] = {0};
        httpd_query_key_value(query, "list", list_buf, sizeof(list_buf));
        auto* service = static_cast<CompanionService*>(req->user_ctx);
        if (service && service->display_) {
            std::vector<std::string> combo;
            char* token = strtok(list_buf, ",");
            while (token != nullptr) {
                if (strlen(token) > 0) {
                    combo.push_back(token);
                }
                token = strtok(nullptr, ",");
            }
            service->display_->SetComboPlaylist(combo);
        }
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::LockHandler(httpd_req_t* req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char lock_buf[16] = {0};
        char name_buf[32] = {0};
        httpd_query_key_value(query, "lock", lock_buf, sizeof(lock_buf));
        httpd_query_key_value(query, "name", name_buf, sizeof(name_buf));
        auto* service = static_cast<CompanionService*>(req->user_ctx);
        if (service && service->display_) {
            if (strcmp(lock_buf, "toggle") == 0) {
                bool cur = service->display_->IsLockedSingleEmotion();
                service->display_->SetLockSingleEmotion(!cur, name_buf[0] ? name_buf : "");
            } else {
                bool lock = (lock_buf[0] == '1' || lock_buf[0] == 't');
                service->display_->SetLockSingleEmotion(lock, name_buf[0] ? name_buf : "");
            }
        }
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::VolumeHandler(httpd_req_t* req) {
    char query[64] = {0};
    int vol = 70;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char val_buf[16] = {0};
        if (httpd_query_key_value(query, "val", val_buf, sizeof(val_buf)) != ESP_OK ||
            !val_buf[0]) {
            httpd_query_key_value(query, "level", val_buf, sizeof(val_buf));
        }
        if (val_buf[0]) {
            vol = atoi(val_buf);
            if (vol < 0)
                vol = 0;
            if (vol > 100)
                vol = 100;
            auto* codec = Board::GetInstance().GetAudioCodec();
            if (codec) {
                codec->SetOutputVolume(vol);
            }
        }
    }
    httpd_resp_set_type(req, "application/json");
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"volume\":%d}", vol);
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::SoundHandler(httpd_req_t* req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char name_buf[32] = {0};
        httpd_query_key_value(query, "name", name_buf, sizeof(name_buf));
        auto& app = Application::GetInstance();
        if (strcmp(name_buf, "success") == 0) {
            app.PlaySound(Lang::Sounds::OGG_SUCCESS);
        } else if (strcmp(name_buf, "popup") == 0) {
            app.PlaySound(Lang::Sounds::OGG_POPUP);
        } else if (strcmp(name_buf, "exclamation") == 0) {
            app.PlaySound(Lang::Sounds::OGG_EXCLAMATION);
        } else if (strcmp(name_buf, "battery") == 0) {
            app.PlaySound(Lang::Sounds::OGG_LOW_BATTERY);
        } else if (strcmp(name_buf, "tone") == 0) {
            app.PlaySound(Lang::Sounds::OGG_POPUP);
        }
    }
    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static std::string SanitizeUtf8(const std::string& input) {
    return MusicPlayer::SanitizeUtf8(input);
}

esp_err_t CompanionService::MusicListHandler(httpd_req_t* req) {
    char query[256] = {0};
    char path_raw[192] = {0};
    char rescan_raw[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        if (httpd_query_key_value(query, "path", path_raw, sizeof(path_raw)) != ESP_OK) {
            httpd_query_key_value(query, "dir", path_raw, sizeof(path_raw));
        }
        httpd_query_key_value(query, "rescan", rescan_raw, sizeof(rescan_raw));
    }
    std::string req_dir = UrlDecode(path_raw);
    if (rescan_raw[0] == '1' || rescan_raw[0] == 't') {
        MusicPlayer::GetInstance().InvalidateCache();
    }

    auto& mp = MusicPlayer::GetInstance();
    auto songs = mp.GetSongList();
    bool sd_mounted = SmartOsManager::GetInstance().IsSdMounted();
    bool playing = mp.IsPlaying();
    std::string current = SanitizeUtf8(mp.GetCurrentSong());
    std::string current_artist = SanitizeUtf8(mp.GetCurrentArtist());
    std::string current_genre = SanitizeUtf8(mp.GetCurrentGenre());

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "sd_mounted", sd_mounted);
    cJSON_AddBoolToObject(root, "playing", playing);
    cJSON_AddBoolToObject(root, "paused", mp.IsPaused());
    cJSON_AddNumberToObject(root, "progress_permille", mp.GetProgressPermille());
    cJSON_AddNumberToObject(root, "elapsed_sec", mp.GetElapsedSec());
    cJSON_AddNumberToObject(root, "duration_sec", mp.GetTotalDurationSec());
    cJSON_AddStringToObject(root, "current", current.c_str());
    cJSON_AddStringToObject(root, "artist", current_artist.c_str());
    cJSON_AddStringToObject(root, "current_genre", current_genre.c_str());
    cJSON_AddStringToObject(root, "repeat_mode", mp.GetRepeatModeString());
    cJSON_AddNumberToObject(root, "current_index", mp.GetCurrentIndex());
    cJSON_AddNumberToObject(root, "playlist_size", mp.GetPlaylistSize());
    cJSON_AddStringToObject(root, "last_error", SanitizeUtf8(mp.GetLastError()).c_str());

    // Directory browsing support (?path=/sdcard/music or subfolder)
    std::string browse_dir = req_dir.empty() ? "/sdcard/music" : req_dir;
    if (browse_dir.find("..") != std::string::npos || browse_dir.rfind("/sdcard", 0) != 0) {
        browse_dir = "/sdcard/music";
    }
    while (browse_dir.size() > 7 && browse_dir.back() == '/') browse_dir.pop_back();
    cJSON_AddStringToObject(root, "path", browse_dir.c_str());

    cJSON* folders_arr = cJSON_CreateArray();
    cJSON* directories_arr = cJSON_CreateArray();
    if (DIR* d = opendir(browse_dir.c_str())) {
        struct dirent* e = nullptr;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_name[0] == '.') continue;
            std::string full = browse_dir + "/" + e->d_name;
            struct stat st{};
            if (stat(full.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                std::string safe_fname = SanitizeUtf8(e->d_name);
                std::string safe_fpath = SanitizeUtf8(full);

                cJSON* fitem = cJSON_CreateObject();
                cJSON_AddStringToObject(fitem, "type", "folder");
                cJSON_AddStringToObject(fitem, "name", safe_fname.c_str());
                cJSON_AddStringToObject(fitem, "path", safe_fpath.c_str());
                cJSON_AddItemToArray(folders_arr, fitem);

                cJSON* ditem = cJSON_CreateObject();
                cJSON_AddStringToObject(ditem, "type", "folder");
                cJSON_AddStringToObject(ditem, "name", safe_fname.c_str());
                cJSON_AddStringToObject(ditem, "path", safe_fpath.c_str());
                cJSON_AddItemToArray(directories_arr, ditem);
            }
        }
        closedir(d);
    }
    cJSON_AddItemToObject(root, "folders", folders_arr);
    cJSON_AddItemToObject(root, "directories", directories_arr);

    // Return full library when browsing root (/sdcard or /sdcard/music), or filter by subfolder
    const bool filter_subfolder = !req_dir.empty() &&
                                  strcasecmp(browse_dir.c_str(), "/sdcard") != 0 &&
                                  strcasecmp(browse_dir.c_str(), "/sdcard/music") != 0;

    auto add_song_item = [](cJSON* target_arr, size_t idx, const SongInfo& s) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "index", (double)idx);
        std::string safe_name = SanitizeUtf8(s.name);
        std::string safe_path = SanitizeUtf8(s.path);
        std::string safe_title = SanitizeUtf8(s.title);
        std::string safe_artist = SanitizeUtf8(s.artist.empty() ? "Thẻ nhớ SD" : s.artist);
        std::string safe_album = SanitizeUtf8(s.album.empty() ? "SD Music" : s.album);
        std::string safe_genre = SanitizeUtf8(s.genre);
        cJSON_AddStringToObject(item, "type", "file");
        cJSON_AddStringToObject(item, "name", safe_name.c_str());
        cJSON_AddStringToObject(item, "path", safe_path.c_str());
        cJSON_AddStringToObject(item, "title", safe_title.c_str());
        cJSON_AddStringToObject(item, "artist", safe_artist.c_str());
        cJSON_AddStringToObject(item, "album", safe_album.c_str());
        cJSON_AddStringToObject(item, "genre", safe_genre.c_str());
        cJSON_AddNumberToObject(item, "duration", s.duration_sec);
        cJSON_AddNumberToObject(item, "size", (double)s.size_bytes);
        cJSON_AddNumberToObject(item, "size_kb", s.size_bytes / 1024);
        cJSON_AddItemToArray(target_arr, item);
    };

    cJSON* arr = cJSON_CreateArray();
    for (size_t i = 0; i < songs.size(); ++i) {
        const auto& s = songs[i];
        if (filter_subfolder) {
            size_t sl = s.path.find_last_of('/');
            std::string parent_dir = (sl != std::string::npos) ? s.path.substr(0, sl) : "/sdcard/music";
            if (strcasecmp(parent_dir.c_str(), browse_dir.c_str()) != 0 &&
                s.path.rfind(browse_dir + "/", 0) != 0) {
                continue;
            }
        }
        add_song_item(arr, i, s);
    }
    if (filter_subfolder && cJSON_GetArraySize(arr) == 0 && !songs.empty()) {
        for (size_t i = 0; i < songs.size(); ++i) {
            add_song_item(arr, i, songs[i]);
        }
    }
    cJSON_AddItemToObject(root, "songs", arr);

    char* json_str = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t ret = httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
    free(json_str);
    cJSON_Delete(root);
    return ret;
}

esp_err_t CompanionService::MusicStatusHandler(httpd_req_t* req) {
    auto& mp = MusicPlayer::GetInstance();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "playing", mp.IsPlaying());
    cJSON_AddBoolToObject(root, "paused", mp.IsPaused());
    cJSON_AddStringToObject(root, "current", SanitizeUtf8(mp.GetCurrentSong()).c_str());
    cJSON_AddStringToObject(root, "artist", SanitizeUtf8(mp.GetCurrentArtist()).c_str());
    cJSON_AddStringToObject(root, "genre", SanitizeUtf8(mp.GetCurrentGenre()).c_str());
    cJSON_AddNumberToObject(root, "progress_permille", mp.GetProgressPermille());
    cJSON_AddNumberToObject(root, "elapsed_sec", mp.GetElapsedSec());
    cJSON_AddNumberToObject(root, "duration_sec", mp.GetTotalDurationSec());
    cJSON_AddNumberToObject(root, "offset_bytes", (double)mp.GetFileOffsetBytes());
    cJSON_AddNumberToObject(root, "total_bytes", (double)mp.GetFileTotalBytes());
    cJSON_AddStringToObject(root, "repeat_mode", mp.GetRepeatModeString());
    cJSON_AddNumberToObject(root, "current_index", mp.GetCurrentIndex());
    cJSON_AddNumberToObject(root, "playlist_size", mp.GetPlaylistSize());
    cJSON_AddStringToObject(root, "last_error", SanitizeUtf8(mp.GetLastError()).c_str());
    char* rendered = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_sendstr(req, rendered ? rendered : "{}");
    if (rendered) cJSON_free(rendered);
    return res;
}

esp_err_t CompanionService::MusicPlayHandler(httpd_req_t* req) {
    char query[512] = {0};
    std::string song_name = "";
    std::string genre = "";
    int song_index = -1;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char name_buf[256] = {0};
        char path_buf[256] = {0};
        char genre_buf[64] = {0};
        char index_buf[16] = {0};
        httpd_query_key_value(query, "index", index_buf, sizeof(index_buf));
        httpd_query_key_value(query, "name", name_buf, sizeof(name_buf));
        httpd_query_key_value(query, "path", path_buf, sizeof(path_buf));
        httpd_query_key_value(query, "genre", genre_buf, sizeof(genre_buf));
        if (index_buf[0])
            song_index = atoi(index_buf);
        if (path_buf[0])
            song_name = UrlDecode(path_buf);
        else if (name_buf[0])
            song_name = UrlDecode(name_buf);
        if (genre_buf[0])
            genre = UrlDecode(genre_buf);
    }
    if (req->method == HTTP_POST && req->content_len > 0 && req->content_len < 512) {
        std::string body(req->content_len + 1, '\0');
        int r = httpd_req_recv(req, &body[0], req->content_len);
        if (r > 0) {
            body[r] = '\0';
            if (cJSON* j = cJSON_Parse(body.c_str())) {
                if (cJSON* it = cJSON_GetObjectItem(j, "index")) {
                    if (cJSON_IsNumber(it)) song_index = it->valueint;
                }
                if (cJSON* it = cJSON_GetObjectItem(j, "path")) {
                    if (cJSON_IsString(it) && it->valuestring[0]) song_name = it->valuestring;
                }
                if (song_name.empty()) {
                    if (cJSON* it = cJSON_GetObjectItem(j, "name")) {
                        if (cJSON_IsString(it) && it->valuestring[0]) song_name = it->valuestring;
                    }
                }
                if (cJSON* it = cJSON_GetObjectItem(j, "genre")) {
                    if (cJSON_IsString(it) && it->valuestring[0]) genre = it->valuestring;
                }
                cJSON_Delete(j);
            }
        }
    }
    bool ok = false;
    if (!song_name.empty()) {
        ok = MusicPlayer::GetInstance().Play(song_name, genre);
        if (!ok && song_index >= 0) {
            ok = MusicPlayer::GetInstance().PlayIndex(song_index);
        }
    } else if (song_index >= 0) {
        ok = MusicPlayer::GetInstance().PlayIndex(song_index);
    } else {
        ok = MusicPlayer::GetInstance().Play("", genre);
    }
    SmartOsManager::GetInstance().NotifyStageUpdated();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    std::string cur = SanitizeUtf8(MusicPlayer::GetInstance().GetCurrentSong());
    size_t slash = cur.find_last_of('/');
    if (slash != std::string::npos) cur = cur.substr(slash + 1);
    char resp[320];
    snprintf(resp, sizeof(resp), "{\"status\":\"%s\",\"current\":\"%s\",\"error\":\"%s\"}",
             ok ? "ok" : "fail", cur.c_str(),
             SanitizeUtf8(MusicPlayer::GetInstance().GetLastError()).c_str());
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicStopHandler(httpd_req_t* req) {
    MusicPlayer::GetInstance().Stop();
    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicDeleteHandler(httpd_req_t* req) {
    char query[128] = {0};
    bool ok = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char name_buf[96] = {0};
        httpd_query_key_value(query, "name", name_buf, sizeof(name_buf));
        if (name_buf[0]) {
            std::string song_name = UrlDecode(name_buf);
            ok = MusicPlayer::GetInstance().DeleteSong(song_name);
        }
    }
    httpd_resp_set_type(req, "application/json");
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"%s\"}", ok ? "ok" : "fail");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicSetGenreHandler(httpd_req_t* req) {
    char query[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char name_buf[96] = {0};
        char genre_buf[32] = {0};
        httpd_query_key_value(query, "name", name_buf, sizeof(name_buf));
        httpd_query_key_value(query, "genre", genre_buf, sizeof(genre_buf));
        if (name_buf[0] && genre_buf[0]) {
            std::string name = UrlDecode(name_buf);
            std::string genre = UrlDecode(genre_buf);
            MusicPlayer::GetInstance().SetSongMetadata(name, "", genre);
        }
    }
    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicRescanHandler(httpd_req_t* req) {
    MusicPlayer::GetInstance().ReclassifyAllSongs();
    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicNextHandler(httpd_req_t* req) {
    MusicPlayer::GetInstance().Next();
    SmartOsManager::GetInstance().NotifyStageUpdated();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    std::string cur = SanitizeUtf8(MusicPlayer::GetInstance().GetCurrentSong());
    char resp[192];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"current\":\"%s\",\"repeat_mode\":\"%s\"}",
             cur.c_str(),
             MusicPlayer::GetInstance().GetRepeatModeString());
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicPrevHandler(httpd_req_t* req) {
    MusicPlayer::GetInstance().Previous();
    SmartOsManager::GetInstance().NotifyStageUpdated();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    std::string cur = SanitizeUtf8(MusicPlayer::GetInstance().GetCurrentSong());
    char resp[192];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"current\":\"%s\",\"repeat_mode\":\"%s\"}",
             cur.c_str(),
             MusicPlayer::GetInstance().GetRepeatModeString());
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicRepeatHandler(httpd_req_t* req) {
    char query[64] = {0};
    std::string mode_str = "";
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char buf[32] = {0};
        httpd_query_key_value(query, "mode", buf, sizeof(buf));
        if (buf[0])
            mode_str = buf;
    }
    RepeatMode mode = MusicPlayer::GetInstance().GetRepeatMode();
    if (mode_str == "all")
        mode = RepeatMode::REPEAT_ALL;
    else if (mode_str == "one")
        mode = RepeatMode::REPEAT_ONE;
    else if (mode_str == "shuffle")
        mode = RepeatMode::SHUFFLE;
    else if (mode_str == "none")
        mode = RepeatMode::NO_REPEAT;
    else {
        // Chuyen sang che do ke tiep: all -> one -> shuffle -> none -> all
        int next_m = ((int)mode + 1) % 4;
        mode = (RepeatMode)next_m;
    }
    MusicPlayer::GetInstance().SetRepeatMode(mode);
    httpd_resp_set_type(req, "application/json");
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"repeat_mode\":\"%s\"}",
             MusicPlayer::GetInstance().GetRepeatModeString());
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicComboHandler(httpd_req_t* req) {
    std::vector<std::string> song_list;
    int total_len = req->content_len;
    if (total_len > 0 && total_len < 4096) {
        std::string body(total_len, '\0');
        int cur = 0;
        while (cur < total_len) {
            int ret = httpd_req_recv(req, &body[cur], total_len - cur);
            if (ret <= 0)
                break;
            cur += ret;
        }
        cJSON* root = cJSON_Parse(body.c_str());
        if (root) {
            cJSON* arr = cJSON_GetObjectItem(root, "songs");
            if (arr && cJSON_IsArray(arr)) {
                int sz = cJSON_GetArraySize(arr);
                for (int i = 0; i < sz; ++i) {
                    cJSON* item = cJSON_GetArrayItem(arr, i);
                    if (item && item->valuestring) {
                        song_list.push_back(item->valuestring);
                    }
                }
            }
            cJSON_Delete(root);
        }
    }
    bool ok = false;
    if (!song_list.empty()) {
        ok = MusicPlayer::GetInstance().PlayPlaylist(song_list, 0);
    }
    httpd_resp_set_type(req, "application/json");
    char resp[128];
    snprintf(resp, sizeof(resp), "{\"status\":\"%s\",\"count\":%d,\"current\":\"%s\"}",
             ok ? "ok" : "fail", (int)song_list.size(),
             MusicPlayer::GetInstance().GetCurrentSong().c_str());
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::MusicUploadHandler(httpd_req_t* req) {
    char query[256] = {0};
    char name_buf[96] = "new_song.wav";
    char title_buf[96] = "";
    char genre_buf[32] = "";

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char tmp_buf[96] = {0};
        httpd_query_key_value(query, "name", tmp_buf, sizeof(tmp_buf));
        if (tmp_buf[0]) {
            std::string decoded = UrlDecode(tmp_buf);
            std::string clean = "";
            for (char c : decoded) {
                if (isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-') {
                    clean += c;
                } else {
                    clean += '_';
                }
            }
            if (clean.empty())
                clean = "song.mp3";
            strncpy(name_buf, clean.c_str(), sizeof(name_buf) - 1);
        }

        char t_buf[96] = {0};
        httpd_query_key_value(query, "title", t_buf, sizeof(t_buf));
        if (t_buf[0]) {
            strncpy(title_buf, UrlDecode(t_buf).c_str(), sizeof(title_buf) - 1);
        }

        char g_buf[32] = {0};
        httpd_query_key_value(query, "genre", g_buf, sizeof(g_buf));
        if (g_buf[0]) {
            strncpy(genre_buf, UrlDecode(g_buf).c_str(), sizeof(genre_buf) - 1);
        }
    }

    mkdir("/sdcard/music", 0775);
    char filepath[256];
    snprintf(filepath, sizeof(filepath), "/sdcard/music/%s", name_buf);
    ESP_LOGI(TAG, "Ghi file nhac: %s [Title: %s, Genre: %s, Size: %d]", filepath, title_buf,
             genre_buf, req->content_len);

    FILE* fp = fopen(filepath, "wb");
    if (!fp) {
        ESP_LOGE(TAG, "Khong the tao file: %s", filepath);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    char* buf = static_cast<char*>(heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        fclose(fp);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    int remaining = req->content_len;
    while (remaining > 0) {
        int to_read = (remaining < 4096) ? remaining : 4096;
        int ret = httpd_req_recv(req, buf, to_read);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT) {
                continue;
            }
            heap_caps_free(buf);
            fclose(fp);
            unlink(filepath);
            return ESP_FAIL;
        }
        remaining -= ret;
        fwrite(buf, 1, ret, fp);
    }
    heap_caps_free(buf);
    fclose(fp);

    // Luu metadata the loai va reset cache
    std::string final_genre =
        genre_buf[0] ? genre_buf : MusicPlayer::DetectGenreFromFilename(name_buf);
    std::string final_title = title_buf[0] ? title_buf : name_buf;
    MusicPlayer::GetInstance().SetSongMetadata(name_buf, final_title, final_genre);
    
    ESP_LOGI(TAG, "Luu file va metadata thanh cong: %s (%s)", filepath, final_genre.c_str());
    httpd_resp_set_type(req, "application/json");
    const char* resp = "{\"status\":\"ok\"}";
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::AiVoiceHandler(httpd_req_t* req) {
    char query[64] = {0};
    auto& app = Application::GetInstance();
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char enable_buf[16] = {0};
        if (httpd_query_key_value(query, "enable", enable_buf, sizeof(enable_buf)) == ESP_OK) {
            bool en = (strcmp(enable_buf, "1") == 0 || strcmp(enable_buf, "true") == 0);
            app.SetVoiceAssistantEnabled(en);
        }
    }
    bool current = app.IsVoiceAssistantEnabled();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "enabled", current);
    const char* resp = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t res = httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    cJSON_free((void*)resp);
    cJSON_Delete(root);
    return res;
}

static void ApplyRgbModeString(SesameFaceDisplay* disp, const char* s) {
    if (!disp || !s || !s[0]) return;
    static const struct { const char* name; const char* num; RgbEffectMode mode; } kMap[] = {
        {"breathing", "0", RGB_MODE_BREATHING},
        {"wave",      "1", RGB_MODE_RAINBOW_WAVE},
        {"rainbow",   "1", RGB_MODE_RAINBOW_WAVE},
        {"strobe",    "2", RGB_MODE_STROBE},
        {"cyan",      "3", RGB_MODE_STATIC_CYAN},
        {"purple",    "4", RGB_MODE_STATIC_PURPLE},
        {"orange",    "5", RGB_MODE_STATIC_ORANGE},
        {"green",     "6", RGB_MODE_STATIC_GREEN},
        {"off",       "7", RGB_MODE_OFF},
        {"custom",    "8", RGB_MODE_STATIC_CUSTOM},
        {"fade",      "9", RGB_MODE_FADE},
        {"blink",    "10", RGB_MODE_BLINK},
        {"chase",    "11", RGB_MODE_CHASE},
        {"fire",     "12", RGB_MODE_FIRE},
    };
    for (const auto& m : kMap) {
        if (strcmp(s, m.name) == 0 || strcmp(s, m.num) == 0) {
            disp->SetRgbMode(m.mode);
            return;
        }
    }
}

esp_err_t CompanionService::RgbModeHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char mode_buf[32] = {0};
        if (httpd_query_key_value(query, "mode", mode_buf, sizeof(mode_buf)) == ESP_OK) {
            ApplyRgbModeString(self ? self->display_ : nullptr, mode_buf);
        }
    }
    return RgbConfigHandler(req);
}

esp_err_t CompanionService::RgbConfigHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    if (!self || !self->display_)
        return ESP_FAIL;

    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char en_buf[16] = {0};
        char eff_buf[32] = {0};
        char hex_buf[32] = {0};
        char bri_buf[16] = {0};
        char spd_buf[16] = {0};
        char r_buf[16] = {0}, g_buf[16] = {0}, b_buf[16] = {0};

        if (httpd_query_key_value(query, "enabled", en_buf, sizeof(en_buf)) == ESP_OK) {
            bool en = (strcmp(en_buf, "1") == 0 || strcmp(en_buf, "true") == 0);
            self->display_->SetRgbEnabled(en);
        }
        if (httpd_query_key_value(query, "effect", eff_buf, sizeof(eff_buf)) == ESP_OK) {
            ApplyRgbModeString(self->display_, eff_buf);
        }
        if (httpd_query_key_value(query, "hex", hex_buf, sizeof(hex_buf)) == ESP_OK) {
            self->display_->SetRgbHexColor(UrlDecode(hex_buf));
        }
        if (httpd_query_key_value(query, "brightness", bri_buf, sizeof(bri_buf)) == ESP_OK) {
            self->display_->SetRgbBrightness((uint8_t)atoi(bri_buf));
        }
        if (httpd_query_key_value(query, "speed", spd_buf, sizeof(spd_buf)) == ESP_OK) {
            self->display_->SetRgbSpeed((uint8_t)atoi(spd_buf));
        }
        if (httpd_query_key_value(query, "r", r_buf, sizeof(r_buf)) == ESP_OK &&
            httpd_query_key_value(query, "g", g_buf, sizeof(g_buf)) == ESP_OK &&
            httpd_query_key_value(query, "b", b_buf, sizeof(b_buf)) == ESP_OK) {
            self->display_->SetRgbCustomColor((uint8_t)atoi(r_buf), (uint8_t)atoi(g_buf),
                                              (uint8_t)atoi(b_buf));
        }
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddBoolToObject(root, "enabled", self->display_->IsRgbEnabled());
    cJSON_AddNumberToObject(root, "mode", (int)self->display_->GetRgbMode());

    static const char* kModeNames[] = {"breathing", "rainbow", "strobe", "cyan",   "purple",
                                       "orange",    "green",   "off",    "custom", "fade",
                                       "blink",     "chase",   "fire"};
    int m = (int)self->display_->GetRgbMode();
    const char* m_name = (m >= 0 && m < 13) ? kModeNames[m] : "breathing";
    cJSON_AddStringToObject(root, "mode_name", m_name);

    cJSON_AddStringToObject(root, "hex", self->display_->GetRgbHexColor().c_str());

    uint8_t r = 0, g = 0, b = 0;
    self->display_->GetRgbCustomColor(r, g, b);
    cJSON_AddNumberToObject(root, "r", r);
    cJSON_AddNumberToObject(root, "g", g);
    cJSON_AddNumberToObject(root, "b", b);

    cJSON_AddNumberToObject(root, "brightness", self->display_->GetRgbBrightness());
    cJSON_AddNumberToObject(root, "speed", self->display_->GetRgbSpeed());

    cJSON* favs = cJSON_CreateArray();
    for (const auto& fav : self->display_->GetRgbFavorites()) {
        cJSON* fi = cJSON_CreateObject();
        cJSON_AddStringToObject(fi, "id", fav.id.c_str());
        cJSON_AddStringToObject(fi, "name", fav.name.c_str());
        cJSON_AddStringToObject(fi, "hex", fav.hex.c_str());
        cJSON_AddNumberToObject(fi, "r", fav.r);
        cJSON_AddNumberToObject(fi, "g", fav.g);
        cJSON_AddNumberToObject(fi, "b", fav.b);
        cJSON_AddNumberToObject(fi, "mode", (int)fav.mode);
        cJSON_AddNumberToObject(fi, "brightness", fav.brightness);
        cJSON_AddNumberToObject(fi, "speed", fav.speed);
        cJSON_AddItemToArray(favs, fi);
    }
    cJSON_AddItemToObject(root, "favorites", favs);

    const char* resp = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    esp_err_t res = httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    cJSON_free((void*)resp);
    cJSON_Delete(root);
    return res;
}

esp_err_t CompanionService::RgbFavSaveHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    if (!self || !self->display_)
        return ESP_FAIL;

    char buf[512] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret > 0) {
        buf[ret] = '\0';
        cJSON* root = cJSON_Parse(buf);
        if (root) {
            cJSON* j_name = cJSON_GetObjectItem(root, "name");
            cJSON* j_hex = cJSON_GetObjectItem(root, "hex");
            cJSON* j_mode = cJSON_GetObjectItem(root, "mode");
            cJSON* j_bri = cJSON_GetObjectItem(root, "brightness");
            cJSON* j_spd = cJSON_GetObjectItem(root, "speed");

            std::string name =
                (j_name && j_name->valuestring) ? j_name->valuestring : "Màu Yêu Thích";
            std::string hex = (j_hex && j_hex->valuestring) ? j_hex->valuestring
                                                            : self->display_->GetRgbHexColor();
            RgbEffectMode mode =
                j_mode ? (RgbEffectMode)j_mode->valueint : self->display_->GetRgbMode();
            uint8_t bri = j_bri ? (uint8_t)j_bri->valueint : self->display_->GetRgbBrightness();
            uint8_t spd = j_spd ? (uint8_t)j_spd->valueint : self->display_->GetRgbSpeed();

            self->display_->AddRgbFavorite(name, hex, mode, bri, spd);
            cJSON_Delete(root);
        }
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::RgbFavDeleteHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    if (!self || !self->display_)
        return ESP_FAIL;

    char query[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char id_buf[64] = {0};
        if (httpd_query_key_value(query, "id", id_buf, sizeof(id_buf)) == ESP_OK) {
            self->display_->DeleteRgbFavorite(id_buf);
        }
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

esp_err_t CompanionService::RgbFavApplyHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    if (!self || !self->display_)
        return ESP_FAIL;

    char query[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char id_buf[64] = {0};
        if (httpd_query_key_value(query, "id", id_buf, sizeof(id_buf)) == ESP_OK) {
            self->display_->ApplyRgbFavorite(id_buf);
        }
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, "{\"status\":\"ok\"}", HTTPD_RESP_USE_STRLEN);
}

void CompanionService::FetchWeather() {
    esp_http_client_config_t config = {};
    config.url = "http://wttr.in/DakLak?format=%t|%h|%C";
    config.timeout_ms = 8000;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client)
        return;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err == ESP_OK) {
        esp_http_client_fetch_headers(client);
        char buffer[128] = {0};
        int read_len = esp_http_client_read_response(client, buffer, sizeof(buffer) - 1);
        if (read_len > 0) {
            buffer[read_len] = '\0';
            ESP_LOGI(TAG, "Weather response: %s", buffer);

            int temp = 28;
            int hum = 70;
            char cond_buf[64] = "Mây nhẹ";
            const char* icon = "🌤";

            char* p1 = strchr(buffer, '|');
            if (p1) {
                *p1 = '\0';
                temp = atoi(buffer);
                char* p2 = strchr(p1 + 1, '|');
                if (p2) {
                    *p2 = '\0';
                    hum = atoi(p1 + 1);
                    strncpy(cond_buf, p2 + 1, sizeof(cond_buf) - 1);
                }
            }

            char* newline = strpbrk(cond_buf, "\r\n");
            if (newline)
                *newline = '\0';

            std::string cond_str = cond_buf;
            std::string lower_cond;
            lower_cond.reserve(cond_str.size());
            for (char ch : cond_str) {
                lower_cond.push_back((char)::tolower((unsigned char)ch));
            }

            const char* vn_cond = cond_buf;
            static const struct { const char* k; const char* vn; const char* ic; } kMap[] = {
                {"thunder", "Dông sét", "⛈"}, {"storm", "Dông sét", "⛈"},
                {"heavy", "Mưa lớn", "🌧"}, {"patchy", "Mưa rải rác", "🌧"},
                {"rain", "Có mưa", "🌧"}, {"shower", "Mưa rào", "🌧"}, {"drizzle", "Mưa nhỏ", "🌧"},
                {"partly", "Mây rải rác", "🌤"}, {"sunny", "Nắng ráo", "☀️"}, {"clear", "Nắng ráo", "☀️"},
                {"overcast", "Trời âm u", "☁️"}, {"cloud", "Nhiều mây", "☁️"},
                {"mist", "Sương mù", "🌫"}, {"fog", "Sương mù", "🌫"},
            };
            for (const auto& m : kMap) {
                if (lower_cond.find(m.k) != std::string::npos) {
                    vn_cond = m.vn;
                    icon = m.ic;
                    break;
                }
            }

            if (display_) {
                display_->SetWeatherData(temp, hum, vn_cond, icon);
            }
        }
    }
    esp_http_client_cleanup(client);
}

void CompanionService::ServiceTask(void* arg) {
    auto* self = static_cast<CompanionService*>(arg);

    while (self->running_) {
        std::string ip_str = GetActiveBoardIp();
        if (!ip_str.empty()) {
            if (self->display_) {
                self->display_->SetIpAddress(ip_str.c_str());
            }

            if (self->server_ == nullptr) {
                ESP_LOGI(TAG,
                         "Wi-Fi is ready with IP %s. Starting Companion Web Server on port 80...",
                         ip_str.c_str());
                self->StartHttpServer();
            }

            if (!self->IsYouTubeStreamActive()) {
                self->FetchWeather();
            }

            // Kiem tra moi 2 giay de dong bo WebSocket & giu server luon song
            for (int i = 0; i < 450 && self->running_; ++i) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                if (!self->IsYouTubeStreamActive()) {
                    self->BroadcastWsStatus();
                }
            }
            continue;
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    vTaskDelete(NULL);
}

esp_err_t CompanionService::ScreenSaverStatusHandler(httpd_req_t* req) {
    char query[64] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char rescan_buf[8] = {0};
        if (httpd_query_key_value(query, "rescan", rescan_buf, sizeof(rescan_buf)) == ESP_OK &&
            (rescan_buf[0] == '1' || rescan_buf[0] == 't')) {
            GifManager::GetInstance().ScanSdGifs();
        }
    }
    cJSON* root = GifManager::GetInstance().BuildStatusJson(true);
    char* rendered = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered) {
        cJSON_free(rendered);
    }
    cJSON_Delete(root);
    return res;
}

esp_err_t CompanionService::ScreenSaverControlHandler(httpd_req_t* req) {
    auto& os = SmartOsManager::GetInstance();
    auto& gm = GifManager::GetInstance();

    std::string action;
    std::string gif_name;
    std::string def_gif;
    std::string mode_str;
    std::string playlist_csv;
    std::string exit_mode;
    int rotate_sec = -1;
    int auto_en = -1;
    int timeout_sec = -1;
    int dt_en = -1;
    int dt_ms = -1;
    int fit_en = -1;

    char query[512] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char buf[256] = {0};
        auto q_s = [&](const char* k, std::string& d) {
            if (httpd_query_key_value(query, k, buf, sizeof(buf)) == ESP_OK) d = UrlDecode(buf);
        };
        auto q_i = [&](const char* k, int& d, bool is_b) {
            if (httpd_query_key_value(query, k, buf, sizeof(buf)) == ESP_OK)
                d = is_b ? ((buf[0] == '1' || buf[0] == 't') ? 1 : 0) : atoi(buf);
        };
        q_s("action", action); q_s("gif", gif_name); q_s("default_gif", def_gif);
        q_s("mode", mode_str); q_s("playlist", playlist_csv); q_s("exit_mode", exit_mode);
        q_i("rotate_sec", rotate_sec, false); q_i("auto", auto_en, true);
        q_i("timeout", timeout_sec, false); q_i("double_tap", dt_en, true);
        q_i("dt_ms", dt_ms, false); q_i("fit", fit_en, true);
    }

    if (req->method == HTTP_POST && req->content_len > 0 && req->content_len < 1536) {
        std::string body(req->content_len + 1, '\0');
        int r = httpd_req_recv(req, &body[0], req->content_len);
        if (r > 0) {
            body[r] = '\0';
            if (cJSON* j = cJSON_Parse(body.c_str())) {
                auto j_s = [&](const char* k, std::string& d) {
                    if (cJSON* it = cJSON_GetObjectItem(j, k); it && cJSON_IsString(it)) d = it->valuestring;
                };
                auto j_i = [&](const char* k, int& d, bool is_b) {
                    if (cJSON* it = cJSON_GetObjectItem(j, k)) {
                        if (is_b) d = (cJSON_IsTrue(it) || it->valueint == 1) ? 1 : 0;
                        else if (cJSON_IsNumber(it)) d = it->valueint;
                    }
                };
                j_s("action", action); j_s("gif", gif_name); j_s("default_gif", def_gif);
                j_s("mode", mode_str); j_s("exit_mode", exit_mode);
                j_i("rotate_sec", rotate_sec, false); j_i("auto", auto_en, true);
                j_i("timeout", timeout_sec, false); j_i("double_tap", dt_en, true);
                j_i("dt_ms", dt_ms, false); j_i("fit", fit_en, true);
                if (cJSON* it = cJSON_GetObjectItem(j, "playlist")) {
                    if (cJSON_IsArray(it)) {
                        std::vector<std::string> pl;
                        for (int k = 0, sz = cJSON_GetArraySize(it); k < sz; ++k) {
                            if (cJSON* e = cJSON_GetArrayItem(it, k); e && cJSON_IsString(e) && e->valuestring[0])
                                pl.emplace_back(e->valuestring);
                        }
                        gm.SetPlaylist(pl);
                    } else if (cJSON_IsString(it)) {
                        playlist_csv = it->valuestring;
                    }
                }
                cJSON_Delete(j);
            }
        }
    }

    if (!mode_str.empty()) {
        gm.SetPlayMode(mode_str == "single" ? GifPlayMode::SINGLE_GIF : GifPlayMode::ROTATE_PLAYLIST);
    }
    if (rotate_sec > 0) gm.SetRotateIntervalSec(static_cast<uint16_t>(rotate_sec));
    if (fit_en >= 0) gm.SetScaleFullscreen(fit_en == 1);
    if (!def_gif.empty()) gm.SetDefaultGif(def_gif);
    if (auto_en >= 0) os.SetAutoScreenSaverEnabled(auto_en == 1);
    if (timeout_sec > 0) os.SetScreenSaverTimeoutSec(static_cast<uint32_t>(timeout_sec));
    if (dt_en >= 0) os.SetDoubleTapEnabled(dt_en == 1);
    if (dt_ms > 0) os.SetDoubleTapWindowMs(static_cast<uint16_t>(dt_ms));
    if (!exit_mode.empty()) os.SetSingleTapExitSaver(exit_mode != "double");

    if (!playlist_csv.empty()) {
        std::vector<std::string> pl;
        size_t s = 0;
        while (s < playlist_csv.size()) {
            size_t c = playlist_csv.find(',', s);
            std::string tok = (c == std::string::npos) ? playlist_csv.substr(s) : playlist_csv.substr(s, c - s);
            if (!tok.empty()) pl.push_back(tok);
            if (c == std::string::npos) break;
            s = c + 1;
        }
        gm.SetPlaylist(pl);
    }

    if (action == "start") {
        if (!gif_name.empty()) {
            gm.SelectGif(gif_name, true);
        } else {
            os.StartScreenSaver();
        }
    } else if (action == "stop") {
        os.ExitScreenSaver(true);
    } else if (action == "pause") {
        gm.Pause();
    } else if (action == "resume") {
        gm.Resume();
    } else if (action == "next") {
        gm.NextGif(true);
    } else if (action == "prev") {
        gm.PrevGif(true);
    } else if (action == "select" && !gif_name.empty()) {
        gm.SelectGif(gif_name, true);
    } else if (!gif_name.empty()) {
        gm.SelectGif(gif_name, false);
    }

    cJSON* root = gm.BuildStatusJson(false);
    char* rendered = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered) cJSON_free(rendered);
    cJSON_Delete(root);
    return res;
}

static bool SaveUploadStreamToSd(httpd_req_t* req, const char* dir, const std::string& full_path) {
    mkdir(dir, 0775);
    FILE* fp = fopen(full_path.c_str(), "wb");
    if (!fp) return false;
    constexpr size_t kChunk = 4096;
    char* chunk = static_cast<char*>(heap_caps_malloc(kChunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!chunk) {
        fclose(fp);
        unlink(full_path.c_str());
        return false;
    }
    size_t remaining = req->content_len;
    bool ok = true;
    while (remaining > 0) {
        int got = httpd_req_recv(req, chunk, std::min(remaining, kChunk));
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false;
            break;
        }
        if (fwrite(chunk, 1, static_cast<size_t>(got), fp) != static_cast<size_t>(got)) {
            ok = false;
            break;
        }
        remaining -= static_cast<size_t>(got);
    }
    heap_caps_free(chunk);
    fclose(fp);
    if (!ok) unlink(full_path.c_str());
    return ok;
}

esp_err_t CompanionService::ScreenSaverUploadHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0}, name_raw[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "name", name_raw, sizeof(name_raw));
    }
    std::string filename = UrlDecode(name_raw);
    if (filename.empty() || filename.size() > 96 ||
        filename.find("..") != std::string::npos ||
        filename.find('/') != std::string::npos ||
        filename.find('\\') != std::string::npos) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Tên file không hợp lệ\"}");
    }
    if (filename.size() < 5 || strcasecmp(filename.c_str() + filename.size() - 4, ".gif") != 0) {
        filename += ".gif";
    }
    if (req->content_len == 0 || req->content_len > GifManager::kMaxGifFileBytes ||
        !SmartOsManager::GetInstance().IsSdMounted()) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Lỗi dung lượng hoặc thẻ SD\"}");
    }

    if (GifManager::GetInstance().IsActiveSdFile(filename)) {
        SmartOsManager::GetInstance().ExitScreenSaver(true);
        vTaskDelay(pdMS_TO_TICKS(80));
    }

    std::string full_path = std::string("/sdcard/screensaver/") + filename;
    if (!SaveUploadStreamToSd(req, "/sdcard/screensaver", full_path)) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Lỗi ghi file GIF\"}");
    }

    uint16_t gw = 0, gh = 0;
    size_t gsz = 0;
    std::string val_err;
    if (!GifManager::ValidateGifFile(full_path, &gw, &gh, &gsz, &val_err)) {
        unlink(full_path.c_str());
        std::string resp = "{\"status\":\"fail\",\"error\":\"" + val_err + "\"}";
        return httpd_resp_sendstr(req, resp.c_str());
    }

    GifManager::GetInstance().ScanSdGifs();
    char ok_resp[256];
    snprintf(ok_resp, sizeof(ok_resp),
             "{\"status\":\"ok\",\"name\":\"%s\",\"w\":%u,\"h\":%u,\"size\":%u}",
             filename.c_str(), gw, gh, static_cast<unsigned>(gsz));
    return httpd_resp_sendstr(req, ok_resp);
}

esp_err_t CompanionService::ScreenSaverDeleteHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0};
    char name_raw[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "name", name_raw, sizeof(name_raw));
    }
    std::string filename = UrlDecode(name_raw);
    bool ok = GifManager::GetInstance().DeleteSdGif(filename);
    return httpd_resp_sendstr(req, ok ? "{\"status\":\"ok\"}" : "{\"status\":\"fail\"}");
}

esp_err_t CompanionService::WallpaperListHandler(httpd_req_t* req) {
    char query[64] = {0};
    bool rescan = true;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char buf[8] = {0};
        if (httpd_query_key_value(query, "rescan", buf, sizeof(buf)) == ESP_OK && buf[0] == '0') {
            rescan = false;
        }
    }
    cJSON* root = WallpaperManager::GetInstance().BuildStatusJson(rescan);
    char* rendered = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered) cJSON_free(rendered);
    cJSON_Delete(root);
    return res;
}

esp_err_t CompanionService::WallpaperSetHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    std::string wp_id;
    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char buf[160] = {0};
        if (httpd_query_key_value(query, "id", buf, sizeof(buf)) == ESP_OK) wp_id = UrlDecode(buf);
        else if (httpd_query_key_value(query, "name", buf, sizeof(buf)) == ESP_OK) wp_id = UrlDecode(buf);
    }
    if (req->method == HTTP_POST && req->content_len > 0 && req->content_len < 512) {
        std::string body(req->content_len + 1, '\0');
        int r = httpd_req_recv(req, &body[0], req->content_len);
        if (r > 0) {
            body[r] = '\0';
            if (cJSON* j = cJSON_Parse(body.c_str())) {
                cJSON* it = cJSON_GetObjectItem(j, "id");
                if (!it) it = cJSON_GetObjectItem(j, "name");
                if (it && cJSON_IsString(it)) wp_id = it->valuestring;
                cJSON_Delete(j);
            }
        }
    }

    std::string err;
    bool ok = WallpaperManager::GetInstance().SetActiveWallpaper(wp_id, &err);
    SmartOsManager::GetInstance().NotifyStageUpdated();
    if (!ok) {
        std::string resp = "{\"status\":\"fail\",\"error\":\"" + err + "\"}";
        return httpd_resp_sendstr(req, resp.c_str());
    }
    std::string resp = "{\"status\":\"ok\",\"active\":\"" + WallpaperManager::GetInstance().GetActiveWallpaper() + "\"}";
    return httpd_resp_sendstr(req, resp.c_str());
}

esp_err_t CompanionService::WallpaperUploadHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0}, name_raw[128] = {0}, apply_raw[8] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "name", name_raw, sizeof(name_raw));
        httpd_query_key_value(query, "apply", apply_raw, sizeof(apply_raw));
    }
    std::string filename = UrlDecode(name_raw);
    if (filename.empty() || filename.size() > 96 ||
        filename.find("..") != std::string::npos ||
        filename.find('/') != std::string::npos ||
        filename.find('\\') != std::string::npos) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Tên file không hợp lệ\"}");
    }
    if (req->content_len == 0 || req->content_len > WallpaperManager::kMaxUploadBytes ||
        !SmartOsManager::GetInstance().IsSdMounted()) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Lỗi dung lượng hoặc thẻ SD\"}");
    }

    std::string full_path = std::string("/sdcard/wallpapers/") + filename;
    if (!SaveUploadStreamToSd(req, "/sdcard/wallpapers", full_path)) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Lỗi ghi hình nền\"}");
    }

    WallpaperManager::GetInstance().ScanWallpapers();
    if (apply_raw[0] == '1' || apply_raw[0] == 't') {
        std::string err;
        if (!WallpaperManager::GetInstance().SetActiveWallpaper("sd:" + filename, &err)) {
            unlink(full_path.c_str());
            WallpaperManager::GetInstance().ScanWallpapers();
            std::string resp = "{\"status\":\"fail\",\"error\":\"" + err + "\"}";
            return httpd_resp_sendstr(req, resp.c_str());
        }
        SmartOsManager::GetInstance().NotifyStageUpdated();
    }
    std::string ok_resp = "{\"status\":\"ok\",\"id\":\"sd:" + filename + "\"}";
    return httpd_resp_sendstr(req, ok_resp.c_str());
}

esp_err_t CompanionService::WallpaperDeleteHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0};
    char name_raw[128] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "name", name_raw, sizeof(name_raw));
    }
    bool ok = WallpaperManager::GetInstance().DeleteWallpaper(UrlDecode(name_raw));
    SmartOsManager::GetInstance().NotifyStageUpdated();
    return httpd_resp_sendstr(req, ok ? "{\"status\":\"ok\"}" : "{\"status\":\"fail\"}");
}

esp_err_t CompanionService::StorageInfoHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    auto& os = SmartOsManager::GetInstance();
    char query[64] = {0};
    std::string health_msg;
    bool run_check = false;
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char buf[8] = {0};
        if (httpd_query_key_value(query, "check", buf, sizeof(buf)) == ESP_OK && buf[0] == '1') {
            run_check = true;
        }
    }
    if (run_check) {
        os.CheckSdHealth(&health_msg);
    }

    uint64_t tot = 0, fr = 0;
    bool ok = os.GetSdStorageBytes(&tot, &fr);
    uint64_t used = (ok && tot >= fr) ? (tot - fr) : 0;

    auto gifs = GifManager::GetInstance().GetCachedSdGifs();
    auto wps = WallpaperManager::GetInstance().GetCachedWallpapers();
    auto songs = MusicPlayer::GetInstance().GetSongList();
    int wp_sd = 0;
    for (const auto& w : wps) if (!w.is_preset) wp_sd++;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "mounted", os.IsSdMounted());
    cJSON_AddNumberToObject(root, "total_bytes", static_cast<double>(tot));
    cJSON_AddNumberToObject(root, "used_bytes", static_cast<double>(used));
    cJSON_AddNumberToObject(root, "free_bytes", static_cast<double>(fr));
    cJSON_AddNumberToObject(root, "gif_count", static_cast<int>(gifs.size()));
    cJSON_AddNumberToObject(root, "wallpaper_count", wp_sd);
    cJSON_AddNumberToObject(root, "music_count", static_cast<int>(songs.size()));
    if (!health_msg.empty()) {
        cJSON_AddStringToObject(root, "health", health_msg.c_str());
    }

    char* rendered = cJSON_PrintUnformatted(root);
    esp_err_t res = httpd_resp_send(req, rendered ? rendered : "{}", HTTPD_RESP_USE_STRLEN);
    if (rendered) cJSON_free(rendered);
    cJSON_Delete(root);
    return res;
}

esp_err_t CompanionService::OsControlHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    auto& os = SmartOsManager::GetInstance();
    std::string app_str;
    std::string action_str;
    int sub_page = 0;
    int dark = -1;
    int bri = -1;
    int vol = -1;
    int anim_spd = -1;
    int trans_en = -1;
    int rot = -1;

    char query[256] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char buf[64] = {0};
        auto q_s = [&](const char* k, std::string& d) {
            if (httpd_query_key_value(query, k, buf, sizeof(buf)) == ESP_OK) d = UrlDecode(buf);
        };
        auto q_i = [&](const char* k, int& d, bool is_b) {
            if (httpd_query_key_value(query, k, buf, sizeof(buf)) == ESP_OK)
                d = is_b ? ((buf[0] == '1' || buf[0] == 't') ? 1 : 0) : atoi(buf);
        };
        q_s("app", app_str); q_s("action", action_str);
        q_i("sub", sub_page, false); q_i("dark", dark, true);
        q_i("brightness", bri, false); q_i("volume", vol, false);
        q_i("anim_speed", anim_spd, false); q_i("transitions", trans_en, true);
        q_i("rotation", rot, false);
    }

    if (req->method == HTTP_POST && req->content_len > 0 && req->content_len < 512) {
        std::string body(req->content_len + 1, '\0');
        int r = httpd_req_recv(req, &body[0], req->content_len);
        if (r > 0) {
            body[r] = '\0';
            if (cJSON* j = cJSON_Parse(body.c_str())) {
                auto j_s = [&](const char* k, std::string& d) {
                    if (cJSON* it = cJSON_GetObjectItem(j, k); it && cJSON_IsString(it)) d = it->valuestring;
                };
                auto j_i = [&](const char* k, int& d, bool is_b) {
                    if (cJSON* it = cJSON_GetObjectItem(j, k)) {
                        if (is_b) d = (cJSON_IsTrue(it) || it->valueint == 1) ? 1 : 0;
                        else if (cJSON_IsNumber(it)) d = it->valueint;
                    }
                };
                j_s("app", app_str); j_s("action", action_str);
                j_i("sub_page", sub_page, false); j_i("dark_mode", dark, true);
                j_i("brightness", bri, false); j_i("volume", vol, false);
                j_i("anim_speed", anim_spd, false); j_i("transitions", trans_en, true);
                j_i("rotation", rot, false);
                cJSON_Delete(j);
            }
        }
    }

    if (rot >= 0) {
        if (rot == 90) rot = 1;
        else if (rot == 180) rot = 2;
        else if (rot == 270) rot = 3;
        os.SetScreenRotation(static_cast<uint8_t>(rot & 0x03));
    }
    if (dark >= 0) os.SetDarkMode(dark == 1);
    if (bri >= 0) os.SetBrightness(bri);
    if (vol >= 0) os.SetVolume(vol);
    if (anim_spd >= 0) os.SetAnimSpeed(static_cast<uint8_t>(anim_spd));
    if (trans_en >= 0) os.SetTransitionsEnabled(trans_en == 1);

    if (action_str == "reset_ui") {
        os.ResetUiSettingsToDefaults();
    } else if (action_str == "rotate") {
        os.SetScreenRotation((os.GetScreenRotation() + 1) & 0x03);
    } else if (action_str == "reboot") {
        httpd_resp_sendstr(req, "{\"status\":\"rebooting\"}");
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_restart();
        return ESP_OK;
    } else if (action_str == "back") {
        os.NavigateBack();
    } else if (action_str == "home") {
        os.NavigateHome();
    } else if (action_str == "recent") {
        os.ToggleRecentApps();
    }

    if (!app_str.empty()) {
        if (app_str == "HOME" || app_str == "home") os.LaunchApp(OsAppId::HOME, 0);
        else if (app_str == "SCREENSAVER" || app_str == "screensaver") os.StartScreenSaver();
        else if (app_str == "YOUTUBE" || app_str == "youtube") os.LaunchApp(OsAppId::YOUTUBE, sub_page);
        else if (app_str == "MUSIC" || app_str == "music") os.LaunchApp(OsAppId::MUSIC, sub_page);
        else if (app_str == "SETTINGS" || app_str == "settings") os.LaunchApp(OsAppId::SETTINGS, sub_page);
        else if (app_str == "ROBOT_FACE" || app_str == "robot") os.LaunchApp(OsAppId::ROBOT_FACE, sub_page);
    }

    char out[224];
    snprintf(out, sizeof(out),
             "{\"status\":\"ok\",\"os_state\":\"%s\",\"dark_mode\":%s,\"brightness\":%d,\"volume\":%d,\"rotation\":%u,\"wallpaper\":\"%s\"}",
             os.GetCurrentStateName(), os.IsDarkMode() ? "true" : "false",
             os.GetBrightness(), os.GetVolume(), static_cast<unsigned>(os.GetScreenRotation()),
             WallpaperManager::GetInstance().GetActiveWallpaper().c_str());
    CompanionService::GetInstance().BroadcastWsStatus();
    return httpd_resp_sendstr(req, out);
}

void CompanionService::BroadcastWsStatus() {
    if (server_ == nullptr) return;
    bool any_client = false;
    for (int fd : ws_client_fds_) {
        if (fd >= 0) {
            any_client = true;
            break;
        }
    }
    if (!any_client) return;

    cJSON* root = BuildCommonStatusJson(display_, IsYouTubeStreamActive());
    char* rendered = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (rendered == nullptr) return;

    httpd_ws_frame_t pkt = {};
    pkt.type = HTTPD_WS_TYPE_TEXT;
    pkt.payload = reinterpret_cast<uint8_t*>(rendered);
    pkt.len = strlen(rendered);

    int yt_fd = youtube_stream_socket_.load(std::memory_order_acquire);
    for (int i = 0; i < 4; ++i) {
        int fd = ws_client_fds_[i];
        if (fd < 0 || fd == yt_fd) continue;
        if (httpd_ws_get_fd_info(server_, fd) != HTTPD_WS_CLIENT_WEBSOCKET ||
            httpd_ws_send_frame_async(server_, fd, &pkt) != ESP_OK) {
            ws_client_fds_[i] = -1;
        }
    }
    cJSON_free(rendered);
}

esp_err_t CompanionService::MusicPauseHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[64] = {0};
    char act[16] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "action", act, sizeof(act));
    }
    if (act[0] == '\0' && strstr(req->uri, "/resume") != nullptr) {
        strcpy(act, "resume");
    }
    auto& mp = MusicPlayer::GetInstance();
    if (strcmp(act, "pause") == 0) {
        mp.Pause();
    } else if (strcmp(act, "resume") == 0) {
        mp.Resume();
    } else {
        mp.TogglePause();
    }
    SmartOsManager::GetInstance().NotifyStageUpdated();
    CompanionService::GetInstance().BroadcastWsStatus();

    char resp[128];
    snprintf(resp, sizeof(resp),
             "{\"status\":\"ok\",\"playing\":%s,\"paused\":%s,\"progress_permille\":%d}",
             mp.IsPlaying() ? "true" : "false",
             mp.IsPaused() ? "true" : "false",
             mp.GetProgressPermille());
    return httpd_resp_sendstr(req, resp);
}

esp_err_t CompanionService::NavigationHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, "{\"status\":\"disabled\",\"active\":false}");
}

esp_err_t CompanionService::WsControlHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    if (self == nullptr) return ESP_FAIL;

    int fd = httpd_req_to_sockfd(req);
    if (req->method == HTTP_GET) {
        bool stored = false;
        for (int i = 0; i < 4; ++i) {
            if (self->ws_client_fds_[i] == fd) {
                stored = true;
                break;
            }
        }
        if (!stored) {
            for (int i = 0; i < 4; ++i) {
                if (self->ws_client_fds_[i] < 0) {
                    self->ws_client_fds_[i] = fd;
                    stored = true;
                    break;
                }
            }
            if (!stored) {
                self->ws_client_fds_[0] = fd;
            }
        }
        self->BroadcastWsStatus();
        return ESP_OK;
    }

    httpd_ws_frame_t pkt = {};
    esp_err_t err = httpd_ws_recv_frame(req, &pkt, 0);
    if (err != ESP_OK || pkt.len == 0 || pkt.len > 1024) {
        return err;
    }
    std::string payload(pkt.len + 1, '\0');
    pkt.payload = reinterpret_cast<uint8_t*>(&payload[0]);
    if (httpd_ws_recv_frame(req, &pkt, pkt.len) != ESP_OK) {
        return ESP_FAIL;
    }
    payload[pkt.len] = '\0';

    if (cJSON* j = cJSON_Parse(payload.c_str())) {
        auto& os = SmartOsManager::GetInstance();
        auto& gm = GifManager::GetInstance();
        auto& mp = MusicPlayer::GetInstance();
        cJSON* cmd_it = cJSON_GetObjectItem(j, "cmd");
        std::string cmd = (cmd_it && cJSON_IsString(cmd_it)) ? cmd_it->valuestring : "";

        if (cmd == "os") {
            cJSON* app_it = cJSON_GetObjectItem(j, "app");
            cJSON* act_it = cJSON_GetObjectItem(j, "action");
            if (act_it && cJSON_IsString(act_it)) {
                std::string a = act_it->valuestring;
                if (a == "back") os.NavigateBack();
                else if (a == "home") os.NavigateHome();
                else if (a == "recent") os.ToggleRecentApps();
            }
            if (app_it && cJSON_IsString(app_it)) {
                std::string ap = app_it->valuestring;
                if (ap == "HOME") os.LaunchApp(OsAppId::HOME, 0);
                else if (ap == "SCREENSAVER") os.StartScreenSaver();
                else if (ap == "MUSIC") os.LaunchApp(OsAppId::MUSIC, 0);
                else if (ap == "YOUTUBE") os.LaunchApp(OsAppId::YOUTUBE, 0);
                else if (ap == "SETTINGS") os.LaunchApp(OsAppId::SETTINGS, 0);
                else if (ap == "ROBOT_FACE") os.LaunchApp(OsAppId::ROBOT_FACE, 0);
            }
        } else if (cmd == "screensaver") {
            cJSON* act_it = cJSON_GetObjectItem(j, "action");
            cJSON* gif_it = cJSON_GetObjectItem(j, "gif");
            std::string a = (act_it && cJSON_IsString(act_it)) ? act_it->valuestring : "";
            std::string g = (gif_it && cJSON_IsString(gif_it)) ? gif_it->valuestring : "";
            if (a == "start") { if (!g.empty()) gm.SelectGif(g, true); else os.StartScreenSaver(); }
            else if (a == "stop") os.ExitScreenSaver(true);
            else if (a == "pause") gm.Pause();
            else if (a == "resume") gm.Resume();
            else if (a == "next") gm.NextGif(true);
            else if (a == "prev") gm.PrevGif(true);
        } else if (cmd == "music") {
            cJSON* act_it = cJSON_GetObjectItem(j, "action");
            std::string a = (act_it && cJSON_IsString(act_it)) ? act_it->valuestring : "";
            if (a == "play") mp.Play("", "random");
            else if (a == "pause") mp.TogglePause();
            else if (a == "stop") mp.Stop();
            else if (a == "next") mp.Next();
            else if (a == "prev") mp.Previous();
            os.NotifyStageUpdated();
        } else if (cmd == "wallpaper") {
            cJSON* id_it = cJSON_GetObjectItem(j, "id");
            if (id_it && cJSON_IsString(id_it)) {
                WallpaperManager::GetInstance().SetActiveWallpaper(id_it->valuestring);
                os.NotifyStageUpdated();
            }
        }
        cJSON_Delete(j);
    }

    self->BroadcastWsStatus();
    return ESP_OK;
}

static std::string LoadStoredWebPin() {
    FILE* fp = fopen("/sdcard/config/web_pin.txt", "rb");
    if (fp != nullptr) {
        char buf[32] = {0};
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        fclose(fp);
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ')) {
            buf[--n] = '\0';
        }
        if (buf[0] != '\0') return std::string(buf);
    }
    Settings cfg("os_cfg", false);
    std::string p = cfg.GetString("web_pin", "1234");
    return p.empty() ? "1234" : p;
}

static void SaveStoredWebPin(const std::string& pin) {
    mkdir("/sdcard/config", 0775);
    FILE* fp = fopen("/sdcard/config/web_pin.txt", "wb");
    if (fp != nullptr) {
        fwrite(pin.data(), 1, pin.size(), fp);
        fclose(fp);
    }
    Settings cfg("os_cfg", true);
    cfg.SetString("web_pin", pin);
}

esp_err_t CompanionService::AuthHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    std::string pin;
    std::string new_pin;
    if (req->content_len > 0 && req->content_len < 256) {
        std::string body(req->content_len + 1, '\0');
        int r = httpd_req_recv(req, &body[0], req->content_len);
        if (r > 0) {
            body[r] = '\0';
            if (cJSON* j = cJSON_Parse(body.c_str())) {
                cJSON* p = cJSON_GetObjectItem(j, "pin");
                cJSON* np = cJSON_GetObjectItem(j, "new_pin");
                if (p && cJSON_IsString(p)) pin = p->valuestring;
                if (np && cJSON_IsString(np)) new_pin = np->valuestring;
                cJSON_Delete(j);
            }
        }
    }

    std::string stored = LoadStoredWebPin();
    if (pin != stored) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Mã PIN không đúng\"}");
    }
    if (!new_pin.empty() && new_pin.size() >= 4 && new_pin.size() <= 16) {
        SaveStoredWebPin(new_pin);
    }
    return httpd_resp_sendstr(req, "{\"status\":\"ok\",\"token\":\"os_admin_ok\"}");
}

static bool ValidateSdPath(const std::string& raw, std::string* out_clean) {
    std::string p = raw.empty() ? "/sdcard" : raw;
    if (p.find("..") != std::string::npos || p.find('\\') != std::string::npos) return false;
    if (p.rfind("/sdcard", 0) != 0) {
        p = (p[0] == '/') ? ("/sdcard" + p) : ("/sdcard/" + p);
    }
    while (p.size() > 7 && p.back() == '/') p.pop_back();
    *out_clean = p;
    return true;
}

esp_err_t CompanionService::FsListHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0};
    char dir_raw[192] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "dir", dir_raw, sizeof(dir_raw));
    }
    std::string clean_dir;
    if (!ValidateSdPath(UrlDecode(dir_raw), &clean_dir)) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Đường dẫn không hợp lệ\"}");
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddStringToObject(root, "dir", clean_dir.c_str());

    uint64_t tot = 0, fr = 0;
    SmartOsManager::GetInstance().GetSdStorageBytes(&tot, &fr);
    cJSON_AddNumberToObject(root, "total_bytes", static_cast<double>(tot));
    cJSON_AddNumberToObject(root, "free_bytes", static_cast<double>(fr));

    cJSON* arr = cJSON_CreateArray();
    DIR* dir = opendir(clean_dir.c_str());
    if (dir != nullptr) {
        struct dirent* e = nullptr;
        int count = 0;
        while ((e = readdir(dir)) != nullptr && count < 120) {
            if (e->d_name[0] == '.') continue;
            std::string full = clean_dir + "/" + e->d_name;
            struct stat st{};
            if (stat(full.c_str(), &st) != 0) continue;
            cJSON* it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "name", e->d_name);
            cJSON_AddStringToObject(it, "path", full.c_str());
            cJSON_AddBoolToObject(it, "is_dir", S_ISDIR(st.st_mode));
            cJSON_AddNumberToObject(it, "size", S_ISDIR(st.st_mode) ? 0 : static_cast<double>(st.st_size));
            cJSON_AddItemToArray(arr, it);
            count++;
        }
        closedir(dir);
    }
    cJSON_AddItemToObject(root, "entries", arr);

    char* rendered = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    esp_err_t res = httpd_resp_sendstr(req, rendered ? rendered : "{}");
    if (rendered) cJSON_free(rendered);
    return res;
}

esp_err_t CompanionService::FsDownloadHandler(httpd_req_t* req) {
    char query[256] = {0};
    char path_raw[192] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "path", path_raw, sizeof(path_raw));
    }
    std::string clean_path;
    if (!ValidateSdPath(UrlDecode(path_raw), &clean_path)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid path");
    }
    FILE* fp = fopen(clean_path.c_str(), "rb");
    if (fp == nullptr) {
        return httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char* chunk = static_cast<char*>(heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (chunk == nullptr) {
        fclose(fp);
        return httpd_resp_send_500(req);
    }
    size_t n = 0;
    while ((n = fread(chunk, 1, 4096, fp)) > 0) {
        if (httpd_resp_send_chunk(req, chunk, n) != ESP_OK) break;
    }
    heap_caps_free(chunk);
    fclose(fp);
    return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t CompanionService::FsUploadHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0};
    char path_raw[192] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "path", path_raw, sizeof(path_raw));
    }
    std::string clean_path;
    if (!ValidateSdPath(UrlDecode(path_raw), &clean_path) || clean_path == "/sdcard") {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Đường dẫn không hợp lệ\"}");
    }
    if (req->content_len == 0 || req->content_len > 16 * 1024 * 1024) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Kích thước file vượt giới hạn 16MB\"}");
    }

    FILE* fp = fopen(clean_path.c_str(), "wb");
    if (fp == nullptr) {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Không thể mở file ghi trên SD\"}");
    }
    char* chunk = static_cast<char*>(heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (chunk == nullptr) {
        fclose(fp);
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Thiếu PSRAM\"}");
    }
    size_t rem = req->content_len;
    bool ok = true;
    while (rem > 0) {
        int got = httpd_req_recv(req, chunk, std::min<size_t>(rem, 4096));
        if (got <= 0) {
            if (got == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ok = false;
            break;
        }
        if (fwrite(chunk, 1, static_cast<size_t>(got), fp) != static_cast<size_t>(got)) {
            ok = false;
            break;
        }
        rem -= static_cast<size_t>(got);
    }
    heap_caps_free(chunk);
    fclose(fp);
    if (!ok) {
        unlink(clean_path.c_str());
        return httpd_resp_sendstr(req, "{\"status\":\"fail\",\"error\":\"Lỗi ghi dữ liệu SD\"}");
    }
    return httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
}

esp_err_t CompanionService::FsDeleteHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");

    char query[256] = {0};
    char path_raw[192] = {0};
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        httpd_query_key_value(query, "path", path_raw, sizeof(path_raw));
    }
    std::string clean_path;
    if (!ValidateSdPath(UrlDecode(path_raw), &clean_path) || clean_path == "/sdcard") {
        return httpd_resp_sendstr(req, "{\"status\":\"fail\"}");
    }
    bool ok = (unlink(clean_path.c_str()) == 0 || rmdir(clean_path.c_str()) == 0);
    return httpd_resp_sendstr(req, ok ? "{\"status\":\"ok\"}" : "{\"status\":\"fail\"}");
}

esp_err_t CompanionService::ScreenshotHandler(httpd_req_t* req) {
    if (!lvgl_port_lock(400)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "LVGL lock timeout");
    }
    lv_draw_buf_t* snap = lv_snapshot_take(lv_screen_active(), LV_COLOR_FORMAT_RGB565);
    lvgl_port_unlock();

    if (snap == nullptr || snap->data == nullptr) {
        if (snap != nullptr) {
            if (lvgl_port_lock(200)) {
                lv_draw_buf_destroy(snap);
                lvgl_port_unlock();
            }
        }
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Snapshot failed");
    }

    const int w = snap->header.w > 0 ? snap->header.w : 320;
    const int h = snap->header.h > 0 ? snap->header.h : 240;
    const uint32_t row_bytes = (w * 3 + 3) & ~3;
    const uint32_t img_bytes = row_bytes * h;
    const uint32_t file_size = 54 + img_bytes;

    uint8_t bmp_hdr[54] = {0};
    bmp_hdr[0] = 'B';
    bmp_hdr[1] = 'M';
    bmp_hdr[2] = (uint8_t)(file_size & 0xFF);
    bmp_hdr[3] = (uint8_t)((file_size >> 8) & 0xFF);
    bmp_hdr[4] = (uint8_t)((file_size >> 16) & 0xFF);
    bmp_hdr[5] = (uint8_t)((file_size >> 24) & 0xFF);
    bmp_hdr[10] = 54;
    bmp_hdr[14] = 40;
    bmp_hdr[18] = (uint8_t)(w & 0xFF);
    bmp_hdr[19] = (uint8_t)((w >> 8) & 0xFF);
    int32_t top_down_h = -h;
    bmp_hdr[22] = (uint8_t)(top_down_h & 0xFF);
    bmp_hdr[23] = (uint8_t)((top_down_h >> 8) & 0xFF);
    bmp_hdr[24] = (uint8_t)((top_down_h >> 16) & 0xFF);
    bmp_hdr[25] = (uint8_t)((top_down_h >> 24) & 0xFF);
    bmp_hdr[26] = 1;
    bmp_hdr[28] = 24;
    bmp_hdr[34] = (uint8_t)(img_bytes & 0xFF);
    bmp_hdr[35] = (uint8_t)((img_bytes >> 8) & 0xFF);
    bmp_hdr[36] = (uint8_t)((img_bytes >> 16) & 0xFF);
    bmp_hdr[37] = (uint8_t)((img_bytes >> 24) & 0xFF);

    httpd_resp_set_type(req, "image/bmp");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    esp_err_t res = httpd_resp_send_chunk(req, reinterpret_cast<const char*>(bmp_hdr), sizeof(bmp_hdr));
    if (res == ESP_OK) {
        constexpr int kBatchRows = 8;
        uint8_t* row_buf = static_cast<uint8_t*>(
            heap_caps_malloc(row_bytes * kBatchRows, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (row_buf != nullptr) {
            const uint32_t stride = snap->header.stride ? snap->header.stride : (w * 2);
            for (int y0 = 0; y0 < h && res == ESP_OK; y0 += kBatchRows) {
                int rows = std::min(kBatchRows, h - y0);
                for (int r = 0; r < rows; ++r) {
                    const uint16_t* srow = reinterpret_cast<const uint16_t*>(snap->data + (y0 + r) * stride);
                    uint8_t* drow = row_buf + r * row_bytes;
                    for (int x = 0; x < w; ++x) {
                        uint16_t p = srow[x];
                        uint8_t red = static_cast<uint8_t>(((p >> 11) & 0x1F) * 255 / 31);
                        uint8_t grn = static_cast<uint8_t>(((p >> 5) & 0x3F) * 255 / 63);
                        uint8_t blu = static_cast<uint8_t>((p & 0x1F) * 255 / 31);
                        drow[x * 3 + 0] = blu;
                        drow[x * 3 + 1] = grn;
                        drow[x * 3 + 2] = red;
                    }
                }
                res = httpd_resp_send_chunk(req, reinterpret_cast<const char*>(row_buf), row_bytes * rows);
            }
            heap_caps_free(row_buf);
        }
        httpd_resp_send_chunk(req, nullptr, 0);
    }

    if (lvgl_port_lock(200)) {
        lv_draw_buf_destroy(snap);
        lvgl_port_unlock();
    }
    return res;
}

esp_err_t CompanionService::DisplayStatusHandler(httpd_req_t* req) {
    auto* self = static_cast<CompanionService*>(req->user_ctx);
    auto& os = SmartOsManager::GetInstance();
    auto& gm = GifManager::GetInstance();
    NavState nav = os.GetNavState();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "status", "ok");
    cJSON_AddNumberToObject(root, "width", 320);
    cJSON_AddNumberToObject(root, "height", 240);
    cJSON_AddStringToObject(root, "active_app", os.GetCurrentStateName());
    cJSON_AddStringToObject(root, "os_state", os.GetCurrentStateName());
    cJSON_AddBoolToObject(root, "dark_mode", os.IsDarkMode());
    cJSON_AddNumberToObject(root, "brightness", os.GetBrightness());
    cJSON_AddStringToObject(root, "wallpaper", WallpaperManager::GetInstance().GetActiveWallpaper().c_str());
    cJSON_AddStringToObject(root, "screensaver_state", gm.GetStateString());
    cJSON_AddStringToObject(root, "screensaver_gif", gm.GetCurrentGif().c_str());
    cJSON_AddBoolToObject(root, "youtube_streaming", self ? self->IsYouTubeStreamActive() : false);
    cJSON_AddBoolToObject(root, "nav_active", nav.active);
    cJSON_AddNumberToObject(root, "map_zoom", os.GetMapZoom());
    cJSON_AddNumberToObject(root, "free_sram", (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "free_psram", (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    char* rendered = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    esp_err_t res = httpd_resp_sendstr(req, rendered ? rendered : "{}");
    if (rendered) cJSON_free(rendered);
    return res;
}

esp_err_t CompanionService::NavigationMapFrameHandler(httpd_req_t* req) {
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_sendstr(req, "{\"status\":\"ok\"}");
}
