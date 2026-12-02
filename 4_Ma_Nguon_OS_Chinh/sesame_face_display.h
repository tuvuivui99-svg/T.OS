#pragma once

#include "display/lcd_display.h"
#include "display/lvgl_display/gif/lvgl_gif.h"
#include "display/lvgl_display/lvgl_image.h"
#include "display/lvgl_display/emoji_collection.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "assets.h"
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <memory>
#include <atomic>

enum RgbEffectMode {
    RGB_MODE_BREATHING = 0,    // Nhịp thở đồng bộ êm ái
    RGB_MODE_RAINBOW_WAVE = 1, // Sóng màu cầu vồng Neon Wave
    RGB_MODE_STROBE = 2,       // Chớp nháy đồng điệu EDM
    RGB_MODE_STATIC_CYAN = 3,  // Xanh Băng Cyber Neon
    RGB_MODE_STATIC_PURPLE = 4,// Tím Huyền Ảo Cyberpunk
    RGB_MODE_STATIC_ORANGE = 5,// Cam Hoàng Hôn Retro
    RGB_MODE_STATIC_GREEN = 6, // Xanh Matrix Công Nghệ
    RGB_MODE_OFF = 7,          // Tắt Đèn Viền RGB
    RGB_MODE_STATIC_CUSTOM = 8,// Màu tĩnh tùy chỉnh (Custom Color Picker/RGB/HEX)
    RGB_MODE_FADE = 9,         // Chuyển sắc mờ dần đa sắc (Fade)
    RGB_MODE_BLINK = 10,       // Chớp nháy theo nhịp điệu (Blink)
    RGB_MODE_CHASE = 11,       // Chạy đuổi quanh các thẻ giao diện (Chase)
    RGB_MODE_FIRE = 12,        // Ngọn lửa bập bùng ấm áp (Fire)
};

struct RgbFavoriteItem {
    std::string id;
    std::string name;
    std::string hex;
    uint8_t r = 0;
    uint8_t g = 245;
    uint8_t b = 255;
    RgbEffectMode mode = RGB_MODE_BREATHING;
    uint8_t brightness = 100;
    uint8_t speed = 5;
};

/**
 * @brief Giao diện Cyber Neon cho LCD 2.8" ESP32-S3
 * - Đồng hồ kim tròn (Analog Clock) với kim giờ, phút, giây, vạch số, giờ số 12:00 & thứ ngày
 * - Thẻ thời tiết thời gian thực Buôn Ma Thuột
 * - Thẻ Robot Biểu Cảm Hoạt Hình 74 GIF & Visualizer sóng âm
 * - Hỗ trợ Tiếng Việt có dấu đầy đủ
 */
