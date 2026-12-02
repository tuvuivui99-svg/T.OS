#pragma once

#include <lvgl.h>
#include <atomic>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class SesameFaceDisplay;

enum class OsAppId : uint8_t {
    HOME = 0,
    SCREENSAVER,
    YOUTUBE,
    MUSIC,
    SETTINGS,
    NAVIGATION,
    ROBOT_FACE
};

enum class OsOverlay : uint8_t {
    NONE = 0,
    APP_DRAWER,
    RECENT_APPS,
    QUICK_SETTINGS
};

enum class DrawerSortMode : uint8_t {
    DEFAULT_ORDER = 0,
    NAME_ASC,
    NAME_DESC,
    RECENT_FIRST
};

enum class NotifLevel : uint8_t {
    INFO = 0,
    MUSIC,
    WARNING,
    ERROR_CRIT
};

struct OsNotification {
    uint32_t id = 0;
    NotifLevel level = NotifLevel::INFO;
    std::string title;
    std::string body;
    uint32_t uptime_sec = 0;
    bool unread = true;
};

struct RecentAppEntry {
    OsAppId app = OsAppId::HOME;
    int sub_page = 0;
    uint32_t last_used_sec = 0;
};

struct ScannedWifiAp {
    std::string ssid;
    int8_t rssi = -100;
    bool open_auth = false;
};

struct NavState {
    bool active = false;
    bool has_icon = false;
    uint8_t icon_1bit[288] = {0};
    std::string destination;
    std::string turn;
    std::string distance;
    std::string street;
    std::string eta;
    std::string speed;
    int speed_limit = 60;
    int next_speed_limit = 50;
    std::string next_limit_dist = "250m";
    std::string cam_dist = "300m";
    uint8_t sign_flags = 0x0D;
    std::string warning_text;
    std::string warning_dist;
    std::string remain_time;
    std::string remain_dist;
};

struct OsYoutubeItem {
    std::string id;
    std::string title;
    std::string channel;
    std::string duration;
    int duration_sec = 0;
};

class SmartOsManager {
public:
    static SmartOsManager& GetInstance();

    void Init(SesameFaceDisplay* display);
    bool IsInitialized() const { return initialized_.load(std::memory_order_acquire); }
    void RefreshTextFontInternal(); // Must hold LVGL lock

    // Called from TouchTask (raw portrait 0..239 x 0..319 from FT6336U)
    void ProcessRawTouch(bool pressed, uint16_t raw_x, uint16_t raw_y);

    // App Lifecycle & Navigation (Thread-safe)
    void LaunchApp(OsAppId app, int sub_page = 0);
    void CloseApp(OsAppId app);
    void CloseAllRecentApps();
    void NavigateBack();
    void NavigateHome();
    void ToggleRecentApps();
    void OpenAppDrawer();
    void OpenQuickSettings(bool notif_tab = false);
    void CloseOverlays();

    // Screen Saver controls (SD GIF streaming + Auto GIF + Double Tap + Remote)
    void StartScreenSaver();
    void ExitScreenSaver(bool mark_stopped = false);
    void NotifyScreenSaverUpdated();
    bool IsScreenSaverActive() const {
        return current_app_.load(std::memory_order_acquire) == OsAppId::SCREENSAVER;
    }

    void SetAutoScreenSaverEnabled(bool enabled);
    bool IsAutoScreenSaverEnabled() const { return auto_screensaver_enabled_.load(std::memory_order_relaxed); }

    void SetScreenSaverTimeoutSec(uint32_t sec);
    uint32_t GetScreenSaverTimeoutSec() const {
        return screensaver_timeout_ms_.load(std::memory_order_relaxed) / 1000u;
    }

    void SetSingleTapExitSaver(bool single_tap);
    bool IsSingleTapExitSaver() const { return single_tap_exit_saver_.load(std::memory_order_relaxed); }

    // Settings & Hardware Controls
    void SetDarkMode(bool dark);
    bool IsDarkMode() const { return dark_mode_.load(std::memory_order_relaxed); }

    void SetBrightness(int pct);
    int GetBrightness() const { return brightness_.load(std::memory_order_relaxed); }

    void SetVolume(int pct);
    int GetVolume() const { return volume_.load(std::memory_order_relaxed); }