class SesameFaceDisplay : public SpiLcdDisplay {
public:
    SesameFaceDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                      int width, int height, int offset_x, int offset_y,
                      bool mirror_x, bool mirror_y, bool swap_xy);
    virtual ~SesameFaceDisplay();

    virtual void SetupUI() override;
    void ShowYoutubeWaiting();
    bool IsYoutubePlaybackActive() const {
        return youtube_video_active_.load(std::memory_order_relaxed);
    }
    virtual void SetEmotion(const char* emotion) override;
    std::unique_ptr<LvglImage> DecodeYoutubeFrame(const uint8_t* jpeg_data, size_t jpeg_len);
    bool ShowYoutubeFrame(std::unique_ptr<LvglImage> frame);
    bool DecodeYoutubeFrameDirect(const uint8_t* jpeg_data, size_t jpeg_len, size_t target_buffer_idx);
    bool ShowYoutubeFrameDirect(size_t buffer_idx);
    void HideYoutubeOverlay();
    virtual void SetStatus(const char* status) override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void ShowNotification(const char* notification, int duration_ms = 3000) override;
    virtual void ShowNotification(const std::string& notification, int duration_ms = 3000) override;
    virtual void ClearChatMessages() override;
    virtual void SetTheme(Theme* theme) override;
    virtual void UpdateStatusBar(bool update_all = false) override;
    virtual void SetEmojiCollection(std::shared_ptr<EmojiCollection> collection) override;

    // Tự động chuyển đổi biểu cảm trong thời gian chờ
    void SetAutoCycle(bool enable) {
        DisplayLockGuard display_lock(this);
        auto_cycle_ = enable;
        if (enable) {
            lock_single_emotion_ = false;
            CycleNextEmotionInternal();
        }
    }
    bool GetAutoCycle() const { return auto_cycle_; }
    void CycleNextEmotion();

    // Quản lý Combo biểu cảm tùy chọn & Khóa giữ 1 biểu cảm chạy liên tục
    void SetComboPlaylist(const std::vector<std::string>& list) {
        DisplayLockGuard lock(this);
        combo_playlist_ = list;
        combo_idx_ = 0;
        lock_single_emotion_ = false;
        if (!combo_playlist_.empty()) {
            SetEmotionInternal(combo_playlist_[0].c_str());
        }
    }
    const std::vector<std::string>& GetComboPlaylist() const { return combo_playlist_; }
    void SetLockSingleEmotion(bool lock, const std::string& emo = "") {
        DisplayLockGuard display_lock(this);
        lock_single_emotion_ = lock;
        if (lock && !emo.empty()) {
            SetEmotionInternal(emo.c_str());
        }
    }
    bool IsLockedSingleEmotion() const { return lock_single_emotion_; }

    // Quản lý chế độ ánh sáng RGB đa năng
    void SetRgbMode(RgbEffectMode mode);
    RgbEffectMode GetRgbMode() const { return rgb_mode_; }
    void SetRgbEnabled(bool enabled);
    bool IsRgbEnabled() const { return rgb_enabled_; }
    void SetRgbCustomColor(uint8_t r, uint8_t g, uint8_t b);
    void GetRgbCustomColor(uint8_t& r, uint8_t& g, uint8_t& b) const { r = rgb_r_; g = rgb_g_; b = rgb_b_; }
    std::string GetRgbHexColor() const;
    void SetRgbHexColor(const std::string& hex);
    void SetRgbBrightness(uint8_t brightness);
    uint8_t GetRgbBrightness() const { return rgb_brightness_; }
    void SetRgbSpeed(uint8_t speed);
    uint8_t GetRgbSpeed() const { return rgb_speed_; }

    // Quản lý danh sách Yêu thích (Favorites)
    const std::vector<RgbFavoriteItem>& GetRgbFavorites() const { return rgb_favorites_; }
    void AddRgbFavorite(const std::string& name, const std::string& hex, RgbEffectMode mode, uint8_t brightness, uint8_t speed);
    void DeleteRgbFavorite(const std::string& id);
    void ApplyRgbFavorite(const std::string& id);

    // Lưu & Tải Cấu hình NVS
    void SaveRgbSettings();
    void LoadRgbSettings();

    // Cập nhật dữ liệu thời tiết
    void SetWeatherData(int temp_c, int humidity, const char* condition, const char* icon);
    // Cập nhật địa chỉ IP hiển thị trên thanh header
    void SetIpAddress(const std::string& ip);
    // Nhận thông báo hệ thống / điện thoại (hiển thị trên thanh trạng thái dưới)
    void SetNotification(const std::string& app, const std::string& text);

    // Smart Device OS integration helpers
    static std::string SanitizeText(const std::string& input);
    lv_display_t* GetLvDisplay() const { return display_; }
    const lv_font_t* GetTextFont() const;
    const lv_font_t* GetIconFont() const;
    const lv_font_t* GetLargeIconFont() const;
    lv_obj_t* GetYoutubeOverlay() const { return youtube_overlay_; }
    void SetRobotFaceVisible(bool visible);
    bool IsRobotFaceVisible() const { return robot_face_visible_; }
    void SetFullScreenGifMode(bool enable, lv_obj_t* host_layer);
    const LvglImage* GetGifImageInternal(const std::string& name) { return GetGifImage(name); }