    void SetWifiEnabled(bool enabled);
    bool IsWifiEnabled() const { return wifi_enabled_.load(std::memory_order_relaxed); }

    void SetDoubleTapEnabled(bool enabled);
    bool IsDoubleTapEnabled() const { return double_tap_enabled_.load(std::memory_order_relaxed); }

    void SetDoubleTapWindowMs(uint16_t window_ms);
    uint16_t GetDoubleTapWindowMs() const { return double_tap_window_ms_.load(std::memory_order_relaxed); }

    void SetAnimSpeed(uint8_t speed_idx);
    uint8_t GetAnimSpeed() const { return anim_speed_.load(std::memory_order_relaxed); }

    void SetTransitionsEnabled(bool enabled);
    bool IsTransitionsEnabled() const { return transitions_enabled_.load(std::memory_order_relaxed); }

    void SetScreenRotation(uint8_t rot);
    uint8_t GetScreenRotation() const { return screen_rotation_.load(std::memory_order_relaxed); }
    int ScrW() const { return (screen_rotation_.load(std::memory_order_relaxed) & 1u) ? 240 : 320; }
    int ScrH() const { return (screen_rotation_.load(std::memory_order_relaxed) & 1u) ? 320 : 240; }
    int StageH() const { return ScrH() - 56; }

    void TriggerWifiScan();
    bool IsWifiScanning() const { return wifi_scanning_.load(std::memory_order_relaxed); }
    std::vector<ScannedWifiAp> GetScannedWifiAps() const;
    void ConnectWifiNetwork(const std::string& ssid, const std::string& password);
    void DisconnectWifi();
    void StartWifiConfigAp();

    bool GetSdStorageBytes(uint64_t* out_total, uint64_t* out_free) const;
    bool CheckSdHealth(std::string* out_report = nullptr);
    void ResetUiSettingsToDefaults();
    void NotifyStageUpdated();

    void SetTouchAxisConfig(bool swap_xy, bool invert_x, bool invert_y);

    // System Events & Notifications
    void PostNotification(NotifLevel level, const std::string& title, const std::string& body);
    void ClearNotifications();
    void SetIpAddress(const std::string& ip);
    void SetSdMounted(bool mounted) { sd_mounted_.store(mounted, std::memory_order_relaxed); }
    bool IsSdMounted() const;
    void OnYoutubeStateChanged(bool active);

    // Navigation (Waze / Maps) & Phone Request Bridge
    void UpdateNavigationState(bool active, const std::string& dest, const std::string& turn,
                               const std::string& dist, const std::string& street,
                               const std::string& eta, const std::string& speed,
                               int speed_limit = 0, const std::string& warn_text = "",
                               const std::string& warn_dist = "", const std::string& rem_time = "",
                               const std::string& rem_dist = "");
    void SetNavigationTrafficExtras(int next_limit, const std::string& next_dist,
                                    const std::string& cam_dist, int sign_flags,
                                    int hud_mode = -1, int alert_snd = -1);
    uint8_t GetNavHudMode() const { return nav_hud_mode_; }
    bool IsNavAlertSoundEnabled() const { return nav_alert_sound_; }
    void SetNavigationIcon1Bit(const uint8_t* data, size_t len);
    void SetNavigationIconHex(const char* hex_str);
    void StopNavigation();
    NavState GetNavState() const;
    bool UpdateMapFrameFromFile(const std::string& file_path);
    void SetMapZoom(int zoom);
    int GetMapZoom() const { return map_zoom_; }
    void RequestPhoneNavigation(const std::string& dest);
    void RequestPhoneYoutube(const std::string& query_or_url);
    void TriggerYoutubeSearch(const std::string& query);
    void SelectYoutubeVideo(size_t index);
    void SetYoutubeSearchResults(const std::vector<OsYoutubeItem>& items, const std::string& query);
    void SetYoutubeThumb(size_t index, const uint16_t* rgb565_60x44);
    std::vector<OsYoutubeItem> GetYoutubeSearchResults() const;
    void SetGatewayHost(const std::string& host);
    std::string GetGatewayHost() const;
    bool IsYoutubeOsdVisible() const { return yt_osd_visible_.load(std::memory_order_acquire); }
    void ShowYoutubeOsd(bool show);
    void TriggerYoutubeSeek(int position_sec);
    void SetYoutubeDurationSec(int dur_sec) { yt_duration_sec_ = dur_sec > 0 ? dur_sec : 0; }
    uint32_t GetPhoneRequestSeq() const { return phone_req_seq_.load(std::memory_order_relaxed); }
    std::string GetLastPhoneNavRequest() const;
    std::string GetLastPhoneYtRequest() const;

    // State Inspection (for HTTP / BLE / WebSocket sync)
    OsAppId GetCurrentApp() const { return current_app_.load(std::memory_order_acquire); }
    const char* GetAppStateName(OsAppId app) const;
    const char* GetCurrentStateName() const { return GetAppStateName(GetCurrentApp()); }
    int GetWifiRssi() const { return last_rssi_.load(std::memory_order_relaxed); }

private:
    SmartOsManager();
    ~SmartOsManager() = default;

    // LVGL callbacks (run with LVGL lock held)
    static void LvglIndevReadCb(lv_indev_t* indev, lv_indev_data_t* data);
    static void OsPeriodicTimerCb(lv_timer_t* timer);
    static void AsyncDispatchCb(void* user_data);

    // Internal UI builders (must hold LVGL lock)
    void LoadOsSettings();
    void SaveOsSettings();
    void ApplyPendingCommandsInternal();
    void RebuildShellColorsInternal();
    void RebuildStageInternal();
    void RebuildOverlayInternal();
    void UpdateStatusBarInternal();
    void CheckSystemHealthInternal();

    void BuildStatusBarInternal(lv_obj_t* root);
    void BuildNavBarInternal(lv_obj_t* root);
    void BuildHomeViewInternal(lv_obj_t* parent);
    void BuildMusicQuickViewInternal(lv_obj_t* parent);
    void BuildYoutubeAppViewInternal(lv_obj_t* parent);
    void BuildSettingsSummaryViewInternal(lv_obj_t* parent);
    void BuildSettingsWifiViewInternal(lv_obj_t* parent);
    void BuildSettingsDisplayViewInternal(lv_obj_t* parent);
    void BuildSettingsWallpaperViewInternal(lv_obj_t* parent);
    void BuildSettingsStorageViewInternal(lv_obj_t* parent);
    void BuildSettingsSysInfoViewInternal(lv_obj_t* parent);
    void BuildNavigationPlaceholderViewInternal(lv_obj_t* parent);
    void BuildScreenSaverViewInternal();
    void DestroyScreenSaverViewInternal();

    void BuildAppDrawerInternal();
    void PopulateDrawerListInternal();
    void BuildRecentAppsInternal();
    void BuildQuickSettingsInternal();

    void TouchRecentApp(OsAppId app, int sub_page);
    void ReleaseAppResources(OsAppId app);
    void ScheduleAsyncDispatch();

    // Theme palette helpers (Light Glassmorphism default)
    uint32_t BgHex() const { return dark_mode_.load() ? 0x141220 : 0xF7F5FC; }
    uint32_t CardHex() const { return dark_mode_.load() ? 0x1E1B2E : 0xFFFFFF; }
    uint32_t CardAltHex() const { return dark_mode_.load() ? 0x28243D : 0xF2EFFA; }
    uint32_t BorderHex() const { return dark_mode_.load() ? 0x3B3459 : 0xDED8F2; }
    uint32_t TextPrimaryHex() const { return dark_mode_.load() ? 0xF7F5FC : 0x181826; }
    uint32_t TextSecondaryHex() const { return dark_mode_.load() ? 0xA9A3C2 : 0x64617A; }
    uint32_t AccentHex() const { return dark_mode_.load() ? 0x8B5CF6 : 0x6D28D9; }
    uint32_t SakugaPinkHex() const { return 0xEC4899; }
    uint32_t BarBgHex() const { return dark_mode_.load() ? 0x100E1A : 0xFFFFFF; }

    SesameFaceDisplay* display_ = nullptr;
    lv_indev_t* touch_indev_ = nullptr;
    lv_timer_t* os_timer_ = nullptr;
    SemaphoreHandle_t cmd_mutex_ = nullptr;