private:
    // These helpers require the LVGL display lock to already be held.
    void CycleNextEmotionInternal();
    void SetEmotionInternal(const char* emotion);
    void UpdateFaceFrame();
    void UpdatePeriodicStats();
    void UpdateClockHands(int hour, int min, int sec);
    void UpdateRgbBorders();
    void ApplyFont();
    const LvglImage* GetGifImage(const std::string& name);

    // ---- Robot Face Mini (Visor) & GIF Controller ----
    lv_obj_t* robot_face_root_ = nullptr;
    lv_obj_t* screensaver_face_img_ = nullptr;
    bool robot_face_visible_ = false;
    bool fullscreen_gif_mode_ = false;
    lv_obj_t* face_img_  = nullptr;
    lv_obj_t* face_visor_ = nullptr;
    lv_obj_t* emotion_label_ = nullptr;
    lv_obj_t* youtube_overlay_ = nullptr;
    lv_obj_t* youtube_image_ = nullptr;
    lv_obj_t* youtube_waiting_label_ = nullptr;
    std::unique_ptr<LvglImage> youtube_frame_;
    std::atomic<bool> youtube_video_active_{false};
    std::atomic<bool> youtube_waiting_hidden_{false};
    std::shared_ptr<EmojiCollection> emoji_collection_ = nullptr;
    std::unique_ptr<LvglGif> gif_controller_ = nullptr;

    // ---- ZONE TOP: Neon Header Bar (320 x 22) ----
    lv_obj_t* neon_header_   = nullptr;
    lv_obj_t* header_status_dot_ = nullptr;
    lv_obj_t* header_title_  = nullptr;
    lv_obj_t* header_ip_     = nullptr;
    lv_obj_t* header_wifi_   = nullptr;
    lv_obj_t* header_batt_   = nullptr;

    // ---- ZONE MID: Container chính (320 x 150) ----
    lv_obj_t* mid_container_ = nullptr;

    // TRÁI: Đồng hồ Kim tròn (148 x 148)
    lv_obj_t* clock_card_       = nullptr;
    lv_obj_t* dial_circle_      = nullptr;
    lv_obj_t* hour_hand_line_   = nullptr;
    lv_obj_t* min_hand_line_    = nullptr;
    lv_obj_t* sec_hand_line_    = nullptr;
    lv_obj_t* center_cap_       = nullptr;
    lv_point_precise_t hour_pts_[2] = {{0, 0}, {0, 0}};
    lv_point_precise_t min_pts_[2]  = {{0, 0}, {0, 0}};
    lv_point_precise_t sec_pts_[2]  = {{0, 0}, {0, 0}};
    lv_obj_t* clock_time_label_ = nullptr;
    lv_obj_t* clock_digital_time_label_ = nullptr;
    lv_obj_t* clock_date_label_ = nullptr;
    lv_obj_t* sub_clock_box_ = nullptr;

    // PHẢI: Cột widget (160 x 148)
    lv_obj_t* right_col_     = nullptr;

    // Widget 1: Card Thời tiết (160 x 70)
    lv_obj_t* weather_card_  = nullptr;
    lv_obj_t* weather_icon_  = nullptr;
    lv_obj_t* weather_temp_  = nullptr;
    lv_obj_t* weather_hum_   = nullptr;
    lv_obj_t* weather_city_  = nullptr;
    lv_obj_t* weather_cond_  = nullptr;


    // Widget 2: Card Robot Face & AI Status (160 x 74)
    lv_obj_t* ai_card_       = nullptr;
    lv_obj_t* custom_status_label_ = nullptr;

    // ---- ZONE BOTTOM: Hộp thông báo điện thoại & Trò chuyện (316 x 58) ----
    lv_obj_t* notif_card_       = nullptr;
    lv_obj_t* notif_badge_      = nullptr;
    lv_obj_t* notif_msg_label_  = nullptr;

    // ---- Dữ liệu trạng thái ----
    std::string current_emotion_ = "0";

    // Thời tiết
    int         weather_temp_val_  = 28;
    int         weather_hum_val_   = 72;
    std::string weather_cond_str_  = "Mây rải rác";
    std::string weather_icon_str_  = "🌤";
    std::string ip_address_str_    = "Đang kết nối WiFi...";

    // Thông báo từ điện thoại
    std::string notif_app_str_     = "ANH TÚ";
    std::string notif_text_str_    = "Sẵn sàng nhận lệnh giọng nói & thông báo từ điện thoại...";
    uint32_t    notif_show_ticks_  = 0;
    bool        has_new_notif_     = false;


    // Animation timer
    lv_timer_t* anim_timer_ = nullptr;
    std::atomic<uint32_t> anim_tick_{0};
    bool     mouth_open_     = false;
    int      blink_step_     = -1;
    uint32_t next_blink_tick_= 30;

    // Tự động chuyển đổi biểu cảm
    bool     auto_cycle_       = true;
    int      current_cycle_idx_ = 0;
    uint32_t last_cycle_tick_  = 0;
    std::vector<std::string> combo_playlist_;
    size_t   combo_idx_        = 0;
    bool     lock_single_emotion_ = false;
    RgbEffectMode rgb_mode_ = RGB_MODE_BREATHING;
    bool rgb_enabled_ = true;
    uint8_t rgb_r_ = 0;
    uint8_t rgb_g_ = 245;
    uint8_t rgb_b_ = 255;
    uint8_t rgb_brightness_ = 100; // 0 - 100%
    uint8_t rgb_speed_ = 5;        // 1 - 10
    std::vector<RgbFavoriteItem> rgb_favorites_;

    static void LvglTickTask(lv_timer_t* timer);

    // YouTube 0-alloc Persistent Ping-Pong Framebuffers in PSRAM
    uint8_t* yt_frame_buffers_[2] = {nullptr, nullptr};
    lv_image_dsc_t yt_image_dsc_[2] = {};
};