    std::atomic<bool> initialized_{false};
    std::atomic<OsAppId> current_app_{OsAppId::HOME};
    OsAppId app_before_screensaver_ = OsAppId::HOME;
    int sub_page_before_screensaver_ = 0;
    OsAppId app_before_youtube_ = OsAppId::HOME;
    int current_sub_page_ = 0;
    OsOverlay current_overlay_ = OsOverlay::NONE;
    bool qs_show_notifs_ = false;
    std::atomic<bool> exit_saver_stopped_{false};

    // Pending cross-thread UI actions
    enum PendingFlags : uint32_t {
        PENDING_NONE           = 0,
        PENDING_STAGE_REBUILD  = (1u << 0),
        PENDING_OVERLAY_UPDATE = (1u << 1),
        PENDING_THEME_UPDATE   = (1u << 2),
        PENDING_STATUS_UPDATE  = (1u << 3),
        PENDING_ENTER_SAVER    = (1u << 4),
        PENDING_EXIT_SAVER     = (1u << 5),
        PENDING_SAVER_TICK     = (1u << 6),
    };
    std::atomic<uint32_t> pending_flags_{0};
    std::atomic<bool> async_scheduled_{false};
    OsAppId desired_app_ = OsAppId::HOME;
    int desired_sub_page_ = 0;
    OsOverlay desired_overlay_ = OsOverlay::NONE;

    // Touch & Gesture state
    std::atomic<bool> pointer_pressed_{false};
    std::atomic<int16_t> pointer_x_{160};
    std::atomic<int16_t> pointer_y_{120};
    std::atomic<bool> suppress_lvgl_pointer_{false};
    std::atomic<uint32_t> last_touch_ms_{0};

    bool touch_was_down_ = false;
    uint32_t touch_down_ms_ = 0;
    int16_t touch_down_x_ = 0;
    int16_t touch_down_y_ = 0;
    int16_t touch_max_travel_ = 0;
    bool gesture_consumed_ = false;

    uint32_t last_tap_up_ms_ = 0;
    int16_t last_tap_x_ = -100;
    int16_t last_tap_y_ = -100;
    bool tap_pending_ = false;

    bool touch_swap_xy_ = true;
    bool touch_invert_x_ = false;
    bool touch_invert_y_ = true;

    // Persistent OS settings
    std::atomic<bool> dark_mode_{true};
    std::atomic<int> brightness_{95};
    std::atomic<int> volume_{85};
    std::atomic<bool> wifi_enabled_{true};
    std::atomic<bool> double_tap_enabled_{true};
    std::atomic<uint16_t> double_tap_window_ms_{400};
    std::atomic<uint32_t> screensaver_timeout_ms_{60000};
    std::atomic<bool> auto_screensaver_enabled_{true};
    std::atomic<bool> single_tap_exit_saver_{true};
    std::atomic<uint8_t> anim_speed_{1}; // 0=Fast, 1=Normal, 2=Smooth
    std::atomic<bool> transitions_enabled_{true};
    std::atomic<uint8_t> screen_rotation_{0}; // 0=0° Ngang, 1=90° Dọc, 2=180° Ngược, 3=270° Dọc

    // Settings UI transient state
    std::atomic<bool> wifi_scanning_{false};
    std::vector<ScannedWifiAp> scanned_aps_;
    std::string wifi_target_ssid_;
    lv_obj_t* settings_kb_ = nullptr;
    uint8_t storage_cat_tab_ = 0; // 0=GIF, 1=Wallpaper, 2=Music
    std::string sd_health_status_;
    std::string wp_preview_id_;
    uint16_t* wp_preview_buf_ = nullptr;
    lv_image_dsc_t wp_preview_dsc_{};
    bool reboot_confirm_armed_ = false;

    // System telemetry
    std::string ip_address_;
    std::atomic<int> last_rssi_{-100};
    std::atomic<bool> sd_mounted_{false};
    bool prev_wifi_connected_ = false;
    bool prev_sd_ok_ = true;
    bool low_ram_warned_ = false;
    std::string last_music_notif_song_;
    uint32_t tick_counter_ = 0;
    uint32_t next_notif_id_ = 1;

    // Recent Apps & Notifications (bounded size -> zero unbounded RAM growth)
    std::deque<RecentAppEntry> recent_apps_;
    std::deque<OsNotification> notifications_;

    // App Drawer filter & sort state
    DrawerSortMode drawer_sort_mode_ = DrawerSortMode::DEFAULT_ORDER;
    std::string drawer_search_query_;

    // Persistent LVGL Shell Widget Pointers
    lv_obj_t* os_root_ = nullptr;
    lv_obj_t* wallpaper_bg_img_ = nullptr;
    lv_obj_t* status_bar_ = nullptr;
    lv_obj_t* sb_time_lbl_ = nullptr;
    lv_obj_t* sb_notif_lbl_ = nullptr;
    lv_obj_t* sb_center_lbl_ = nullptr;
    lv_obj_t* sb_wifi_lbl_ = nullptr;
    lv_obj_t* sb_batt_icon_lbl_ = nullptr;
    lv_obj_t* sb_batt_pct_lbl_ = nullptr;

    lv_obj_t* stage_ = nullptr;
    lv_obj_t* nav_bar_ = nullptr;
    lv_obj_t* nav_btn_back_ = nullptr;
    lv_obj_t* nav_btn_home_ = nullptr;
    lv_obj_t* nav_btn_recent_ = nullptr;

    // Dynamic Home labels updated every second without rebuilding Home
    lv_obj_t* home_clock_lbl_ = nullptr;
    lv_obj_t* home_date_lbl_ = nullptr;
    lv_obj_t* home_net_lbl_ = nullptr;
    lv_obj_t* home_sub_lbl_ = nullptr;

    // Dynamic Music quick labels & cover buffer
    lv_obj_t* music_song_lbl_ = nullptr;
    lv_obj_t* music_sub_lbl_ = nullptr;
    lv_obj_t* music_time_lbl_ = nullptr;
    lv_obj_t* music_prog_bar_ = nullptr;
    uint16_t* music_cover_buf_ = nullptr;
    lv_image_dsc_t music_cover_dsc_{};
    std::string music_cover_song_;
    std::string music_search_query_;

    // Navigation & Phone request state
    NavState nav_state_{};
    int map_zoom_ = 15;
    uint8_t nav_hud_mode_ = 0;
    bool nav_alert_sound_ = true;
    bool overspeed_flash_phase_ = false;
    bool has_custom_map_frame_ = false;
    uint16_t* map_canvas_buf_ = nullptr;
    lv_image_dsc_t map_canvas_dsc_{};
    std::atomic<uint32_t> phone_req_seq_{0};
    std::string last_phone_nav_req_;
    std::string last_phone_yt_req_;
    std::atomic<bool> yt_searching_{false};
    std::atomic<bool> yt_osd_visible_{false};
    lv_obj_t* yt_osd_bar_ = nullptr;
    lv_obj_t* yt_osd_slider_ = nullptr;
    lv_obj_t* yt_osd_time_lbl_ = nullptr;
    uint32_t yt_osd_show_ms_ = 0;
    int yt_duration_sec_ = 0;
    int yt_position_sec_ = 0;
    uint32_t yt_last_sec_tick_ms_ = 0;
    std::string yt_search_query_;
    std::string yt_status_msg_;
    std::string yt_playing_id_;
    std::string gateway_host_;
    std::vector<OsYoutubeItem> yt_results_;
    static constexpr size_t kMaxYtResults = 8;
    static constexpr int kYtThumbW = 60;
    static constexpr int kYtThumbH = 44;
    uint16_t* yt_thumb_bufs_[kMaxYtResults] = {nullptr};
    lv_image_dsc_t yt_thumb_dscs_[kMaxYtResults] = {};
    bool yt_thumb_ready_[kMaxYtResults] = {false};

    // Dynamic Overlay container (only 1 active at a time)
    lv_obj_t* overlay_backdrop_ = nullptr;
    lv_obj_t* drawer_grid_ = nullptr;
    lv_obj_t* drawer_search_ta_ = nullptr;
    lv_obj_t* drawer_kb_ = nullptr;

    // Full-screen Screen Saver container (hides Status Bar & Nav Bar completely)
    lv_obj_t* screensaver_layer_ = nullptr;
    lv_obj_t* screensaver_img_ = nullptr;
};
