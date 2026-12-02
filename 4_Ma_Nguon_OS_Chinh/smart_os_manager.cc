#include "smart_os_manager.h"

#include "application.h"
#include "assets/lang_config.h"
#include "backlight.h"
#include "ble_companion_service.h"
#include "board.h"
#include "companion_service.h"
#include "gif_manager.h"
#include "jpeg_to_image.h"
#include "music_player.h"
#include "resource_manager.h"
#include "sesame_face_display.h"
#include "settings.h"
#include "wallpaper_manager.h"
#include "wifi_board.h"

#include <cJSON.h>
#include <dirent.h>
#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <esp_wifi.h>
#include <lwip/sockets.h>
#include <material_symbols.h>
#include <ssid_manager.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#define TAG "SmartOsManager"

LV_FONT_DECLARE(os_clock_font_36);

namespace {

struct AppDescriptor {
    OsAppId app_id;
    int sub_page;
    const char* title;
    const char* icon_utf8;
    uint32_t badge_hex;
};

static const AppDescriptor kDrawerApps[] = {
    {OsAppId::MUSIC,      0, "Nhạc SD",   MATERIAL_SYMBOLS_MUSIC_NOTE, 0x6D28D9},
    {OsAppId::YOUTUBE,    0, "YouTube",   MATERIAL_SYMBOLS_PLAY_ARROW, 0xEC4899},
    {OsAppId::SETTINGS,   4, "Tệp SD",    MATERIAL_SYMBOLS_SD_CARD,    0x7C3AED},
    {OsAppId::SETTINGS,   0, "Cài đặt",   MATERIAL_SYMBOLS_SETTINGS,   0x6D28D9},
    {OsAppId::SCREENSAVER,0, "GIF Chờ",   MATERIAL_SYMBOLS_IMAGE,      0x8B5CF6},
    {OsAppId::ROBOT_FACE, 0, "Robot AI",  MATERIAL_SYMBOLS_ROBOT_2,    0xDB2777},
    {OsAppId::SETTINGS,   5, "Hệ thống",  MATERIAL_SYMBOLS_MEMORY,     0x64617A},
};

static constexpr size_t kDrawerAppCount = sizeof(kDrawerApps) / sizeof(kDrawerApps[0]);
static constexpr size_t kMaxRecentApps = 6;
static constexpr size_t kMaxNotifications = 16;

static std::string ToLowerAscii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c < 0x80) {
            out.push_back(static_cast<char>(std::tolower(c)));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

static uint32_t PackActionArg(OsAppId app, int sub_page) {
    return (static_cast<uint32_t>(app) & 0xFFu) | ((static_cast<uint32_t>(sub_page) & 0xFFu) << 8);
}

static void UnpackActionArg(void* user_data, OsAppId& app, int& sub_page) {
    uintptr_t v = reinterpret_cast<uintptr_t>(user_data);
    app = static_cast<OsAppId>(v & 0xFFu);
    sub_page = static_cast<int>((v >> 8) & 0xFFu);
}

static std::string QueryCurrentIp() {
    std::string ip = WifiManager::GetInstance().GetIpAddress();
    if (!ip.empty() && ip != "0.0.0.0") {
        return ip;
    }
    for (esp_netif_t* netif = esp_netif_next_unsafe(nullptr); netif != nullptr;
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

static const char* const kKbMapLower[] = {
    "q",   "w",     "e",   "r",  "t", "y", "u", "i", "o",  "p", "\n",
    "a",   "s",     "d",   "f",  "g", "h", "j", "k", "l",  "\n",
    "ABC", "z",     "x",   "c",  "v", "b", "n", "m", "<-", "\n",
    "123", "Space", "Xoa", "OK", ""};

static const char* const kKbMapUpper[] = {
    "Q",   "W",     "E",   "R",  "T", "Y", "U", "I", "O",  "P", "\n",
    "A",   "S",     "D",   "F",  "G", "H", "J", "K", "L",  "\n",
    "abc", "Z",     "X",   "C",  "V", "B", "N", "M", "<-", "\n",
    "123", "Space", "Xoa", "OK", ""};

static const char* const kKbMapNum[] = {
    "1",   "2",     "3",   "4",  "5", "6", "7", "8", "9",  "0", "\n",
    "-",   "/",     ":",   ".",  "?", "=", "&", "_", "@",  "\n",
    "abc", "!",     "#",   "$",  "%", "+", "*", "(", "<-", "\n",
    "ABC", "Space", "Xoa", "OK", ""};

struct TouchKbCtx {
    lv_obj_t* ta = nullptr;
    lv_obj_t** slot = nullptr;
    lv_obj_t* btnm = nullptr;
};

static void DestroyTouchKbAsync(void* ptr) {
    auto* ctx = static_cast<TouchKbCtx*>(ptr);
    if (ctx == nullptr) {
        return;
    }
    if (ctx->slot != nullptr && *ctx->slot == ctx->btnm) {
        *ctx->slot = nullptr;
    }
    if (ctx->btnm != nullptr && lv_obj_is_valid(ctx->btnm)) {
        lv_obj_delete(ctx->btnm);
    }
    delete ctx;
}

static lv_obj_t* CreateCompactTouchKeyboard(lv_obj_t* parent, lv_obj_t* target_ta, bool dark,
                                            lv_obj_t** slot_ptr) {
    lv_obj_t* btnm = lv_buttonmatrix_create(parent);
    lv_buttonmatrix_set_map(btnm, kKbMapLower);
    lv_obj_set_size(btnm, 308, 102);
    lv_obj_align(btnm, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_radius(btnm, 8, 0);
    lv_obj_set_style_bg_color(btnm, lv_color_hex(dark ? 0x141220 : 0xF2EFFA), 0);
    lv_obj_set_style_border_width(btnm, 1, 0);
    lv_obj_set_style_border_color(btnm, lv_color_hex(dark ? 0x3B3459 : 0xDED8F2), 0);
    lv_obj_set_style_pad_all(btnm, 3, 0);
    lv_obj_set_style_pad_row(btnm, 3, 0);
    lv_obj_set_style_pad_column(btnm, 2, 0);
    lv_obj_set_style_bg_color(btnm, lv_color_hex(dark ? 0x1E1B2E : 0xFFFFFF), LV_PART_ITEMS);
    lv_obj_set_style_text_color(btnm, lv_color_hex(dark ? 0xF7F5FC : 0x181826), LV_PART_ITEMS);
    lv_obj_set_style_radius(btnm, 5, LV_PART_ITEMS);

    auto* ctx = new TouchKbCtx{target_ta, slot_ptr, btnm};
    lv_obj_add_event_cb(
        btnm,
        [](lv_event_t* e) {
            auto* c = static_cast<TouchKbCtx*>(lv_event_get_user_data(e));
            if (c == nullptr) {
                return;
            }
            lv_event_code_t code = lv_event_get_code(e);
            if (code == LV_EVENT_DELETE) {
                if (c->slot != nullptr && *c->slot == c->btnm) {
                    *c->slot = nullptr;
                }
                c->btnm = nullptr;
                delete c;
                return;
            }
            if (code != LV_EVENT_VALUE_CHANGED || c->ta == nullptr || !lv_obj_is_valid(c->ta)) {
                return;
            }
            uint32_t id = lv_buttonmatrix_get_selected_button(c->btnm);
            const char* txt = lv_buttonmatrix_get_button_text(c->btnm, id);
            if (txt == nullptr || txt[0] == '\0') {
                return;
            }
            if (strcmp(txt, "ABC") == 0) {
                lv_buttonmatrix_set_map(c->btnm, kKbMapUpper);
            } else if (strcmp(txt, "abc") == 0) {
                lv_buttonmatrix_set_map(c->btnm, kKbMapLower);
            } else if (strcmp(txt, "123") == 0) {
                lv_buttonmatrix_set_map(c->btnm, kKbMapNum);
            } else if (strcmp(txt, "<-") == 0) {
                lv_textarea_delete_char(c->ta);
            } else if (strcmp(txt, "Xoa") == 0) {
                lv_textarea_set_text(c->ta, "");
            } else if (strcmp(txt, "Space") == 0) {
                lv_textarea_add_char(c->ta, ' ');
            } else if (strcmp(txt, "OK") == 0) {
                lv_obj_remove_event_cb_with_user_data(c->btnm, nullptr, c);
                lv_async_call(&DestroyTouchKbAsync, c);
            } else {
                lv_textarea_add_text(c->ta, txt);
            }
        },
        LV_EVENT_ALL, ctx);

    return btnm;
}

}  // namespace

SmartOsManager& SmartOsManager::GetInstance() {
    static SmartOsManager instance;
    return instance;
}

SmartOsManager::SmartOsManager() {
    cmd_mutex_ = xSemaphoreCreateMutex();
}

const char* SmartOsManager::GetAppStateName(OsAppId app) const {
    switch (app) {
        case OsAppId::HOME:        return "HOME";
        case OsAppId::SCREENSAVER: return "SCREENSAVER";
        case OsAppId::YOUTUBE:     return "YOUTUBE";
        case OsAppId::MUSIC:       return "MUSIC";
        case OsAppId::SETTINGS:    return "SETTINGS";
        case OsAppId::NAVIGATION:  return "NAVIGATION";
        case OsAppId::ROBOT_FACE:  return "ROBOT_FACE";
        default:                   return "HOME";
    }
}

void SmartOsManager::LoadOsSettings() {
    Settings s("os_cfg", false);
    dark_mode_.store(s.GetBool("dark", false), std::memory_order_relaxed);
    brightness_.store(std::clamp(static_cast<int>(s.GetInt("bri", 95)), 5, 100), std::memory_order_relaxed);
    volume_.store(std::clamp(static_cast<int>(s.GetInt("vol", 85)), 0, 100), std::memory_order_relaxed);
    double_tap_enabled_.store(s.GetBool("dtap", true), std::memory_order_relaxed);
    double_tap_window_ms_.store(
        static_cast<uint16_t>(std::clamp(static_cast<int>(s.GetInt("dtap_ms", 400)), 200, 800)),
        std::memory_order_relaxed);
    screensaver_timeout_ms_.store(
        static_cast<uint32_t>(std::clamp(static_cast<int>(s.GetInt("ss_sec", 60)), 5, 3600)) * 1000u,
        std::memory_order_relaxed);
    auto_screensaver_enabled_.store(s.GetBool("ss_auto", true), std::memory_order_relaxed);
    single_tap_exit_saver_.store(s.GetBool("ss_stex", true), std::memory_order_relaxed);
    anim_speed_.store(static_cast<uint8_t>(std::clamp<int>(s.GetInt("anim_spd", 1), 0, 2)),
                      std::memory_order_relaxed);
    transitions_enabled_.store(s.GetBool("trans_en", true), std::memory_order_relaxed);
    screen_rotation_.store(static_cast<uint8_t>(std::clamp<int>(s.GetInt("rot", 0), 0, 3)),
                           std::memory_order_relaxed);
    touch_swap_xy_ = s.GetBool("tswap", true);
    touch_invert_x_ = s.GetBool("tinvx", false);
    touch_invert_y_ = s.GetBool("tinvy", true);
}

void SmartOsManager::SaveOsSettings() {
    Application::GetInstance().Schedule([this]() {
        Settings s("os_cfg", true);
        s.SetBool("dark", dark_mode_.load(std::memory_order_relaxed));
        s.SetInt("bri", brightness_.load(std::memory_order_relaxed));
        s.SetInt("vol", volume_.load(std::memory_order_relaxed));
        s.SetBool("dtap", double_tap_enabled_.load(std::memory_order_relaxed));
        s.SetInt("dtap_ms", double_tap_window_ms_.load(std::memory_order_relaxed));
        s.SetInt("ss_sec", static_cast<int>(screensaver_timeout_ms_.load(std::memory_order_relaxed) / 1000u));
        s.SetBool("ss_auto", auto_screensaver_enabled_.load(std::memory_order_relaxed));
        s.SetBool("ss_stex", single_tap_exit_saver_.load(std::memory_order_relaxed));
        s.SetInt("anim_spd", anim_speed_.load(std::memory_order_relaxed));
        s.SetBool("trans_en", transitions_enabled_.load(std::memory_order_relaxed));
        s.SetInt("rot", screen_rotation_.load(std::memory_order_relaxed));
        s.SetBool("tswap", touch_swap_xy_);
        s.SetBool("tinvx", touch_invert_x_);
        s.SetBool("tinvy", touch_invert_y_);
    });
}

void SmartOsManager::Init(SesameFaceDisplay* display) {
    if (display == nullptr || initialized_.load(std::memory_order_acquire)) {
        return;
    }
    display_ = display;
    LoadOsSettings();

    last_touch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL), std::memory_order_relaxed);

    // Apply saved hardware brightness & volume
    if (auto* bl = Board::GetInstance().GetBacklight()) {
        bl->SetBrightness(brightness_.load(std::memory_order_relaxed));
    }
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->SetOutputVolume(volume_.load(std::memory_order_relaxed));
    }

    // Build OS Shell under LVGL lock
    lvgl_port_lock(0);

    if (lv_display_t* lv_disp = display_->GetLvDisplay()) {
        lv_display_set_rotation(lv_disp, static_cast<lv_display_rotation_t>(screen_rotation_.load(std::memory_order_relaxed) & 3u));
    }

    GifManager::GetInstance().Init(display);
    WallpaperManager::GetInstance().Init();

    const int sw = ScrW();
    const int sh = ScrH();
    lv_obj_t* scr = lv_screen_active();
    os_root_ = lv_obj_create(scr);
    lv_obj_set_size(os_root_, sw, sh);
    lv_obj_set_pos(os_root_, 0, 0);
    lv_obj_set_style_bg_color(os_root_, lv_color_hex(BgHex()), 0);
    lv_obj_set_style_bg_opa(os_root_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(os_root_, 0, 0);
    lv_obj_set_style_radius(os_root_, 0, 0);
    lv_obj_set_style_pad_all(os_root_, 0, 0);
    lv_obj_clear_flag(os_root_, LV_OBJ_FLAG_SCROLLABLE);
    if (const lv_font_t* tf = display_->GetTextFont()) {
        lv_obj_set_style_text_font(os_root_, tf, 0);
    }

    // Persistent background image layer for Custom Wallpapers
    wallpaper_bg_img_ = lv_image_create(os_root_);
    lv_obj_set_size(wallpaper_bg_img_, 320, 240);
    lv_obj_set_pos(wallpaper_bg_img_, 0, 0);
    lv_obj_add_flag(wallpaper_bg_img_, LV_OBJ_FLAG_HIDDEN);

    // Main app stage (between Status Bar y=0..21 and Nav Bar)
    stage_ = lv_obj_create(os_root_);
    lv_obj_set_size(stage_, sw, StageH());
    lv_obj_set_pos(stage_, 0, 22);
    lv_obj_set_style_bg_opa(stage_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(stage_, 0, 0);
    lv_obj_set_style_radius(stage_, 0, 0);
    lv_obj_set_style_pad_all(stage_, 0, 0);
    lv_obj_clear_flag(stage_, LV_OBJ_FLAG_SCROLLABLE);

    BuildStatusBarInternal(os_root_);
    BuildNavBarInternal(os_root_);

    // Register LVGL Touch Pointer Input Device
    if (lv_display_t* lv_disp = display_->GetLvDisplay()) {
        touch_indev_ = lv_indev_create();
        lv_indev_set_type(touch_indev_, LV_INDEV_TYPE_POINTER);
        lv_indev_set_disp(touch_indev_, lv_disp);
        lv_indev_set_read_cb(touch_indev_, &SmartOsManager::LvglIndevReadCb);
        lv_indev_set_user_data(touch_indev_, this);
    }

    // Default boot state: Smart Device OS HOME screen (Robot Face GIF paused to save CPU/RAM)
    current_app_.store(OsAppId::HOME, std::memory_order_release);
    desired_app_ = OsAppId::HOME;
    display_->SetRobotFaceVisible(false);
    RebuildStageInternal();
    UpdateStatusBarInternal();

    // Ensure YouTube overlay stays above OS shell whenever activated
    if (lv_obj_t* yt = display_->GetYoutubeOverlay()) {
        lv_obj_move_foreground(yt);
    }

    os_timer_ = lv_timer_create(&SmartOsManager::OsPeriodicTimerCb, 250, this);

    lvgl_port_unlock();

    PostNotification(NotifLevel::INFO, "Smart OS sẵn sàng",
                     "Vuốt lên mở Kho ứng dụng, vuốt từ mép trên mở Cài đặt nhanh.");

    initialized_.store(true, std::memory_order_release);
    ESP_LOGI(TAG, "SmartOsManager initialized (theme=%s, bri=%d%%, vol=%d%%)",
             dark_mode_.load() ? "dark" : "light", brightness_.load(), volume_.load());
}

void SmartOsManager::RefreshTextFontInternal() {
    if (os_root_ != nullptr && display_ != nullptr) {
        if (const lv_font_t* tf = display_->GetTextFont()) {
            lv_obj_set_style_text_font(os_root_, tf, 0);
        }
    }
}

void SmartOsManager::ScheduleAsyncDispatch() {
    if (!initialized_.load(std::memory_order_acquire)) {
        return;
    }
    bool expected = false;
    if (async_scheduled_.compare_exchange_strong(expected, true)) {
        if (lvgl_port_lock(20)) {
            lv_async_call(&SmartOsManager::AsyncDispatchCb, this);
            lvgl_port_unlock();
        } else {
            // Fallback: OsPeriodicTimerCb (250ms) will pick up pending_flags_ automatically
            async_scheduled_.store(false, std::memory_order_release);
        }
    }
}

void SmartOsManager::AsyncDispatchCb(void* user_data) {
    auto* self = static_cast<SmartOsManager*>(user_data);
    if (self == nullptr) {
        return;
    }
    self->async_scheduled_.store(false, std::memory_order_release);
    self->ApplyPendingCommandsInternal();
}

void SmartOsManager::OsPeriodicTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<SmartOsManager*>(lv_timer_get_user_data(timer));
    if (self == nullptr) {
        return;
    }
    self->ApplyPendingCommandsInternal();

    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    if (self->current_app_.load(std::memory_order_acquire) == OsAppId::SCREENSAVER) {
        GifManager::GetInstance().TickInternal(now_ms);
    }

    self->tick_counter_++;
    // Every 500ms: sub-second Auto Screen Saver idle check + Music progress & time update
    if ((self->tick_counter_ & 0x01u) == 0) {
        if (self->current_app_.load(std::memory_order_acquire) == OsAppId::MUSIC) {
            auto& mp = MusicPlayer::GetInstance();
            if (self->music_prog_bar_ != nullptr && lv_obj_is_valid(self->music_prog_bar_)) {
                lv_bar_set_value(self->music_prog_bar_, mp.GetProgressPermille(), LV_ANIM_OFF);
            }
            if (self->music_time_lbl_ != nullptr && lv_obj_is_valid(self->music_time_lbl_)) {
                int el = mp.GetElapsedSec();
                int tot = mp.GetTotalDurationSec();
                char tbuf[32];
                snprintf(tbuf, sizeof(tbuf), "%d:%02d / %d:%02d", el / 60, el % 60, tot / 60, tot % 60);
                lv_label_set_text(self->music_time_lbl_, tbuf);
            }
        }
        if (self->auto_screensaver_enabled_.load(std::memory_order_relaxed) &&
            self->current_app_.load(std::memory_order_acquire) != OsAppId::SCREENSAVER &&
            !(self->display_ != nullptr && self->display_->IsYoutubePlaybackActive())) {
            uint32_t idle_ms = now_ms - self->last_touch_ms_.load(std::memory_order_relaxed);
            if (idle_ms >= self->screensaver_timeout_ms_.load(std::memory_order_relaxed)) {
                self->StartScreenSaver();
            }
        }
    }
    // Every 1 second (4 x 250ms): refresh clock, WiFi, battery
    if ((self->tick_counter_ & 0x03u) == 0) {
        if (!(self->display_ != nullptr && self->display_->IsYoutubePlaybackActive())) {
            self->UpdateStatusBarInternal();
        }
    }
    // Every 2 seconds (8 x 250ms): check WiFi / SD / RAM / Music notifications
    if ((self->tick_counter_ & 0x07u) == 0) {
        if (!(self->display_ != nullptr && self->display_->IsYoutubePlaybackActive())) {
            self->CheckSystemHealthInternal();
        }
    }
}

void SmartOsManager::LvglIndevReadCb(lv_indev_t* indev, lv_indev_data_t* data) {
    auto* self = static_cast<SmartOsManager*>(lv_indev_get_user_data(indev));
    if (self == nullptr) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    data->point.x = self->pointer_x_.load(std::memory_order_relaxed);
    data->point.y = self->pointer_y_.load(std::memory_order_relaxed);
    bool pressed = self->pointer_pressed_.load(std::memory_order_relaxed);
    if (self->suppress_lvgl_pointer_.load(std::memory_order_relaxed)) {
        pressed = false;
    }
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

void SmartOsManager::SetTouchAxisConfig(bool swap_xy, bool invert_x, bool invert_y) {
    touch_swap_xy_ = swap_xy;
    touch_invert_x_ = invert_x;
    touch_invert_y_ = invert_y;
    SaveOsSettings();
}

void SmartOsManager::ProcessRawTouch(bool pressed, uint16_t raw_x, uint16_t raw_y) {
    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);

    if (pressed) {
        int16_t lx = 0;
        int16_t ly = 0;
        if (touch_swap_xy_) {
            lx = static_cast<int16_t>(raw_y);
            ly = static_cast<int16_t>(raw_x);
            if (touch_invert_x_) lx = static_cast<int16_t>(319 - lx);
            if (touch_invert_y_) ly = static_cast<int16_t>(239 - ly);
        } else {
            lx = static_cast<int16_t>(raw_x);
            ly = static_cast<int16_t>(raw_y);
            if (touch_invert_x_) lx = static_cast<int16_t>(319 - lx);
            if (touch_invert_y_) ly = static_cast<int16_t>(239 - ly);
        }
        lx = std::clamp<int16_t>(lx, 0, 319);
        ly = std::clamp<int16_t>(ly, 0, 239);

        pointer_x_.store(lx, std::memory_order_relaxed);
        pointer_y_.store(ly, std::memory_order_relaxed);
        last_touch_ms_.store(now_ms, std::memory_order_relaxed);

        int16_t rx = lx, ry = ly;
        switch (screen_rotation_.load(std::memory_order_relaxed) & 3u) {
            case 1: rx = static_cast<int16_t>(239 - ly); ry = lx; break;
            case 2: rx = static_cast<int16_t>(319 - lx); ry = static_cast<int16_t>(239 - ly); break;
            case 3: rx = ly; ry = static_cast<int16_t>(319 - lx); break;
            default: break;
        }

        const bool yt_active = (display_ != nullptr && display_->IsYoutubePlaybackActive());
        const bool ss_active = (current_app_.load(std::memory_order_acquire) == OsAppId::SCREENSAVER);

        if (!touch_was_down_) {
            touch_was_down_ = true;
            touch_down_ms_ = now_ms;
            touch_down_x_ = rx;
            touch_down_y_ = ry;
            touch_max_travel_ = 0;
            gesture_consumed_ = false;

            if (yt_active || ss_active) {
                suppress_lvgl_pointer_.store(true, std::memory_order_relaxed);
            }
            ESP_LOGI(TAG, "Touch DOWN raw=(%u,%u) -> lcd=(%d,%d)", raw_x, raw_y, rx, ry);
        } else {
            int16_t dx = static_cast<int16_t>(rx - touch_down_x_);
            int16_t dy = static_cast<int16_t>(ry - touch_down_y_);
            int16_t dist = static_cast<int16_t>(std::abs(dx) + std::abs(dy));
            if (dist > touch_max_travel_) {
                touch_max_travel_ = dist;
            }

            // System Swipe Gestures (when not in YouTube video or Screen Saver)
            if (!yt_active && !ss_active && !gesture_consumed_) {
                // 1. Pull down from top edge (y <= 26) -> Open Quick Settings
                if (touch_down_y_ <= 26 && dy >= 30 && std::abs(dx) < 55) {
                    gesture_consumed_ = true;
                    suppress_lvgl_pointer_.store(true, std::memory_order_relaxed);
                    OpenQuickSettings(false);
                }
                // 2. Swipe up inside Quick Settings -> Close Quick Settings
                else if (current_overlay_ == OsOverlay::QUICK_SETTINGS && dy <= -34 && std::abs(dx) < 60) {
                    gesture_consumed_ = true;
                    suppress_lvgl_pointer_.store(true, std::memory_order_relaxed);
                    CloseOverlays();
                }
                // 3. Swipe up on Home Screen -> Open App Drawer
                else if (current_app_.load(std::memory_order_acquire) == OsAppId::HOME &&
                         current_overlay_ == OsOverlay::NONE &&
                         touch_down_y_ >= 45 && touch_down_y_ <= (ScrH() - 28) &&
                         dy <= -34 && std::abs(dx) < 55) {
                    gesture_consumed_ = true;
                    suppress_lvgl_pointer_.store(true, std::memory_order_relaxed);
                    OpenAppDrawer();
                }
            }
        }
        pointer_pressed_.store(true, std::memory_order_relaxed);
        return;
    }

    // Touch RELEASED
    pointer_pressed_.store(false, std::memory_order_relaxed);
    if (!touch_was_down_) {
        return;
    }
    touch_was_down_ = false;

    const uint32_t press_dur = now_ms - touch_down_ms_;
    const int16_t lx0 = pointer_x_.load(std::memory_order_relaxed);
    const int16_t ly0 = pointer_y_.load(std::memory_order_relaxed);
    int16_t up_x = lx0, up_y = ly0;
    switch (screen_rotation_.load(std::memory_order_relaxed) & 3u) {
        case 1: up_x = static_cast<int16_t>(239 - ly0); up_y = lx0; break;
        case 2: up_x = static_cast<int16_t>(319 - lx0); up_y = static_cast<int16_t>(239 - ly0); break;
        case 3: up_x = ly0; up_y = static_cast<int16_t>(319 - lx0); break;
        default: break;
    }
    const bool was_tap = (press_dur >= 25 && press_dur <= 500 && touch_max_travel_ <= 24);

    const bool yt_active = (display_ != nullptr && display_->IsYoutubePlaybackActive());
    const bool ss_active = (current_app_.load(std::memory_order_acquire) == OsAppId::SCREENSAVER);

    // 1. YouTube Active: Double tap within 400ms exits YouTube cleanly
    if (yt_active) {
        if (was_tap) {
            if (tap_pending_ && (now_ms - last_tap_up_ms_) <= 400) {
                tap_pending_ = false;
                ESP_LOGI(TAG, "Double tap -> Stop YouTube playback");
                CompanionService::GetInstance().StopYouTubePlayback();
            } else {
                tap_pending_ = true;
                last_tap_up_ms_ = now_ms;
                last_tap_x_ = up_x;
                last_tap_y_ = up_y;
            }
        }
        suppress_lvgl_pointer_.store(false, std::memory_order_relaxed);
        return;
    }

    // 2. Screen Saver Active: Single touch (default) or Double tap exits immediately without clicking underlying UI
    if (ss_active) {
        if (single_tap_exit_saver_.load(std::memory_order_relaxed)) {
            tap_pending_ = false;
            ExitScreenSaver(false);
        } else if (was_tap) {
            const uint16_t win_ms = double_tap_window_ms_.load(std::memory_order_relaxed);
            if (tap_pending_ && (now_ms - last_tap_up_ms_) <= win_ms) {
                tap_pending_ = false;
                ExitScreenSaver(false);
            } else {
                tap_pending_ = true;
                last_tap_up_ms_ = now_ms;
                last_tap_x_ = up_x;
                last_tap_y_ = up_y;
            }
        }
        suppress_lvgl_pointer_.store(false, std::memory_order_relaxed);
        return;
    }

    // 3. Double Tap on Home Header/Clock/Empty area -> Start Screen Saver immediately
    if (was_tap && !gesture_consumed_ && double_tap_enabled_.load(std::memory_order_relaxed) &&
        current_app_.load(std::memory_order_acquire) == OsAppId::HOME &&
        current_overlay_ == OsOverlay::NONE) {
        // Double tap zone: Hero clock/wallpaper area (y = 22..90) excluding right AI button (x > 262)
        const bool in_home_double_tap_zone = (up_y >= 22 && up_y <= 90 && up_x <= 258);
        if (in_home_double_tap_zone) {
            const uint16_t win_ms = double_tap_window_ms_.load(std::memory_order_relaxed);
            const int16_t tap_dist = static_cast<int16_t>(std::abs(up_x - last_tap_x_) + std::abs(up_y - last_tap_y_));
            if (tap_pending_ && (now_ms - last_tap_up_ms_) <= win_ms && tap_dist <= 32) {
                tap_pending_ = false;
                ESP_LOGI(TAG, "Double tap on Home (%ums) -> Start Screen Saver",
                         static_cast<unsigned>(now_ms - last_tap_up_ms_));
                StartScreenSaver();
                suppress_lvgl_pointer_.store(false, std::memory_order_relaxed);
                return;
            }
            tap_pending_ = true;
            last_tap_up_ms_ = now_ms;
            last_tap_x_ = up_x;
            last_tap_y_ = up_y;
        } else {
            tap_pending_ = false;
        }
    } else {
        tap_pending_ = false;
    }

    suppress_lvgl_pointer_.store(false, std::memory_order_relaxed);
}

void SmartOsManager::TouchRecentApp(OsAppId app, int sub_page) {
    if (app == OsAppId::HOME || app == OsAppId::SCREENSAVER) {
        return;
    }
    const uint32_t up_sec = static_cast<uint32_t>(esp_timer_get_time() / 1000000ULL);
    for (auto it = recent_apps_.begin(); it != recent_apps_.end(); ++it) {
        if (it->app == app) {
            recent_apps_.erase(it);
            break;
        }
    }
    recent_apps_.push_front(RecentAppEntry{app, sub_page, up_sec});
    while (recent_apps_.size() > kMaxRecentApps) {
        recent_apps_.pop_back();
    }
}

void SmartOsManager::ReleaseAppResources(OsAppId app) {
    switch (app) {
        case OsAppId::MUSIC:
            if (MusicPlayer::GetInstance().IsPlaying()) {
                MusicPlayer::GetInstance().Stop();
            }
            MusicPlayer::GetInstance().InvalidateCache();
            if (music_cover_buf_ != nullptr) {
                heap_caps_free(music_cover_buf_);
                music_cover_buf_ = nullptr;
            }
            music_cover_song_.clear();
            break;
        case OsAppId::YOUTUBE:
            CompanionService::GetInstance().StopYouTubePlayback();
            for (size_t i = 0; i < kMaxYtResults; ++i) {
                if (yt_thumb_bufs_[i] != nullptr) {
                    heap_caps_free(yt_thumb_bufs_[i]);
                    yt_thumb_bufs_[i] = nullptr;
                }
                yt_thumb_ready_[i] = false;
            }
            break;
        case OsAppId::NAVIGATION:
            if (map_canvas_buf_ != nullptr) {
                heap_caps_free(map_canvas_buf_);
                map_canvas_buf_ = nullptr;
            }
            has_custom_map_frame_ = false;
            break;
        case OsAppId::ROBOT_FACE:
            if (display_ != nullptr) {
                display_->SetRobotFaceVisible(false);
            }
            break;
        default:
            break;
    }
}

void SmartOsManager::LaunchApp(OsAppId app, int sub_page) {
    if (app == OsAppId::SCREENSAVER) {
        StartScreenSaver();
        return;
    }
    if (app == OsAppId::NAVIGATION) {
        app = OsAppId::HOME;
        sub_page = 0;
    }
    last_touch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL), std::memory_order_relaxed);
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (app == OsAppId::MUSIC) {
            for (size_t i = 0; i < kMaxYtResults; ++i) {
                if (yt_thumb_bufs_[i] != nullptr) {
                    heap_caps_free(yt_thumb_bufs_[i]);
                    yt_thumb_bufs_[i] = nullptr;
                }
                yt_thumb_ready_[i] = false;
            }
        } else if (app == OsAppId::YOUTUBE) {
            if (music_cover_buf_ != nullptr) {
                heap_caps_free(music_cover_buf_);
                music_cover_buf_ = nullptr;
            }
            music_cover_song_.clear();
        }
        desired_app_ = app;
        desired_sub_page_ = sub_page;
        desired_overlay_ = OsOverlay::NONE;
        TouchRecentApp(app, sub_page);
        pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_OVERLAY_UPDATE | PENDING_STATUS_UPDATE,
                                std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }

    // Coordinate Dynamic Resource Manager mode
    switch (app) {
        case OsAppId::HOME:
            if (!MusicPlayer::GetInstance().IsPlaying() &&
                !(display_ != nullptr && display_->IsYoutubePlaybackActive())) {
                ResourceManager::GetInstance().SwitchToMode(AppResourceMode::HOME_IDLE);
            }
            break;
        case OsAppId::MUSIC:
            if (CompanionService::GetInstance().IsYouTubeStreamActive()) {
                CompanionService::GetInstance().StopYouTubePlayback();
            }
            ResourceManager::GetInstance().SwitchToMode(AppResourceMode::MUSIC_PLAYBACK);
            break;
        case OsAppId::YOUTUBE:
            if (MusicPlayer::GetInstance().IsPlaying()) {
                MusicPlayer::GetInstance().Stop();
            }
            break;
        case OsAppId::SETTINGS:
            if (!MusicPlayer::GetInstance().IsPlaying()) {
                ResourceManager::GetInstance().SwitchToMode(AppResourceMode::SETTINGS);
            }
            break;
        case OsAppId::ROBOT_FACE:
            if (!MusicPlayer::GetInstance().IsPlaying()) {
                ResourceManager::GetInstance().SwitchToMode(AppResourceMode::OTHER_APPLICATION);
            }
            break;
        default:
            break;
    }

    ScheduleAsyncDispatch();
}

void SmartOsManager::CloseApp(OsAppId app) {
    ReleaseAppResources(app);
    bool was_foreground = false;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        for (auto it = recent_apps_.begin(); it != recent_apps_.end(); ++it) {
            if (it->app == app) {
                recent_apps_.erase(it);
                break;
            }
        }
        if (current_app_.load(std::memory_order_acquire) == app) {
            desired_app_ = OsAppId::HOME;
            desired_sub_page_ = 0;
            was_foreground = true;
        }
        uint32_t flags = PENDING_OVERLAY_UPDATE | PENDING_STATUS_UPDATE;
        if (was_foreground) {
            flags |= PENDING_STAGE_REBUILD;
        }
        pending_flags_.fetch_or(flags, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    if (was_foreground && !MusicPlayer::GetInstance().IsPlaying()) {
        ResourceManager::GetInstance().SwitchToMode(AppResourceMode::HOME_IDLE);
    }
    ResourceManager::GetInstance().LogCurrentStatus("AppClosed");
    ScheduleAsyncDispatch();
}

void SmartOsManager::CloseAllRecentApps() {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        recent_apps_.clear();
        desired_app_ = OsAppId::HOME;
        desired_sub_page_ = 0;
        desired_overlay_ = OsOverlay::NONE;
        pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_OVERLAY_UPDATE | PENDING_STATUS_UPDATE,
                                std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    MusicPlayer::GetInstance().Stop();
    MusicPlayer::GetInstance().InvalidateCache();
    CompanionService::GetInstance().StopYouTubePlayback();
    ResourceManager::GetInstance().SwitchToMode(AppResourceMode::HOME_IDLE);
    ResourceManager::GetInstance().LogCurrentStatus("CloseAllApps");
    ScheduleAsyncDispatch();
}

void SmartOsManager::NavigateBack() {
    if (IsScreenSaverActive()) {
        ExitScreenSaver();
        return;
    }
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (current_overlay_ != OsOverlay::NONE) {
            desired_overlay_ = OsOverlay::NONE;
            pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
        } else if (!wp_preview_id_.empty()) {
            wp_preview_id_.clear();
            if (wp_preview_buf_ != nullptr) {
                heap_caps_free(wp_preview_buf_);
                wp_preview_buf_ = nullptr;
            }
            pending_flags_.fetch_or(PENDING_STAGE_REBUILD, std::memory_order_release);
        } else if (!wifi_target_ssid_.empty()) {
            wifi_target_ssid_.clear();
            pending_flags_.fetch_or(PENDING_STAGE_REBUILD, std::memory_order_release);
        } else if (current_sub_page_ > 0) {
            desired_sub_page_ = 0;
            pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
        } else if (current_app_.load(std::memory_order_acquire) != OsAppId::HOME) {
            desired_app_ = OsAppId::HOME;
            desired_sub_page_ = 0;
            pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
        }
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::NavigateHome() {
    if (IsScreenSaverActive()) {
        ExitScreenSaver();
        return;
    }
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (current_overlay_ != OsOverlay::NONE) {
            desired_overlay_ = OsOverlay::NONE;
            pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
        } else if (current_app_.load(std::memory_order_acquire) != OsAppId::HOME) {
            desired_app_ = OsAppId::HOME;
            desired_sub_page_ = 0;
            pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
        } else {
            // Already on Home with no overlay -> open App Drawer
            desired_overlay_ = OsOverlay::APP_DRAWER;
            pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
        }
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::ToggleRecentApps() {
    if (IsScreenSaverActive()) {
        ExitScreenSaver();
        return;
    }
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        desired_overlay_ = (current_overlay_ == OsOverlay::RECENT_APPS)
                               ? OsOverlay::NONE
                               : OsOverlay::RECENT_APPS;
        pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::OpenAppDrawer() {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        desired_overlay_ = OsOverlay::APP_DRAWER;
        pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::OpenQuickSettings(bool notif_tab) {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        qs_show_notifs_ = notif_tab;
        if (notif_tab) {
            for (auto& n : notifications_) {
                n.unread = false;
            }
        }
        desired_overlay_ = OsOverlay::QUICK_SETTINGS;
        pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE | PENDING_STATUS_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::CloseOverlays() {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        desired_overlay_ = OsOverlay::NONE;
        pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::StartScreenSaver() {
    if (display_ != nullptr && display_->IsYoutubePlaybackActive()) {
        return;
    }
    if (current_app_.load(std::memory_order_acquire) == OsAppId::SCREENSAVER) {
        NotifyScreenSaverUpdated();
        return;
    }
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        OsAppId cur = current_app_.load(std::memory_order_acquire);
        if (cur != OsAppId::SCREENSAVER) {
            app_before_screensaver_ = cur;
            sub_page_before_screensaver_ = current_sub_page_;
        }
        desired_overlay_ = OsOverlay::NONE;
        pending_flags_.fetch_or(PENDING_ENTER_SAVER | PENDING_OVERLAY_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::ExitScreenSaver(bool mark_stopped) {
    last_touch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL), std::memory_order_relaxed);
    exit_saver_stopped_.store(mark_stopped, std::memory_order_relaxed);
    if (current_app_.load(std::memory_order_acquire) != OsAppId::SCREENSAVER) {
        return;
    }
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        pending_flags_.fetch_or(PENDING_EXIT_SAVER | PENDING_STATUS_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::NotifyScreenSaverUpdated() {
    pending_flags_.fetch_or(PENDING_SAVER_TICK, std::memory_order_release);
    ScheduleAsyncDispatch();
}

void SmartOsManager::SetAutoScreenSaverEnabled(bool enabled) {
    auto_screensaver_enabled_.store(enabled, std::memory_order_relaxed);
    last_touch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL), std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetScreenSaverTimeoutSec(uint32_t sec) {
    sec = std::clamp<uint32_t>(sec, 5u, 3600u);
    screensaver_timeout_ms_.store(sec * 1000u, std::memory_order_relaxed);
    last_touch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL), std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetSingleTapExitSaver(bool single_tap) {
    single_tap_exit_saver_.store(single_tap, std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetDarkMode(bool dark) {
    if (dark_mode_.load(std::memory_order_relaxed) == dark) {
        return;
    }
    dark_mode_.store(dark, std::memory_order_relaxed);
    SaveOsSettings();
    pending_flags_.fetch_or(PENDING_THEME_UPDATE | PENDING_STAGE_REBUILD | PENDING_OVERLAY_UPDATE,
                            std::memory_order_release);
    ScheduleAsyncDispatch();
}

void SmartOsManager::SetBrightness(int pct) {
    pct = std::clamp(pct, 5, 100);
    brightness_.store(pct, std::memory_order_relaxed);
    if (auto* bl = Board::GetInstance().GetBacklight()) {
        bl->SetBrightness(pct);
    }
    SaveOsSettings();
}

void SmartOsManager::SetVolume(int pct) {
    pct = std::clamp(pct, 0, 100);
    volume_.store(pct, std::memory_order_relaxed);
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->SetOutputVolume(pct);
    }
    SaveOsSettings();
}

void SmartOsManager::SetWifiEnabled(bool enabled) {
    wifi_enabled_.store(enabled, std::memory_order_relaxed);
    if (enabled) {
        esp_wifi_start();
        esp_wifi_connect();
        PostNotification(NotifLevel::INFO, "WiFi", "Đang bật lại kết nối WiFi...");
    } else {
        esp_wifi_disconnect();
        esp_wifi_stop();
        PostNotification(NotifLevel::WARNING, "WiFi", "Đã tắt kết nối WiFi.");
    }
    pending_flags_.fetch_or(PENDING_STATUS_UPDATE | PENDING_OVERLAY_UPDATE, std::memory_order_release);
    ScheduleAsyncDispatch();
}

void SmartOsManager::SetDoubleTapEnabled(bool enabled) {
    double_tap_enabled_.store(enabled, std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetDoubleTapWindowMs(uint16_t window_ms) {
    window_ms = static_cast<uint16_t>(std::clamp<int>(window_ms, 200, 800));
    double_tap_window_ms_.store(window_ms, std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetAnimSpeed(uint8_t speed_idx) {
    anim_speed_.store(std::min<uint8_t>(speed_idx, 2), std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetTransitionsEnabled(bool enabled) {
    transitions_enabled_.store(enabled, std::memory_order_relaxed);
    SaveOsSettings();
}

void SmartOsManager::SetScreenRotation(uint8_t rot) {
    rot &= 3u;
    if (screen_rotation_.load(std::memory_order_relaxed) == rot) {
        return;
    }
    screen_rotation_.store(rot, std::memory_order_relaxed);
    SaveOsSettings();
    pending_flags_.fetch_or(PENDING_THEME_UPDATE | PENDING_STAGE_REBUILD | PENDING_OVERLAY_UPDATE | PENDING_STATUS_UPDATE,
                            std::memory_order_release);
    ScheduleAsyncDispatch();
}

void SmartOsManager::NotifyStageUpdated() {
    pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
    ScheduleAsyncDispatch();
}

void SmartOsManager::TriggerWifiScan() {
    bool expected = false;
    if (!wifi_scanning_.compare_exchange_strong(expected, true)) {
        return;
    }
    NotifyStageUpdated();

    xTaskCreate(
        [](void* arg) {
            auto* self = static_cast<SmartOsManager*>(arg);
            if (!self->IsWifiEnabled()) {
                esp_wifi_start();
                self->wifi_enabled_.store(true, std::memory_order_relaxed);
            }
            wifi_scan_config_t scan_cfg = {};
            scan_cfg.show_hidden = false;
            scan_cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;
            esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
            std::vector<ScannedWifiAp> found;
            if (err == ESP_OK) {
                uint16_t count = 16;
                wifi_ap_record_t* recs = static_cast<wifi_ap_record_t*>(
                    heap_caps_malloc(sizeof(wifi_ap_record_t) * count, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (recs != nullptr) {
                    if (esp_wifi_scan_get_ap_records(&count, recs) == ESP_OK) {
                        for (uint16_t i = 0; i < count; ++i) {
                            std::string s(reinterpret_cast<const char*>(recs[i].ssid));
                            if (s.empty()) continue;
                            bool dup = false;
                            for (auto& ex : found) {
                                if (ex.ssid == s) {
                                    if (recs[i].rssi > ex.rssi) ex.rssi = recs[i].rssi;
                                    dup = true;
                                    break;
                                }
                            }
                            if (!dup) {
                                found.push_back({s, recs[i].rssi, recs[i].authmode == WIFI_AUTH_OPEN});
                            }
                        }
                    }
                    heap_caps_free(recs);
                }
            }
            if (xSemaphoreTake(self->cmd_mutex_, pdMS_TO_TICKS(100)) == pdTRUE) {
                self->scanned_aps_ = std::move(found);
                xSemaphoreGive(self->cmd_mutex_);
            }
            self->wifi_scanning_.store(false, std::memory_order_release);
            self->NotifyStageUpdated();
            vTaskDelete(nullptr);
        },
        "os_wifi_scan", 4096, this, 4, nullptr);
}

std::vector<ScannedWifiAp> SmartOsManager::GetScannedWifiAps() const {
    std::vector<ScannedWifiAp> out;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        out = scanned_aps_;
        xSemaphoreGive(cmd_mutex_);
    }
    return out;
}

void SmartOsManager::ConnectWifiNetwork(const std::string& ssid, const std::string& password) {
    if (ssid.empty()) return;
    SsidManager::GetInstance().AddSsid(ssid, password);
    wifi_enabled_.store(true, std::memory_order_relaxed);
    wifi_target_ssid_.clear();
    PostNotification(NotifLevel::INFO, "WiFi", "Đang kết nối tới " + ssid + "...");
    Application::GetInstance().Schedule([]() {
        esp_wifi_disconnect();
        WifiManager::GetInstance().StartStation();
    });
    NotifyStageUpdated();
}

void SmartOsManager::DisconnectWifi() {
    esp_wifi_disconnect();
    PostNotification(NotifLevel::WARNING, "WiFi", "Đã ngắt kết nối mạng hiện tại.");
    NotifyStageUpdated();
}

void SmartOsManager::StartWifiConfigAp() {
    PostNotification(NotifLevel::INFO, "Cấu hình AP", "Đang chuyển sang chế độ phát WiFi AP...");
    Application::GetInstance().Schedule([]() {
        if (auto* wb = static_cast<WifiBoard*>(&Board::GetInstance())) {
            wb->EnterWifiConfigMode();
        }
    });
}

bool SmartOsManager::IsSdMounted() const {
    if (sd_mounted_.load(std::memory_order_relaxed)) {
        return true;
    }
    struct stat st{};
    return (stat("/sdcard", &st) == 0);
}

bool SmartOsManager::GetSdStorageBytes(uint64_t* out_total, uint64_t* out_free) const {
    if (!IsSdMounted()) {
        if (out_total) *out_total = 0;
        if (out_free) *out_free = 0;
        return false;
    }
    static uint64_t s_cached_tot = 0;
    static uint64_t s_cached_free = 0;
    static uint32_t s_last_query_ms = 0;
    const uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    if (s_cached_tot > 0 && (now_ms - s_last_query_ms) < 15000u) {
        if (out_total) *out_total = s_cached_tot;
        if (out_free) *out_free = s_cached_free;
        return true;
    }
    uint64_t tot = 0, fr = 0;
    if (esp_vfs_fat_info("/sdcard", &tot, &fr) != ESP_OK) {
        if (out_total) *out_total = s_cached_tot;
        if (out_free) *out_free = s_cached_free;
        return s_cached_tot > 0;
    }
    s_cached_tot = tot;
    s_cached_free = fr;
    s_last_query_ms = now_ms;
    if (out_total) *out_total = tot;
    if (out_free) *out_free = fr;
    return true;
}

bool SmartOsManager::CheckSdHealth(std::string* out_report) {
    struct stat st{};
    if (stat("/sdcard", &st) != 0) {
        sd_mounted_.store(false, std::memory_order_relaxed);
        sd_health_status_ = "Lỗi: Không tìm thấy thẻ nhớ (/sdcard)";
        if (out_report) *out_report = sd_health_status_;
        PostNotification(NotifLevel::ERROR_CRIT, "Lỗi Thẻ nhớ SD", sd_health_status_);
        return false;
    }
    mkdir("/sdcard/cache", 0775);
    const char* probe = "/sdcard/cache/.os_health_probe";
    FILE* fp = fopen(probe, "wb");
    if (fp == nullptr) {
        sd_health_status_ = "Lỗi: Không thể ghi lên thẻ nhớ SD";
        if (out_report) *out_report = sd_health_status_;
        PostNotification(NotifLevel::ERROR_CRIT, "Lỗi Thẻ nhớ SD", sd_health_status_);
        return false;
    }
    const char kSig[] = "OS_SD_OK";
    bool wr_ok = (fwrite(kSig, 1, sizeof(kSig), fp) == sizeof(kSig));
    fclose(fp);

    char rd_buf[16] = {0};
    bool rd_ok = false;
    if (wr_ok) {
        fp = fopen(probe, "rb");
        if (fp != nullptr) {
            rd_ok = (fread(rd_buf, 1, sizeof(kSig), fp) == sizeof(kSig) &&
                     memcmp(rd_buf, kSig, sizeof(kSig)) == 0);
            fclose(fp);
        }
    }
    unlink(probe);
    if (!wr_ok || !rd_ok) {
        sd_health_status_ = "Lỗi: Kiểm tra đọc/ghi dữ liệu thất bại";
        if (out_report) *out_report = sd_health_status_;
        PostNotification(NotifLevel::ERROR_CRIT, "Lỗi Thẻ nhớ SD", sd_health_status_);
        return false;
    }
    sd_mounted_.store(true, std::memory_order_relaxed);
    sd_health_status_ = "Tốt: Đọc/Ghi FATFS bình thường";
    if (out_report) *out_report = sd_health_status_;
    return true;
}

void SmartOsManager::ResetUiSettingsToDefaults() {
    dark_mode_.store(false, std::memory_order_relaxed);
    brightness_.store(95, std::memory_order_relaxed);
    volume_.store(85, std::memory_order_relaxed);
    double_tap_enabled_.store(true, std::memory_order_relaxed);
    double_tap_window_ms_.store(400, std::memory_order_relaxed);
    screensaver_timeout_ms_.store(60000, std::memory_order_relaxed);
    auto_screensaver_enabled_.store(true, std::memory_order_relaxed);
    single_tap_exit_saver_.store(true, std::memory_order_relaxed);
    anim_speed_.store(1, std::memory_order_relaxed);
    transitions_enabled_.store(true, std::memory_order_relaxed);
    screen_rotation_.store(0, std::memory_order_relaxed);

    if (auto* bl = Board::GetInstance().GetBacklight()) {
        bl->SetBrightness(95);
    }
    if (auto* codec = Board::GetInstance().GetAudioCodec()) {
        codec->SetOutputVolume(85);
    }
    SaveOsSettings();
    WallpaperManager::GetInstance().SetActiveWallpaper("");
    GifManager::GetInstance().SetPlayMode(GifPlayMode::ROTATE_PLAYLIST);
    GifManager::GetInstance().SetDefaultGif("flash:sakura");

    PostNotification(NotifLevel::INFO, "Khôi phục cài đặt", "Đã đặt lại giao diện về mặc định.");
    pending_flags_.fetch_or(PENDING_THEME_UPDATE | PENDING_STAGE_REBUILD | PENDING_OVERLAY_UPDATE | PENDING_STATUS_UPDATE,
                            std::memory_order_release);
    ScheduleAsyncDispatch();
}

void SmartOsManager::PostNotification(NotifLevel level, const std::string& title, const std::string& body) {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        OsNotification item;
        item.id = next_notif_id_++;
        item.level = level;
        item.title = SesameFaceDisplay::SanitizeText(title);
        item.body = SesameFaceDisplay::SanitizeText(body);
        item.uptime_sec = static_cast<uint32_t>(esp_timer_get_time() / 1000000ULL);
        item.unread = true;

        // Deduplicate identical consecutive notification
        if (!notifications_.empty() &&
            notifications_.front().title == item.title &&
            notifications_.front().body == item.body) {
            notifications_.front().uptime_sec = item.uptime_sec;
            notifications_.front().unread = true;
        } else {
            notifications_.push_front(std::move(item));
            while (notifications_.size() > kMaxNotifications) {
                notifications_.pop_back();
            }
        }
        pending_flags_.fetch_or(PENDING_STATUS_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::ClearNotifications() {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        notifications_.clear();
        pending_flags_.fetch_or(PENDING_STATUS_UPDATE | PENDING_OVERLAY_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::SetIpAddress(const std::string& ip) {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        ip_address_ = ip;
        pending_flags_.fetch_or(PENDING_STATUS_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::OnYoutubeStateChanged(bool active) {
    if (active) {
        OsAppId cur = current_app_.load(std::memory_order_acquire);
        if (cur == OsAppId::SCREENSAVER) {
            ExitScreenSaver();
            cur = app_before_screensaver_;
        }
        if (cur != OsAppId::YOUTUBE) {
            app_before_youtube_ = cur;
        }
        current_app_.store(OsAppId::YOUTUBE, std::memory_order_release);
        TouchRecentApp(OsAppId::YOUTUBE, 0);
    } else {
        last_touch_ms_.store(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL), std::memory_order_relaxed);
        OsAppId restore = (app_before_youtube_ == OsAppId::YOUTUBE || app_before_youtube_ == OsAppId::SCREENSAVER)
                              ? OsAppId::HOME
                              : app_before_youtube_;
        LaunchApp(restore, 0);
        ShowYoutubeOsd(false);
    }
}

void SmartOsManager::TriggerYoutubeSeek(int position_sec) {
    if (position_sec < 0) position_sec = 0;
    if (yt_duration_sec_ > 0 && position_sec > yt_duration_sec_) {
        position_sec = yt_duration_sec_;
    }
    yt_position_sec_ = position_sec;
    yt_osd_show_ms_ = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    std::string gw = GetGatewayHost();
    if (gw.empty()) return;

    struct SeekArg {
        std::string url;
        std::string body;
    };
    auto* arg = new SeekArg{
        "http://" + gw + ":8765/api/seek",
        "{\"position_sec\":" + std::to_string(position_sec) + "}",
    };
    TaskHandle_t th = nullptr;
    xTaskCreate(
        [](void* p) {
            auto* a = static_cast<SeekArg*>(p);
            esp_http_client_config_t cfg = {};
            cfg.url = a->url.c_str();
            cfg.method = HTTP_METHOD_POST;
            cfg.timeout_ms = 4000;
            esp_http_client_handle_t c = esp_http_client_init(&cfg);
            if (c) {
                esp_http_client_set_header(c, "Content-Type", "application/json");
                esp_http_client_set_post_field(c, a->body.c_str(), a->body.size());
                esp_http_client_perform(c);
                esp_http_client_cleanup(c);
            }
            delete a;
            vTaskDelete(nullptr);
        },
        "yt_seek", 4096, arg, 4, &th);
}

void SmartOsManager::ShowYoutubeOsd(bool show) {
    yt_osd_visible_.store(show, std::memory_order_release);
    if (show) {
        yt_osd_show_ms_ = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
    }
    if (display_ == nullptr) return;
    DisplayLockGuard lock(display_);
    if (!show) {
        if (yt_osd_bar_ != nullptr && lv_obj_is_valid(yt_osd_bar_)) {
            lv_obj_add_flag(yt_osd_bar_, LV_OBJ_FLAG_HIDDEN);
        }
        if (display_->IsYoutubePlaybackActive()) {
            lv_timer_enable(false);
        }
        return;
    }

    lv_timer_enable(true);
    if (yt_osd_bar_ == nullptr || !lv_obj_is_valid(yt_osd_bar_)) {
        yt_osd_bar_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(yt_osd_bar_, 312, 66);
        lv_obj_align(yt_osd_bar_, LV_ALIGN_BOTTOM_MID, 0, -2);
        lv_obj_set_style_radius(yt_osd_bar_, 12, 0);
        lv_obj_set_style_bg_color(yt_osd_bar_, lv_color_hex(0xF7F5FC), 0);
        lv_obj_set_style_bg_opa(yt_osd_bar_, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(yt_osd_bar_, 2, 0);
        lv_obj_set_style_border_color(yt_osd_bar_, lv_color_hex(0x6D28D9), 0);
        lv_obj_set_style_pad_all(yt_osd_bar_, 6, 0);
        lv_obj_clear_flag(yt_osd_bar_, LV_OBJ_FLAG_SCROLLABLE);

        // Top control row: Time + -15s + Pause + +15s + Exit
        yt_osd_time_lbl_ = lv_label_create(yt_osd_bar_);
        lv_obj_align(yt_osd_time_lbl_, LV_ALIGN_TOP_LEFT, 2, 4);
        lv_obj_set_style_text_color(yt_osd_time_lbl_, lv_color_hex(0x181826), 0);
        lv_label_set_text(yt_osd_time_lbl_, "0:00");

        auto make_osd_btn = [&](int x_off, int w, uint32_t bg, const char* txt, lv_event_cb_t cb) {
            lv_obj_t* b = lv_button_create(yt_osd_bar_);
            lv_obj_set_size(b, w, 24);
            lv_obj_align(b, LV_ALIGN_TOP_RIGHT, x_off, 0);
            lv_obj_set_style_radius(b, 8, 0);
            lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_set_style_border_color(b, lv_color_hex(0xDED8F2), 0);
            lv_obj_t* l = lv_label_create(b);
            lv_label_set_text(l, txt);
            lv_obj_set_style_text_color(l, lv_color_hex(bg == 0xFFFFFF ? 0x181826 : 0xFFFFFF), 0);
            lv_obj_center(l);
            lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
        };

        make_osd_btn(-156, 42, 0xFFFFFF, "-15s", [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->TriggerYoutubeSeek(s->yt_position_sec_ - 15);
        });
        make_osd_btn(-106, 46, 0x6D28D9, "⏸/▶", [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            CompanionService::GetInstance().ToggleYouTubePaused();
            s->yt_osd_show_ms_ = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
        });
        make_osd_btn(-56, 42, 0xFFFFFF, "+15s", [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->TriggerYoutubeSeek(s->yt_position_sec_ + 15);
        });
        make_osd_btn(0, 50, 0xEC4899, "Thoát", [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->ShowYoutubeOsd(false);
            CompanionService::GetInstance().StopYouTubePlayback();
        });

        // Bottom row: Seek Slider
        yt_osd_slider_ = lv_slider_create(yt_osd_bar_);
        lv_obj_set_size(yt_osd_slider_, 292, 10);
        lv_obj_align(yt_osd_slider_, LV_ALIGN_BOTTOM_MID, 0, -4);
        lv_obj_set_style_bg_color(yt_osd_slider_, lv_color_hex(0xDED8F2), LV_PART_MAIN);
        lv_obj_set_style_bg_color(yt_osd_slider_, lv_color_hex(0x6D28D9), LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(yt_osd_slider_, lv_color_hex(0xEC4899), LV_PART_KNOB);
        lv_obj_add_event_cb(yt_osd_slider_, [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            int target = lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(e)));
            s->TriggerYoutubeSeek(target);
        }, LV_EVENT_RELEASED, this);
    }

    int max_v = yt_duration_sec_ > 10 ? yt_duration_sec_ : 300;
    lv_slider_set_range(yt_osd_slider_, 0, max_v);
    lv_slider_set_value(yt_osd_slider_, std::min(yt_position_sec_, max_v), LV_ANIM_OFF);
    char tbuf[32];
    if (yt_duration_sec_ > 0) {
        snprintf(tbuf, sizeof(tbuf), "%d:%02d / %d:%02d", yt_position_sec_ / 60, yt_position_sec_ % 60,
                 yt_duration_sec_ / 60, yt_duration_sec_ % 60);
    } else {
        snprintf(tbuf, sizeof(tbuf), "%d:%02d", yt_position_sec_ / 60, yt_position_sec_ % 60);
    }
    lv_label_set_text(yt_osd_time_lbl_, tbuf);
    lv_obj_clear_flag(yt_osd_bar_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(yt_osd_bar_);
}

void SmartOsManager::UpdateNavigationState(bool active, const std::string& dest, const std::string& turn,
                                           const std::string& dist, const std::string& street,
                                           const std::string& eta, const std::string& speed,
                                           int speed_limit, const std::string& warn_text,
                                           const std::string& warn_dist, const std::string& rem_time,
                                           const std::string& rem_dist) {
    (void)active; (void)dest; (void)turn; (void)dist; (void)street;
    (void)eta; (void)speed; (void)speed_limit; (void)warn_text;
    (void)warn_dist; (void)rem_time; (void)rem_dist;
}

void SmartOsManager::SetNavigationTrafficExtras(int next_limit, const std::string& next_dist,
                                                const std::string& cam_dist, int sign_flags,
                                                int hud_mode, int alert_snd) {
    (void)next_limit; (void)next_dist; (void)cam_dist; (void)sign_flags; (void)hud_mode; (void)alert_snd;
}

void SmartOsManager::SetNavigationIcon1Bit(const uint8_t* data, size_t len) {
    (void)data; (void)len;
}

void SmartOsManager::SetNavigationIconHex(const char* hex_str) {
    (void)hex_str;
}

void SmartOsManager::StopNavigation() {
    nav_state_ = NavState{};
}

void SmartOsManager::SetMapZoom(int zoom) {
    map_zoom_ = std::clamp(zoom, 12, 18);
}

bool SmartOsManager::UpdateMapFrameFromFile(const std::string& file_path) {
    (void)file_path;
    return false;
}

NavState SmartOsManager::GetNavState() const {
    return NavState{};
}

void SmartOsManager::RequestPhoneNavigation(const std::string& dest) {
    (void)dest;
}

void SmartOsManager::RequestPhoneYoutube(const std::string& query_or_url) {
    TriggerYoutubeSearch(query_or_url);
}

namespace {

static std::string UrlEncodeComponent(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 3);
    static const char kHex[] = "0123456789ABCDEF";
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

static std::string FormatDurSec(int sec) {
    if (sec <= 0) return "YouTube";
    int m = sec / 60;
    int s = sec % 60;
    char buf[24];
    if (m >= 60) {
        snprintf(buf, sizeof(buf), "%d:%02d:%02d", m / 60, m % 60, s);
    } else {
        snprintf(buf, sizeof(buf), "%d:%02d", m, s);
    }
    return buf;
}

static std::string DiscoverGatewayIpUdp() {
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) return "";
    int bc = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bc, sizeof(bc));
    struct timeval tv = {0, 600000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dest = {};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(8764);
    dest.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    const char* msg = "DISCOVER_XIAOZHI_GATEWAY";
    sendto(sock, msg, strlen(msg), 0, reinterpret_cast<struct sockaddr*>(&dest), sizeof(dest));

    char rx[256] = {0};
    struct sockaddr_in from = {};
    socklen_t flen = sizeof(from);
    int len = recvfrom(sock, rx, sizeof(rx) - 1, 0, reinterpret_cast<struct sockaddr*>(&from), &flen);
    close(sock);
    if (len > 0) {
        rx[len] = '\0';
        if (strstr(rx, "xiaozhi_gateway") != nullptr) {
            char ip_buf[32] = {0};
            inet_ntoa_r(from.sin_addr, ip_buf, sizeof(ip_buf));
            return std::string(ip_buf);
        }
    }
    return "";
}

static bool SearchYoutubeViaGateway(const std::string& gw_ip, const std::string& query,
                                    std::vector<OsYoutubeItem>& out) {
    if (gw_ip.empty()) return false;
    std::string url = "http://" + gw_ip + ":8765/api/search?q=" + UrlEncodeComponent(query);
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 12000;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        constexpr size_t kMaxBuf = 12288;
        char* buf = static_cast<char*>(heap_caps_malloc(kMaxBuf, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buf != nullptr) {
            int total = 0;
            while (total < static_cast<int>(kMaxBuf - 1)) {
                int r = esp_http_client_read(client, buf + total, kMaxBuf - 1 - total);
                if (r <= 0) break;
                total += r;
            }
            buf[total] = '\0';
            if (cJSON* root = cJSON_Parse(buf)) {
                cJSON* arr = cJSON_GetObjectItem(root, "results");
                if (cJSON_IsArray(arr)) {
                    int n = std::min(cJSON_GetArraySize(arr), 8);
                    for (int i = 0; i < n; ++i) {
                        cJSON* it = cJSON_GetArrayItem(arr, i);
                        cJSON* jid = cJSON_GetObjectItem(it, "id");
                        cJSON* jti = cJSON_GetObjectItem(it, "title");
                        cJSON* jch = cJSON_GetObjectItem(it, "channel");
                        cJSON* jdu = cJSON_GetObjectItem(it, "duration_seconds");
                        if (jid && cJSON_IsString(jid) && jti && cJSON_IsString(jti)) {
                            OsYoutubeItem item;
                            item.id = jid->valuestring;
                            item.title = SesameFaceDisplay::SanitizeText(jti->valuestring);
                            item.channel = (jch && cJSON_IsString(jch))
                                               ? SesameFaceDisplay::SanitizeText(jch->valuestring)
                                               : "YouTube";
                            int dsec = (jdu && cJSON_IsNumber(jdu)) ? jdu->valueint : 0;
                            item.duration_sec = dsec;
                            item.duration = FormatDurSec(dsec);
                            out.push_back(std::move(item));
                        }
                    }
                    ok = !out.empty();
                }
                cJSON_Delete(root);
            }
            heap_caps_free(buf);
        }
    }
    esp_http_client_cleanup(client);
    return ok;
}

static std::string ExtractJsonQuoted(const char* p, const char* end) {
    std::string s;
    while (p < end && *p != '"') {
        if (*p == '\\' && (p + 1) < end) {
            ++p;
            if (*p == 'u' && (p + 4) < end && strncmp(p + 1, "0026", 4) == 0) {
                s.push_back('&');
                p += 5;
                continue;
            }
        }
        s.push_back(*p++);
    }
    return s;
}

static bool SearchYoutubeDirectHttps(const std::string& query, std::vector<OsYoutubeItem>& out) {
    std::string url = "https://www.youtube.com/results?search_query=" + UrlEncodeComponent(query) + "&hl=vi";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 10000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_http_client_set_header(client, "User-Agent",
                               "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");

    if (esp_http_client_open(client, 0) != ESP_OK) {
        esp_http_client_cleanup(client);
        return false;
    }
    esp_http_client_fetch_headers(client);

    constexpr size_t kWinSize = 8192;
    constexpr size_t kOverlap = 2048;
    char* win = static_cast<char*>(heap_caps_malloc(kWinSize + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (win != nullptr) {
        size_t filled = 0;
        size_t total_read = 0;
        while (out.size() < 8 && total_read < 380000) {
            int r = esp_http_client_read(client, win + filled, kWinSize - filled);
            if (r <= 0) break;
            filled += static_cast<size_t>(r);
            total_read += static_cast<size_t>(r);
            win[filled] = '\0';

            const char* cur = win;
            const char* end = win + filled;
            const char* kMarker = "\"videoRenderer\":{\"videoId\":\"";
            const size_t kMarkerLen = strlen(kMarker);
            while (out.size() < 8 && (cur = strstr(cur, kMarker)) != nullptr) {
                if (end - cur < 600 && r > 0) {
                    break; // Wait for next chunk so title & lengthText are in window
                }
                const char* id_start = cur + kMarkerLen;
                if (end - id_start < 12) break;
                std::string vid(id_start, 11);
                cur = id_start + 11;

                bool dup = false;
                for (const auto& ex : out) {
                    if (ex.id == vid) { dup = true; break; }
                }
                if (dup) continue;

                const char* search_lim = std::min(end, cur + 1400);
                const char* t_pos = strstr(cur, "\"title\":{\"runs\":[{\"text\":\"");
                std::string title;
                if (t_pos && t_pos < search_lim) {
                    title = ExtractJsonQuoted(t_pos + 26, search_lim);
                } else {
                    t_pos = strstr(cur, "\"title\":{\"simpleText\":\"");
                    if (t_pos && t_pos < search_lim) {
                        title = ExtractJsonQuoted(t_pos + 23, search_lim);
                    }
                }
                if (title.empty()) continue;

                std::string dur = "Video";
                const char* d_pos = strstr(cur, "\"lengthText\":");
                if (d_pos && d_pos < search_lim) {
                    const char* st = strstr(d_pos, "\"simpleText\":\"");
                    if (st && st < search_lim) {
                        dur = ExtractJsonQuoted(st + 14, search_lim);
                    }
                }

                OsYoutubeItem item;
                item.id = vid;
                item.title = SesameFaceDisplay::SanitizeText(title);
                item.channel = "YouTube";
                item.duration = SesameFaceDisplay::SanitizeText(dur);
                out.push_back(std::move(item));
            }

            if (filled > kOverlap) {
                memmove(win, win + filled - kOverlap, kOverlap);
                filled = kOverlap;
            }
        }
        heap_caps_free(win);
    }
    esp_http_client_cleanup(client);
    return !out.empty();
}

static bool FetchAndDecodeYtThumb(const std::string& video_id, uint16_t* dst) {
    if (video_id.empty() || dst == nullptr) return false;
    std::string url = "https://i.ytimg.com/vi/" + video_id + "/default.jpg";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.timeout_ms = 5000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    bool decoded = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        constexpr size_t kMaxJpg = 16384;
        uint8_t* raw = static_cast<uint8_t*>(heap_caps_malloc(kMaxJpg, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (raw != nullptr) {
            int total = 0;
            while (total < static_cast<int>(kMaxJpg)) {
                int r = esp_http_client_read(client, reinterpret_cast<char*>(raw + total), kMaxJpg - total);
                if (r <= 0) break;
                total += r;
            }
            if (total > 64) {
                uint8_t* img = nullptr;
                size_t img_len = 0, w = 0, h = 0, stride = 0;
                if (jpeg_to_image(raw, static_cast<size_t>(total), &img, &img_len, &w, &h, &stride) == ESP_OK &&
                    img != nullptr && w > 0 && h > 0) {
                    for (int dy = 0; dy < 44; ++dy) {
                        size_t sy = (static_cast<size_t>(dy) * h) / 44;
                        const uint16_t* srow = reinterpret_cast<const uint16_t*>(img + sy * stride);
                        uint16_t* drow = dst + dy * 60;
                        for (int dx = 0; dx < 60; ++dx) {
                            drow[dx] = srow[(static_cast<size_t>(dx) * w) / 60];
                        }
                    }
                    decoded = true;
                }
                if (img) heap_caps_free(img);
            }
            heap_caps_free(raw);
        }
    }
    esp_http_client_cleanup(client);
    return decoded;
}

static bool PlayYoutubeViaGateway(const std::string& gw_ip, const std::string& video_id,
                                  const std::string& esp_ip) {
    if (gw_ip.empty() || video_id.empty() || esp_ip.empty()) return false;
    std::string url = "http://" + gw_ip + ":8765/api/play";
    std::string body = "{\"video_id\":\"" + video_id + "\",\"device_ip\":\"" + esp_ip + "\"}";
    esp_http_client_config_t cfg = {};
    cfg.url = url.c_str();
    cfg.method = HTTP_METHOD_POST;
    cfg.timeout_ms = 8000;
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;
    esp_http_client_set_header(client, "Content-Type", "application/json");
    bool ok = false;
    if (esp_http_client_open(client, static_cast<int>(body.size())) == ESP_OK) {
        esp_http_client_write(client, body.c_str(), static_cast<int>(body.size()));
        esp_http_client_fetch_headers(client);
        int code = esp_http_client_get_status_code(client);
        ok = (code >= 200 && code < 300);
    }
    esp_http_client_cleanup(client);
    return ok;
}

struct YtTaskArg {
    SmartOsManager* os;
    std::string query;
    std::string video_id;
    std::string title;
    bool is_play;
};

static void YoutubeWorkerTask(void* arg) {
    auto* ctx = static_cast<YtTaskArg*>(arg);
    SmartOsManager* os = ctx->os;
    if (!ctx->is_play) {
        std::string gw = os->GetGatewayHost();
        if (gw.empty()) {
            gw = DiscoverGatewayIpUdp();
            if (!gw.empty()) os->SetGatewayHost(gw);
        }
        std::vector<OsYoutubeItem> items;
        if (!gw.empty() && !SearchYoutubeViaGateway(gw, ctx->query, items)) {
            std::string new_gw = DiscoverGatewayIpUdp();
            if (!new_gw.empty() && new_gw != gw) {
                os->SetGatewayHost(new_gw);
                SearchYoutubeViaGateway(new_gw, ctx->query, items);
            }
        }
        if (items.empty()) {
            SearchYoutubeDirectHttps(ctx->query, items);
        }
        os->SetYoutubeSearchResults(items, ctx->query);
        if (!items.empty()) {
            uint16_t* tbuf = static_cast<uint16_t*>(
                heap_caps_malloc(60 * 44 * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (tbuf != nullptr) {
                size_t lim = std::min<size_t>(items.size(), 8);
                for (size_t i = 0; i < lim; ++i) {
                    if (FetchAndDecodeYtThumb(items[i].id, tbuf)) {
                        os->SetYoutubeThumb(i, tbuf);
                    }
                }
                heap_caps_free(tbuf);
            }
        }
    } else {
        std::string gw = os->GetGatewayHost();
        if (gw.empty()) {
            gw = DiscoverGatewayIpUdp();
            if (!gw.empty()) os->SetGatewayHost(gw);
        }
        std::string esp_ip = QueryCurrentIp();
        if (!gw.empty() && !PlayYoutubeViaGateway(gw, ctx->video_id, esp_ip)) {
            std::string new_gw = DiscoverGatewayIpUdp();
            if (!new_gw.empty()) {
                os->SetGatewayHost(new_gw);
                PlayYoutubeViaGateway(new_gw, ctx->video_id, esp_ip);
            }
        }
    }
    delete ctx;
    vTaskDelete(nullptr);
}

} // namespace

void SmartOsManager::SetGatewayHost(const std::string& host) {
    if (host.empty()) return;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        gateway_host_ = host;
        xSemaphoreGive(cmd_mutex_);
    }
}

std::string SmartOsManager::GetGatewayHost() const {
    std::string cp;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        cp = gateway_host_;
        xSemaphoreGive(cmd_mutex_);
    }
    return cp;
}

void SmartOsManager::TriggerYoutubeSearch(const std::string& query) {
    if (query.empty()) return;
    std::string clean = SesameFaceDisplay::SanitizeText(query);
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        yt_search_query_ = clean;
        yt_searching_.store(true, std::memory_order_release);
        yt_status_msg_ = "Đang tìm video: " + clean + "...";
        last_phone_yt_req_ = clean;
        phone_req_seq_.fetch_add(1, std::memory_order_release);
        desired_app_ = OsAppId::YOUTUBE;
        desired_sub_page_ = 0;
        pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    CompanionService::GetInstance().BroadcastWsStatus();
    BleCompanionService::GetInstance().BroadcastStatus();
    ScheduleAsyncDispatch();

    auto* arg = new YtTaskArg{this, clean, "", "", false};
    TaskHandle_t th = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(YoutubeWorkerTask, "yt_search", 6144, arg, 4, &th, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreate(YoutubeWorkerTask, "yt_search", 6144, arg, 4, &th) != pdPASS) {
            delete arg;
            yt_searching_.store(false, std::memory_order_release);
        }
    }
}

void SmartOsManager::SetYoutubeSearchResults(const std::vector<OsYoutubeItem>& items,
                                             const std::string& query) {
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        yt_searching_.store(false, std::memory_order_release);
        if (!query.empty()) yt_search_query_ = query;
        if (!items.empty()) {
            yt_results_ = items;
            for (size_t i = 0; i < kMaxYtResults; ++i) {
                yt_thumb_ready_[i] = false;
            }
            yt_status_msg_ = "Chọn video để phát (" + std::to_string(items.size()) + " kết quả):";
        } else if (yt_results_.empty()) {
            yt_status_msg_ = "Không tìm thấy video cho: " + yt_search_query_;
        }
        if (current_app_.load(std::memory_order_acquire) == OsAppId::YOUTUBE) {
            pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
        }
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

void SmartOsManager::SetYoutubeThumb(size_t index, const uint16_t* rgb565_60x44) {
    if (index >= kMaxYtResults || rgb565_60x44 == nullptr) return;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        constexpr size_t kBytes = kYtThumbW * kYtThumbH * sizeof(uint16_t);
        if (yt_thumb_bufs_[index] == nullptr) {
            yt_thumb_bufs_[index] = static_cast<uint16_t*>(
                heap_caps_malloc(kBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
        if (yt_thumb_bufs_[index] != nullptr) {
            memcpy(yt_thumb_bufs_[index], rgb565_60x44, kBytes);
            auto& dsc = yt_thumb_dscs_[index];
            memset(&dsc, 0, sizeof(dsc));
            dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            dsc.header.cf = LV_COLOR_FORMAT_RGB565;
            dsc.header.w = kYtThumbW;
            dsc.header.h = kYtThumbH;
            dsc.header.stride = kYtThumbW * sizeof(uint16_t);
            dsc.data_size = kBytes;
            dsc.data = reinterpret_cast<const uint8_t*>(yt_thumb_bufs_[index]);
            yt_thumb_ready_[index] = true;
            if (current_app_.load(std::memory_order_acquire) == OsAppId::YOUTUBE && current_sub_page_ == 0) {
                pending_flags_.fetch_or(PENDING_STAGE_REBUILD, std::memory_order_release);
            }
        }
        xSemaphoreGive(cmd_mutex_);
    }
    ScheduleAsyncDispatch();
}

std::vector<OsYoutubeItem> SmartOsManager::GetYoutubeSearchResults() const {
    std::vector<OsYoutubeItem> cp;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        cp = yt_results_;
        xSemaphoreGive(cmd_mutex_);
    }
    return cp;
}

void SmartOsManager::SelectYoutubeVideo(size_t index) {
    OsYoutubeItem item;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (index >= yt_results_.size()) {
            xSemaphoreGive(cmd_mutex_);
            return;
        }
        item = yt_results_[index];
        yt_playing_id_ = item.id;
        yt_duration_sec_ = item.duration_sec;
        yt_position_sec_ = 0;
        yt_status_msg_ = "Đang mở: " + item.title;
        last_phone_yt_req_ = "play:" + item.id + ":" + item.title;
        phone_req_seq_.fetch_add(1, std::memory_order_release);
        pending_flags_.fetch_or(PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE, std::memory_order_release);
        xSemaphoreGive(cmd_mutex_);
    }
    PostNotification(NotifLevel::INFO, "YouTube", "Đang mở: " + item.title);
    CompanionService::GetInstance().BroadcastWsStatus();
    BleCompanionService::GetInstance().BroadcastStatus();
    ScheduleAsyncDispatch();

    auto* arg = new YtTaskArg{this, "", item.id, item.title, true};
    TaskHandle_t th = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(YoutubeWorkerTask, "yt_play", 5120, arg, 4, &th, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        if (xTaskCreate(YoutubeWorkerTask, "yt_play", 5120, arg, 4, &th) != pdPASS) {
            delete arg;
        }
    }
}

std::string SmartOsManager::GetLastPhoneNavRequest() const {
    std::string cp;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        cp = last_phone_nav_req_;
        xSemaphoreGive(cmd_mutex_);
    }
    return cp;
}

std::string SmartOsManager::GetLastPhoneYtRequest() const {
    std::string cp;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        cp = last_phone_yt_req_;
        xSemaphoreGive(cmd_mutex_);
    }
    return cp;
}

void SmartOsManager::ApplyPendingCommandsInternal() {
    uint32_t flags = pending_flags_.exchange(0, std::memory_order_acq_rel);
    if (flags == 0) {
        return;
    }

    OsAppId target_app = desired_app_;
    int target_sub = desired_sub_page_;
    OsOverlay target_ov = desired_overlay_;
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(20)) == pdTRUE) {
        target_app = desired_app_;
        target_sub = desired_sub_page_;
        target_ov = desired_overlay_;
        xSemaphoreGive(cmd_mutex_);
    }

    if (flags & PENDING_EXIT_SAVER) {
        DestroyScreenSaverViewInternal();
        current_app_.store(app_before_screensaver_, std::memory_order_release);
        desired_app_ = app_before_screensaver_;
        desired_sub_page_ = sub_page_before_screensaver_;
        target_app = app_before_screensaver_;
        target_sub = sub_page_before_screensaver_;
        flags |= PENDING_STAGE_REBUILD | PENDING_STATUS_UPDATE;
        BleCompanionService::GetInstance().BroadcastStatus();
    }

    if (flags & PENDING_ENTER_SAVER) {
        current_overlay_ = OsOverlay::NONE;
        RebuildOverlayInternal();
        BuildScreenSaverViewInternal();
        current_app_.store(OsAppId::SCREENSAVER, std::memory_order_release);
        BleCompanionService::GetInstance().BroadcastStatus();
        return;
    }

    if (flags & PENDING_SAVER_TICK) {
        if (current_app_.load(std::memory_order_acquire) == OsAppId::SCREENSAVER) {
            GifManager::GetInstance().TickInternal(static_cast<uint32_t>(esp_timer_get_time() / 1000ULL));
        }
    }

    if (flags & PENDING_THEME_UPDATE) {
        RebuildShellColorsInternal();
    }

    if (flags & PENDING_STAGE_REBUILD) {
        if (target_app != OsAppId::SCREENSAVER) {
            DestroyScreenSaverViewInternal();
        }
        current_app_.store(target_app, std::memory_order_release);
        current_sub_page_ = target_sub;
        RebuildStageInternal();
        BleCompanionService::GetInstance().BroadcastStatus();
    }

    if (flags & PENDING_OVERLAY_UPDATE) {
        current_overlay_ = target_ov;
        RebuildOverlayInternal();
    }

    if (flags & PENDING_STATUS_UPDATE) {
        UpdateStatusBarInternal();
    }

    if (display_ != nullptr) {
        if (lv_obj_t* yt = display_->GetYoutubeOverlay()) {
            lv_obj_move_foreground(yt);
        }
    }
}

void SmartOsManager::RebuildShellColorsInternal() {
    if (display_ != nullptr) {
        if (lv_display_t* lv_disp = display_->GetLvDisplay()) {
            lv_display_rotation_t target_rot =
                static_cast<lv_display_rotation_t>(screen_rotation_.load(std::memory_order_relaxed) & 3u);
            if (lv_display_get_rotation(lv_disp) != target_rot) {
                lv_display_set_rotation(lv_disp, target_rot);
            }
        }
    }
    const int sw = ScrW();
    const int sh = ScrH();
    if (os_root_ != nullptr) {
        lv_obj_set_size(os_root_, sw, sh);
        lv_obj_set_style_bg_color(os_root_, lv_color_hex(BgHex()), 0);
    }
    if (status_bar_ != nullptr) {
        lv_obj_set_size(status_bar_, sw, 22);
        lv_obj_set_style_bg_color(status_bar_, lv_color_hex(BarBgHex()), 0);
        lv_obj_set_style_border_color(status_bar_, lv_color_hex(BorderHex()), 0);
    }
    if (sb_time_lbl_ != nullptr) {
        lv_obj_set_style_text_color(sb_time_lbl_, lv_color_hex(TextPrimaryHex()), 0);
    }
    if (sb_center_lbl_ != nullptr) {
        lv_obj_set_width(sb_center_lbl_, sw == 240 ? 64 : 132);
        lv_obj_align(sb_center_lbl_, LV_ALIGN_CENTER, 4, 0);
        lv_obj_set_style_text_color(sb_center_lbl_, lv_color_hex(TextSecondaryHex()), 0);
    }
    if (sb_batt_pct_lbl_ != nullptr) {
        lv_obj_align(sb_batt_pct_lbl_, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_text_color(sb_batt_pct_lbl_, lv_color_hex(TextPrimaryHex()), 0);
    }
    if (sb_batt_icon_lbl_ != nullptr) {
        lv_obj_align(sb_batt_icon_lbl_, LV_ALIGN_RIGHT_MID, -38, 0);
    }
    if (sb_wifi_lbl_ != nullptr) {
        lv_obj_align(sb_wifi_lbl_, LV_ALIGN_RIGHT_MID, -58, 0);
    }
    if (nav_bar_ != nullptr) {
        lv_obj_set_size(nav_bar_, sw, 34);
        lv_obj_set_pos(nav_bar_, 0, sh - 34);
        lv_obj_set_style_bg_color(nav_bar_, lv_color_hex(BarBgHex()), 0);
        lv_obj_set_style_border_color(nav_bar_, lv_color_hex(BorderHex()), 0);
        lv_obj_t* btns[] = {nav_btn_back_, nav_btn_home_, nav_btn_recent_};
        for (lv_obj_t* b : btns) {
            if (b != nullptr) {
                lv_obj_set_size(b, (sw - 24) / 3, 30);
                lv_obj_t* lbl = lv_obj_get_child(b, 0);
                if (lbl != nullptr) {
                    lv_obj_set_style_text_color(lbl, lv_color_hex(TextPrimaryHex()), 0);
                }
            }
        }
    }
}

void SmartOsManager::BuildStatusBarInternal(lv_obj_t* root) {
    const int sw = ScrW();
    status_bar_ = lv_obj_create(root);
    lv_obj_set_size(status_bar_, sw, 22);
    lv_obj_set_pos(status_bar_, 0, 0);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_color(status_bar_, lv_color_hex(BarBgHex()), 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(status_bar_, 1, 0);
    lv_obj_set_style_border_side(status_bar_, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(status_bar_, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_pad_hor(status_bar_, 8, 0);
    lv_obj_set_style_pad_ver(status_bar_, 0, 0);
    lv_obj_clear_flag(status_bar_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(status_bar_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(
        status_bar_,
        [](lv_event_t* e) {
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            if (self->current_overlay_ == OsOverlay::QUICK_SETTINGS) {
                self->CloseOverlays();
            } else {
                self->OpenQuickSettings(false);
            }
        },
        LV_EVENT_CLICKED, this);

    // Left: Time + Unread Notification icon
    sb_time_lbl_ = lv_label_create(status_bar_);
    lv_obj_align(sb_time_lbl_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_text_color(sb_time_lbl_, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(sb_time_lbl_, "12:00");

    sb_notif_lbl_ = lv_label_create(status_bar_);
    lv_obj_align(sb_notif_lbl_, LV_ALIGN_LEFT_MID, 44, 0);
    if (const lv_font_t* icf = display_->GetIconFont()) {
        lv_obj_set_style_text_font(sb_notif_lbl_, icf, 0);
    }
    lv_obj_set_style_text_color(sb_notif_lbl_, lv_color_hex(0xF59E0B), 0);
    lv_label_set_text(sb_notif_lbl_, MATERIAL_SYMBOLS_NOTIFICATIONS);

    // Center: Active summary / IP
    sb_center_lbl_ = lv_label_create(status_bar_);
    lv_obj_set_width(sb_center_lbl_, sw == 240 ? 64 : 132);
    lv_label_set_long_mode(sb_center_lbl_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(sb_center_lbl_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(sb_center_lbl_, LV_ALIGN_CENTER, 4, 0);
    lv_obj_set_style_text_color(sb_center_lbl_, lv_color_hex(TextSecondaryHex()), 0);
    lv_label_set_text(sb_center_lbl_, "Smart OS");

    // Right: WiFi icon + Battery icon + %
    sb_batt_pct_lbl_ = lv_label_create(status_bar_);
    lv_obj_align(sb_batt_pct_lbl_, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_text_color(sb_batt_pct_lbl_, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(sb_batt_pct_lbl_, "100%");

    sb_batt_icon_lbl_ = lv_label_create(status_bar_);
    lv_obj_align(sb_batt_icon_lbl_, LV_ALIGN_RIGHT_MID, -38, 0);
    if (const lv_font_t* icf = display_->GetIconFont()) {
        lv_obj_set_style_text_font(sb_batt_icon_lbl_, icf, 0);
    }
    lv_obj_set_style_text_color(sb_batt_icon_lbl_, lv_color_hex(0x10B981), 0);
    lv_label_set_text(sb_batt_icon_lbl_, MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_FULL);

    sb_wifi_lbl_ = lv_label_create(status_bar_);
    lv_obj_align(sb_wifi_lbl_, LV_ALIGN_RIGHT_MID, -58, 0);
    if (const lv_font_t* icf = display_->GetIconFont()) {
        lv_obj_set_style_text_font(sb_wifi_lbl_, icf, 0);
    }
    lv_obj_set_style_text_color(sb_wifi_lbl_, lv_color_hex(AccentHex()), 0);
    lv_label_set_text(sb_wifi_lbl_, MATERIAL_SYMBOLS_WIFI_OFF);
}

void SmartOsManager::BuildNavBarInternal(lv_obj_t* root) {
    const int sw = ScrW();
    const int sh = ScrH();
    nav_bar_ = lv_obj_create(root);
    lv_obj_set_size(nav_bar_, sw, 34);
    lv_obj_set_pos(nav_bar_, 0, sh - 34);
    lv_obj_set_style_radius(nav_bar_, 0, 0);
    lv_obj_set_style_bg_color(nav_bar_, lv_color_hex(BarBgHex()), 0);
    lv_obj_set_style_bg_opa(nav_bar_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(nav_bar_, 1, 0);
    lv_obj_set_style_border_side(nav_bar_, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(nav_bar_, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_pad_all(nav_bar_, 0, 0);
    lv_obj_set_flex_flow(nav_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(nav_bar_, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(nav_bar_, LV_OBJ_FLAG_SCROLLABLE);

    auto make_nav_btn = [&](const char* sym, lv_event_cb_t cb) -> lv_obj_t* {
        lv_obj_t* btn = lv_button_create(nav_bar_);
        lv_obj_set_size(btn, (sw - 24) / 3, 30);
        lv_obj_set_style_radius(btn, 15, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(AccentHex()), LV_STATE_PRESSED);
        lv_obj_set_style_bg_opa(btn, LV_OPA_20, LV_STATE_PRESSED);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_border_width(btn, 0, 0);

        lv_obj_t* lbl = lv_label_create(btn);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(lbl, icf, 0);
        }
        lv_obj_set_style_text_color(lbl, lv_color_hex(TextPrimaryHex()), 0);
        lv_label_set_text(lbl, sym);
        lv_obj_center(lbl);
        lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, this);
        return btn;
    };

    nav_btn_back_ = make_nav_btn(MATERIAL_SYMBOLS_ARROW_BACK, [](lv_event_t* e) {
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NavigateBack();
    });

    nav_btn_home_ = make_nav_btn(MATERIAL_SYMBOLS_HOME, [](lv_event_t* e) {
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NavigateHome();
    });

    nav_btn_recent_ = make_nav_btn(MATERIAL_SYMBOLS_EDIT_SQUARE, [](lv_event_t* e) {
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->ToggleRecentApps();
    });
}

void SmartOsManager::RebuildStageInternal() {
    if (stage_ == nullptr || display_ == nullptr) {
        return;
    }

    home_clock_lbl_ = nullptr;
    home_date_lbl_ = nullptr;
    home_net_lbl_ = nullptr;
    home_sub_lbl_ = nullptr;
    music_song_lbl_ = nullptr;
    music_sub_lbl_ = nullptr;
    music_time_lbl_ = nullptr;
    music_prog_bar_ = nullptr;
    settings_kb_ = nullptr;

    lv_obj_clean(stage_);

    OsAppId app = current_app_.load(std::memory_order_acquire);
    if (app != OsAppId::MUSIC) {
        if (music_cover_buf_ != nullptr) {
            heap_caps_free(music_cover_buf_);
            music_cover_buf_ = nullptr;
        }
        music_cover_song_.clear();
    }
    if (app != OsAppId::SETTINGS || current_sub_page_ != 3) {
        wp_preview_id_.clear();
        if (wp_preview_buf_ != nullptr) {
            heap_caps_free(wp_preview_buf_);
            wp_preview_buf_ = nullptr;
        }
    }
    if (app != OsAppId::SETTINGS || current_sub_page_ != 5) {
        reboot_confirm_armed_ = false;
    }
    if (app != OsAppId::NAVIGATION) {
        if (map_canvas_buf_ != nullptr) {
            heap_caps_free(map_canvas_buf_);
            map_canvas_buf_ = nullptr;
        }
    }

    if (app == OsAppId::ROBOT_FACE) {
        if (wallpaper_bg_img_ != nullptr) {
            lv_obj_add_flag(wallpaper_bg_img_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_add_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(stage_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(nav_bar_, LV_OBJ_FLAG_HIDDEN);
        display_->SetRobotFaceVisible(true);
        lv_obj_move_foreground(nav_bar_);
        return;
    }

    display_->SetRobotFaceVisible(false);
    lv_obj_clear_flag(os_root_, LV_OBJ_FLAG_HIDDEN);
    const int sw = ScrW();
    const int sh = ScrH();
    if (app == OsAppId::NAVIGATION && current_sub_page_ == 0) {
        // Full-Screen Map Mode
        lv_obj_add_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(nav_bar_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(stage_, 0, 0);
        lv_obj_set_size(stage_, sw, sh);
    } else {
        lv_obj_clear_flag(status_bar_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(nav_bar_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(stage_, 0, 22);
        lv_obj_set_size(stage_, sw, StageH());
    }
    lv_obj_clear_flag(stage_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(os_root_);

    if (wallpaper_bg_img_ != nullptr) {
        const lv_image_dsc_t* wp = (app == OsAppId::HOME)
                                       ? WallpaperManager::GetInstance().GetActiveImageDsc()
                                       : nullptr;
        if (wp != nullptr) {
            lv_image_set_src(wallpaper_bg_img_, wp);
            lv_obj_clear_flag(wallpaper_bg_img_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(wallpaper_bg_img_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    switch (app) {
        case OsAppId::HOME:
            BuildHomeViewInternal(stage_);
            break;
        case OsAppId::MUSIC:
            BuildMusicQuickViewInternal(stage_);
            break;
        case OsAppId::YOUTUBE:
            BuildYoutubeAppViewInternal(stage_);
            break;
        case OsAppId::SETTINGS:
            BuildSettingsSummaryViewInternal(stage_);
            break;
        case OsAppId::NAVIGATION:
            BuildNavigationPlaceholderViewInternal(stage_);
            break;
        default:
            BuildHomeViewInternal(stage_);
            break;
    }

    if (transitions_enabled_.load(std::memory_order_relaxed)) {
        static const uint16_t kAnimDurs[] = {110, 190, 300};
        uint8_t sp = std::min<uint8_t>(anim_speed_.load(std::memory_order_relaxed), 2);
        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, stage_);
        lv_anim_set_values(&a, LV_OPA_40, LV_OPA_COVER);
        lv_anim_set_duration(&a, kAnimDurs[sp]);
        lv_anim_set_exec_cb(&a, [](void* var, int32_t v) {
            lv_obj_set_style_opa(static_cast<lv_obj_t*>(var), static_cast<lv_opa_t>(v), 0);
        });
        lv_anim_start(&a);
    } else {
        lv_obj_set_style_opa(stage_, LV_OPA_COVER, 0);
    }

    UpdateStatusBarInternal();
}

void SmartOsManager::BuildHomeViewInternal(lv_obj_t* parent) {
    const bool has_wp = WallpaperManager::GetInstance().HasActiveWallpaper();
    const lv_opa_t card_opa = has_wp ? LV_OPA_80 : (IsDarkMode() ? LV_OPA_COVER : LV_OPA_90);
    const int sw = ScrW();
    const bool portrait = (sw == 240);

    // 1. Hero Clock & Device Card (Light Glassmorphism)
    lv_obj_t* hero = lv_obj_create(parent);
    lv_obj_set_size(hero, sw - 14, 64);
    lv_obj_set_pos(hero, 7, 4);
    lv_obj_set_style_radius(hero, 14, 0);
    lv_obj_set_style_bg_color(hero, lv_color_hex(CardHex()), 0);
    lv_obj_set_style_bg_opa(hero, card_opa, 0);
    lv_obj_set_style_border_width(hero, 1, 0);
    lv_obj_set_style_border_color(hero, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_pad_hor(hero, 10, 0);
    lv_obj_set_style_pad_ver(hero, 4, 0);
    lv_obj_clear_flag(hero, LV_OBJ_FLAG_SCROLLABLE);

    home_clock_lbl_ = lv_label_create(hero);
    lv_obj_set_style_text_font(home_clock_lbl_, &os_clock_font_36, 0);
    lv_obj_set_style_text_color(home_clock_lbl_, lv_color_hex(AccentHex()), 0);
    lv_obj_align(home_clock_lbl_, LV_ALIGN_TOP_LEFT, 0, -6);
    lv_label_set_text(home_clock_lbl_, "12:00");

    home_date_lbl_ = lv_label_create(hero);
    lv_obj_set_width(home_date_lbl_, portrait ? 102 : 132);
    lv_label_set_long_mode(home_date_lbl_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(home_date_lbl_, lv_color_hex(TextSecondaryHex()), 0);
    lv_obj_align(home_date_lbl_, LV_ALIGN_BOTTOM_LEFT, 2, 2);
    lv_label_set_text(home_date_lbl_, "Thứ Sáu, 06/11");

    // Right side of Hero Card: Network Status (No IP shown on Home) + Quick AI Voice Button
    home_net_lbl_ = lv_label_create(hero);
    lv_obj_set_width(home_net_lbl_, portrait ? 76 : 116);
    lv_label_set_long_mode(home_net_lbl_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(home_net_lbl_, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(home_net_lbl_, lv_color_hex(0x059669), 0);
    lv_obj_align(home_net_lbl_, LV_ALIGN_TOP_RIGHT, -42, 1);
    lv_label_set_text(home_net_lbl_, "● Đang kết nối...");

    home_sub_lbl_ = lv_label_create(hero);
    lv_obj_set_width(home_sub_lbl_, portrait ? 76 : 106);
    lv_label_set_long_mode(home_sub_lbl_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(home_sub_lbl_, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(home_sub_lbl_, lv_color_hex(TextSecondaryHex()), 0);
    lv_obj_align(home_sub_lbl_, LV_ALIGN_BOTTOM_RIGHT, -42, 2);
    lv_label_set_text(home_sub_lbl_, "▲ Mở kho App");

    // Quick AI Voice Trigger button on Hero Card
    lv_obj_t* ai_btn = lv_button_create(hero);
    lv_obj_set_size(ai_btn, 36, 48);
    lv_obj_align(ai_btn, LV_ALIGN_RIGHT_MID, 2, 0);
    lv_obj_set_style_radius(ai_btn, 10, 0);
    lv_obj_set_style_bg_color(ai_btn, lv_color_hex(AccentHex()), 0);
    lv_obj_set_style_shadow_width(ai_btn, 0, 0);
    lv_obj_t* ai_ic = lv_label_create(ai_btn);
    if (const lv_font_t* icf = display_->GetIconFont()) {
        lv_obj_set_style_text_font(ai_ic, icf, 0);
    }
    lv_obj_set_style_text_color(ai_ic, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(ai_ic, MATERIAL_SYMBOLS_MIC);
    lv_obj_center(ai_ic);
    lv_obj_add_event_cb(
        ai_btn,
        [](lv_event_t* e) {
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            self->LaunchApp(OsAppId::ROBOT_FACE, 0);
            MusicPlayer::GetInstance().Stop();
            Application::GetInstance().Schedule([]() { Application::GetInstance().ToggleChatState(); });
        },
        LV_EVENT_CLICKED, this);

    // 2. 6-App Shortcut Grid (3x2 in Landscape, 2x3 in Portrait)
    const int cols = portrait ? 2 : 3;
    const int cw = portrait ? 110 : 98;
    const int ch = portrait ? 56 : 52;
    for (size_t i = 0; i < 6; ++i) {
        const auto& desc = kDrawerApps[i];
        int col = static_cast<int>(i % cols);
        int row = static_cast<int>(i / cols);
        int x = 7 + col * (cw + 6);
        int y = 73 + row * (ch + 5);

        lv_obj_t* card = lv_button_create(parent);
        lv_obj_set_size(card, cw, ch);
        lv_obj_set_pos(card, x, y);
        lv_obj_set_style_radius(card, 12, 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(CardHex()), 0);
        lv_obj_set_style_bg_opa(card, card_opa, 0);
        lv_obj_set_style_bg_color(card, lv_color_hex(CardAltHex()), LV_STATE_PRESSED);
        lv_obj_set_style_border_width(card, 1, 0);
        lv_obj_set_style_border_color(card, lv_color_hex(BorderHex()), 0);
        lv_obj_set_style_shadow_width(card, 0, 0);
        lv_obj_set_style_pad_hor(card, 4, 0);
        lv_obj_set_style_pad_ver(card, 4, 0);

        // Colored icon squircle
        lv_obj_t* badge = lv_obj_create(card);
        lv_obj_set_size(badge, 24, 24);
        lv_obj_align(badge, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(badge, 7, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(desc.badge_hex), 0);
        lv_obj_set_style_border_width(badge, 0, 0);
        lv_obj_set_style_pad_all(badge, 0, 0);
        lv_obj_clear_flag(badge, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

        lv_obj_t* ic = lv_label_create(badge);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(ic, icf, 0);
        }
        lv_obj_set_style_text_color(ic, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_text(ic, desc.icon_utf8);
        lv_obj_center(ic);

        lv_obj_t* title = lv_label_create(card);
        lv_obj_set_width(title, cw - 33);
        lv_label_set_long_mode(title, LV_LABEL_LONG_CLIP);
        lv_obj_align(title, LV_ALIGN_LEFT_MID, 26, 0);
        lv_obj_set_style_text_color(title, lv_color_hex(TextPrimaryHex()), 0);
        lv_label_set_text(title, desc.title);

        uintptr_t packed = PackActionArg(desc.app_id, desc.sub_page);
        lv_obj_add_event_cb(
            card,
            [](lv_event_t* e) {
                OsAppId aid;
                int sub;
                UnpackActionArg(lv_event_get_user_data(e), aid, sub);
                SmartOsManager::GetInstance().LaunchApp(aid, sub);
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(packed));
    }
}

namespace {

static lv_obj_t* CreateSettingsListCard(lv_obj_t* parent, uint32_t card_hex, uint32_t border_hex) {
    auto& os = SmartOsManager::GetInstance();
    lv_obj_t* list = lv_obj_create(parent);
    lv_obj_set_size(list, os.ScrW() - 12, os.StageH() - 8);
    lv_obj_set_pos(list, 6, 4);
    lv_obj_set_style_radius(list, 12, 0);
    lv_obj_set_style_bg_color(list, lv_color_hex(card_hex), 0);
    lv_obj_set_style_border_width(list, 1, 0);
    lv_obj_set_style_border_color(list, lv_color_hex(border_hex), 0);
    lv_obj_set_style_pad_all(list, 8, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(list, 5, 0);
    return list;
}

static lv_obj_t* CreateSettingsBtn(lv_obj_t* parent, int w, int h, uint32_t bg_hex, const char* txt,
                                   lv_event_cb_t cb, void* user_data) {
    lv_obj_t* b = lv_button_create(parent);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_bg_color(b, lv_color_hex(bg_hex), 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_pad_hor(b, 4, 0);
    lv_obj_t* l = lv_label_create(b);
    lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    if (cb != nullptr) {
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user_data);
    }
    return b;
}

static lv_obj_t* CreateSettingsRow(lv_obj_t* parent, int h) {
    lv_obj_t* r = lv_obj_create(parent);
    lv_obj_set_size(r, SmartOsManager::GetInstance().ScrW() - 34, h);
    lv_obj_set_style_bg_opa(r, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(r, 0, 0);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_set_flex_flow(r, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
    return r;
}

static void AddSettingsSubHeader(lv_obj_t* list, const char* title, uint32_t accent_hex, SmartOsManager* self) {
    lv_obj_t* row = CreateSettingsRow(list, 28);
    CreateSettingsBtn(
        row, 58, 26, 0x475569, "< Mục",
        [](lv_event_t* e) {
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::SETTINGS, 0);
        },
        self);
    lv_obj_t* hdr = lv_label_create(row);
    lv_obj_set_width(hdr, 218);
    lv_label_set_long_mode(hdr, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(hdr, lv_color_hex(accent_hex), 0);
    lv_label_set_text(hdr, title);
}

struct StrCbCtx {
    SmartOsManager* os = nullptr;
    std::string val;
    int extra = 0;
};

static void AttachStrCtxCleanup(lv_obj_t* obj, StrCbCtx* ctx) {
    lv_obj_add_event_cb(
        obj,
        [](lv_event_t* e) { delete static_cast<StrCbCtx*>(lv_event_get_user_data(e)); },
        LV_EVENT_DELETE, ctx);
}

struct InputBoxCtx {
    SmartOsManager* os = nullptr;
    lv_obj_t* ta = nullptr;
};

}  // namespace

void SmartOsManager::BuildMusicQuickViewInternal(lv_obj_t* parent) {
    auto& mp = MusicPlayer::GetInstance();

    // Sub-page 2: Search Song in SD Library with Touch Keyboard
    if (current_sub_page_ == 2) {
        lv_obj_t* card = CreateSettingsListCard(parent, 0x121212, 0x282828);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* top = CreateSettingsRow(card, 28);
        lv_obj_t* lbl = lv_label_create(top);
        lv_obj_set_width(lbl, 152);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0x1DB954), 0);
        lv_label_set_text(lbl, "Tìm nhạc trong thẻ SD");

        lv_obj_t* ta = lv_textarea_create(card);
        lv_obj_set_size(ta, 286, 30);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_placeholder_text(ta, "Nhập tên bài hát / ca sĩ...");
        lv_textarea_set_text(ta, music_search_query_.c_str());
        lv_obj_set_style_bg_color(ta, lv_color_hex(0x282828), 0);
        lv_obj_set_style_text_color(ta, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_border_color(ta, lv_color_hex(0x1DB954), 0);

        auto* ictx = new InputBoxCtx{this, ta};
        lv_obj_add_event_cb(ta, [](lv_event_t* e) { delete static_cast<InputBoxCtx*>(lv_event_get_user_data(e)); },
                            LV_EVENT_DELETE, ictx);

        CreateSettingsBtn(
            top, 62, 26, 0x1DB954, "Lọc",
            [](lv_event_t* e) {
                auto* c = static_cast<InputBoxCtx*>(lv_event_get_user_data(e));
                const char* q = lv_textarea_get_text(c->ta);
                c->os->music_search_query_ = q ? q : "";
                c->os->LaunchApp(OsAppId::MUSIC, 1);
            },
            ictx);
        CreateSettingsBtn(
            top, 56, 26, 0x535353, "Tất cả",
            [](lv_event_t* e) {
                auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
                s->music_search_query_.clear();
                s->LaunchApp(OsAppId::MUSIC, 1);
            },
            this);

        settings_kb_ = CreateCompactTouchKeyboard(parent, ta, true, &settings_kb_);
        return;
    }

    // Sub-page 1: Spotify-Style Scrollable SD Library Tracklist
    if (current_sub_page_ == 1) {
        lv_obj_t* list = CreateSettingsListCard(parent, 0x121212, 0x282828);
        auto songs = mp.GetSongList();

        lv_obj_t* top = CreateSettingsRow(list, 28);
        CreateSettingsBtn(
            top, 64, 26, 0x282828, "< Phát",
            [](lv_event_t* e) {
                static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::MUSIC, 0);
            },
            this);
        char hdr_buf[48];
        snprintf(hdr_buf, sizeof(hdr_buf), "Nhạc (%d)", static_cast<int>(songs.size()));
        lv_obj_t* hdr = lv_label_create(top);
        lv_obj_set_style_text_color(hdr, lv_color_hex(0x1DB954), 0);
        lv_label_set_text(hdr, hdr_buf);
        lv_obj_set_width(hdr, 72);
        lv_label_set_long_mode(hdr, LV_LABEL_LONG_CLIP);

        CreateSettingsBtn(
            top, 46, 26, 0x1DB954, "Tìm",
            [](lv_event_t* e) {
                static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::MUSIC, 2);
            },
            this);
        CreateSettingsBtn(
            top, 52, 26, 0x282828, "Quét",
            [](lv_event_t* e) {
                MusicPlayer::GetInstance().InvalidateCache();
                MusicPlayer::GetInstance().GetSongList();
                static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
            },
            this);

        if (songs.empty()) {
            lv_obj_t* emp = lv_label_create(list);
            lv_obj_set_width(emp, 286);
            lv_obj_set_style_text_color(emp, lv_color_hex(0xB3B3B3), 0);
            lv_label_set_text(emp, "Không tìm thấy bài hát (.mp3/.wav) trên thẻ nhớ SD.");
            return;
        }

        std::string q_low = ToLowerAscii(music_search_query_);
        std::string cur_song = mp.GetCurrentSong();
        int shown = 0;
        for (size_t i = 0; i < songs.size(); ++i) {
            std::string title = SesameFaceDisplay::SanitizeText(
                songs[i].title.empty() ? songs[i].name : songs[i].title);
            std::string artist = SesameFaceDisplay::SanitizeText(
                songs[i].artist.empty() ? "Thẻ nhớ SD" : songs[i].artist);
            if (!q_low.empty()) {
                std::string hay = ToLowerAscii(title + " " + artist + " " + songs[i].name);
                if (hay.find(q_low) == std::string::npos) continue;
            }
            shown++;
            bool active = (!cur_song.empty() && (cur_song == songs[i].name || cur_song == songs[i].path));

            lv_obj_t* row = lv_obj_create(list);
            lv_obj_set_size(row, 286, 52);
            lv_obj_set_style_radius(row, 8, 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(active ? 0x1A2E22 : 0x181818), 0);
            lv_obj_set_style_bg_color(row, lv_color_hex(0x1DB954), LV_STATE_PRESSED);
            lv_obj_set_style_border_width(row, 1, 0);
            lv_obj_set_style_border_color(row, lv_color_hex(active ? 0x1DB954 : 0x282828), 0);
            lv_obj_set_style_pad_hor(row, 6, 0);
            lv_obj_set_style_pad_ver(row, 2, 0);
            lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);

            char t1_buf[128];
            snprintf(t1_buf, sizeof(t1_buf), "%u. %s", static_cast<unsigned>(i + 1), title.c_str());
            lv_obj_t* t1 = lv_label_create(row);
            lv_obj_set_width(t1, 224);
            lv_label_set_long_mode(t1, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(t1, lv_color_hex(active ? 0x1DB954 : 0xFFFFFF), 0);
            lv_label_set_text(t1, t1_buf);
            lv_obj_align(t1, LV_ALIGN_TOP_LEFT, 0, 0);

            int dur = songs[i].duration_sec;
            char t2_buf[128];
            snprintf(t2_buf, sizeof(t2_buf), "%s • %s • %d:%02d",
                     artist.c_str(),
                     songs[i].album.empty() ? "SD Music" : songs[i].album.c_str(),
                     dur / 60, dur % 60);
            lv_obj_t* t2 = lv_label_create(row);
            lv_obj_set_width(t2, 268);
            lv_label_set_long_mode(t2, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(t2, lv_color_hex(0xB3B3B3), 0);
            lv_label_set_text(t2, t2_buf);
            lv_obj_align(t2, LV_ALIGN_BOTTOM_LEFT, 0, 0);

            auto* ctx = new StrCbCtx{this, songs[i].name, static_cast<int>(i)};
            lv_obj_add_event_cb(
                row,
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    MusicPlayer::GetInstance().PlayIndex(c->extra);
                    c->os->LaunchApp(OsAppId::MUSIC, 0);
                },
                LV_EVENT_CLICKED, ctx);
            AttachStrCtxCleanup(row, ctx);
        }
        if (shown == 0) {
            lv_obj_t* emp = lv_label_create(list);
            lv_obj_set_width(emp, 286);
            lv_obj_set_style_text_color(emp, lv_color_hex(0xB3B3B3), 0);
            lv_label_set_text(emp, "Không có bài hát khớp từ khóa tìm kiếm.");
        }
        return;
    }

    // Sub-page 0: Spotify Dark Mode Now Playing View (#121212 surface, #1DB954 Spotify Green)
    lv_obj_t* card = lv_obj_create(parent);
    lv_obj_set_size(card, 308, 176);
    lv_obj_set_pos(card, 6, 4);
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_bg_color(card, lv_color_hex(0x121212), 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_hex(0x282828), 0);
    lv_obj_set_style_pad_all(card, 8, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

    // 1. Top utility row: Thư viện | Tìm | Shuffle/Repeat | Vol- | Vol+
    lv_obj_t* top_row = CreateSettingsRow(card, 24);
    lv_obj_set_pos(top_row, 2, 0);
    CreateSettingsBtn(
        top_row, 68, 22, 0x1DB954, "Thư viện",
        [](lv_event_t* e) {
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::MUSIC, 1);
        },
        this);
    CreateSettingsBtn(
        top_row, 42, 22, 0x282828, "Tìm",
        [](lv_event_t* e) {
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::MUSIC, 2);
        },
        this);

    static const char* const kRepLabels[] = {"Lặp:Tất", "Lặp:1 bài", "Trộn bài", "1 lượt"};
    int rep_idx = static_cast<int>(mp.GetRepeatMode());
    if (rep_idx < 0 || rep_idx > 3) rep_idx = 0;
    CreateSettingsBtn(
        top_row, 68, 22, (rep_idx == 2 || rep_idx == 1) ? 0x1DB954 : 0x282828, kRepLabels[rep_idx],
        [](lv_event_t* e) {
            auto& m = MusicPlayer::GetInstance();
            int nxt = (static_cast<int>(m.GetRepeatMode()) + 1) % 4;
            m.SetRepeatMode(static_cast<RepeatMode>(nxt));
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);

    CreateSettingsBtn(
        top_row, 44, 22, 0x282828, "Vol-",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetVolume(s->GetVolume() - 10);
            s->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        top_row, 44, 22, 0x282828, "Vol+",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetVolume(s->GetVolume() + 10);
            s->NotifyStageUpdated();
        },
        this);

    // 2. Album Art (44x44) + Song Title, Artist & Album Metadata
    std::string cur = mp.GetCurrentSong();
    std::string base_name = cur;
    size_t sl_pos = base_name.find_last_of('/');
    if (sl_pos != std::string::npos) base_name = base_name.substr(sl_pos + 1);

    bool has_cover = false;
    if (!base_name.empty()) {
        if (music_cover_song_ == base_name && music_cover_buf_ != nullptr) {
            has_cover = true;
        } else {
            std::string stem = base_name;
            size_t dot = stem.find_last_of('.');
            if (dot != std::string::npos) stem = stem.substr(0, dot);
            const std::string cands[] = {
                "/sdcard/music/" + stem + ".jpg",
                "/sdcard/music/" + stem + ".png",
                "/sdcard/music/cover.jpg",
                "/sdcard/music/cover.png"
            };
            for (const auto& cp : cands) {
                struct stat st{};
                if (stat(cp.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                    if (music_cover_buf_ == nullptr) {
                        music_cover_buf_ = static_cast<uint16_t*>(
                            heap_caps_malloc(44 * 44 * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                    }
                    if (music_cover_buf_ != nullptr &&
                        WallpaperManager::DecodeImageFileToThumb(cp, music_cover_buf_, 44, 44)) {
                        std::memset(&music_cover_dsc_, 0, sizeof(music_cover_dsc_));
                        music_cover_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
                        music_cover_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
                        music_cover_dsc_.header.w = 44;
                        music_cover_dsc_.header.h = 44;
                        music_cover_dsc_.header.stride = 44 * sizeof(uint16_t);
                        music_cover_dsc_.data_size = 44 * 44 * sizeof(uint16_t);
                        music_cover_dsc_.data = reinterpret_cast<const uint8_t*>(music_cover_buf_);
                        music_cover_song_ = base_name;
                        has_cover = true;
                    }
                    break;
                }
            }
        }
    }

    if (has_cover && music_cover_buf_ != nullptr) {
        lv_obj_t* cov = lv_image_create(card);
        lv_obj_set_pos(cov, 4, 30);
        lv_image_set_src(cov, &music_cover_dsc_);
    } else {
        lv_obj_t* cov_box = lv_obj_create(card);
        lv_obj_set_size(cov_box, 44, 44);
        lv_obj_set_pos(cov_box, 4, 30);
        lv_obj_set_style_radius(cov_box, 10, 0);
        lv_obj_set_style_bg_color(cov_box, lv_color_hex(0x1DB954), 0);
        lv_obj_set_style_border_width(cov_box, 0, 0);
        lv_obj_clear_flag(cov_box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t* ic = lv_label_create(cov_box);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(ic, icf, 0);
        }
        lv_obj_set_style_text_color(ic, lv_color_hex(0x000000), 0);
        lv_label_set_text(ic, MATERIAL_SYMBOLS_MUSIC_NOTE);
        lv_obj_center(ic);
    }

    music_song_lbl_ = lv_label_create(card);
    lv_obj_set_width(music_song_lbl_, 232);
    lv_label_set_long_mode(music_song_lbl_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(music_song_lbl_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(music_song_lbl_, 56, 30);
    std::string song_disp = base_name.empty() ? "Chọn bài hát từ Thư viện SD" : SesameFaceDisplay::SanitizeText(base_name);
    size_t dot_ext = song_disp.find_last_of('.');
    if (dot_ext != std::string::npos && dot_ext > 0) song_disp = song_disp.substr(0, dot_ext);
    lv_label_set_text(music_song_lbl_, song_disp.c_str());

    music_sub_lbl_ = lv_label_create(card);
    lv_obj_set_width(music_sub_lbl_, 152);
    lv_label_set_long_mode(music_sub_lbl_, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(music_sub_lbl_, lv_color_hex(0xB3B3B3), 0);
    lv_obj_set_pos(music_sub_lbl_, 56, 52);
    std::string cur_artist = SesameFaceDisplay::SanitizeText(mp.GetCurrentArtist());
    char sub_txt[96];
    snprintf(sub_txt, sizeof(sub_txt), "%s • Âm %d%%",
             cur_artist.empty() ? "Spotify SD" : cur_artist.c_str(),
             GetVolume());
    lv_label_set_text(music_sub_lbl_, sub_txt);

    music_time_lbl_ = lv_label_create(card);
    lv_obj_set_width(music_time_lbl_, 78);
    lv_obj_set_style_text_align(music_time_lbl_, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_color(music_time_lbl_, lv_color_hex(0x1DB954), 0);
    lv_obj_set_pos(music_time_lbl_, 210, 52);
    int el_s = mp.GetElapsedSec();
    int tot_s = mp.GetTotalDurationSec();
    char t_init[32];
    snprintf(t_init, sizeof(t_init), "%d:%02d / %d:%02d", el_s / 60, el_s % 60, tot_s / 60, tot_s % 60);
    lv_label_set_text(music_time_lbl_, t_init);

    // 3. Spotify Progress bar (0..1000 permille)
    music_prog_bar_ = lv_bar_create(card);
    lv_obj_set_size(music_prog_bar_, 282, 7);
    lv_obj_set_pos(music_prog_bar_, 4, 82);
    lv_bar_set_range(music_prog_bar_, 0, 1000);
    lv_bar_set_value(music_prog_bar_, mp.GetProgressPermille(), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(music_prog_bar_, lv_color_hex(0x404040), LV_PART_MAIN);
    lv_obj_set_style_bg_color(music_prog_bar_, lv_color_hex(0x1DB954), LV_PART_INDICATOR);

    // 4. Transport Controls: Shuffle | Prev | Play/Pause (Spotify Green) | Next | Stop
    lv_obj_t* row = lv_obj_create(card);
    lv_obj_set_size(row, 286, 44);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);

    auto make_ctrl = [&](const char* sym, int w, uint32_t bg, uint32_t fg, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(row);
        lv_obj_set_size(b, w, 40);
        lv_obj_set_style_radius(b, 20, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(bg), 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_t* l = lv_label_create(b);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(l, icf, 0);
        }
        lv_obj_set_style_text_color(l, lv_color_hex(fg), 0);
        lv_label_set_text(l, sym);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
    };

    const bool is_shuf = (mp.GetRepeatMode() == RepeatMode::SHUFFLE);
    make_ctrl(MATERIAL_SYMBOLS_REFRESH, 46, is_shuf ? 0x1DB954 : 0x282828, is_shuf ? 0x000000 : 0xFFFFFF,
              [](lv_event_t* e) {
                  auto& m = MusicPlayer::GetInstance();
                  m.SetRepeatMode(m.GetRepeatMode() == RepeatMode::SHUFFLE ? RepeatMode::REPEAT_ALL : RepeatMode::SHUFFLE);
                  static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
              });
    make_ctrl(MATERIAL_SYMBOLS_SKIP_PREVIOUS, 52, 0x282828, 0xFFFFFF, [](lv_event_t* e) {
        MusicPlayer::GetInstance().Previous();
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
    });
    const bool playing_active = mp.IsPlaying() && !mp.IsPaused();
    make_ctrl(playing_active ? MATERIAL_SYMBOLS_PAUSE : MATERIAL_SYMBOLS_PLAY_ARROW,
              64, 0x1DB954, 0x000000,
              [](lv_event_t* e) {
                  auto& m = MusicPlayer::GetInstance();
                  if (m.IsPlaying()) {
                      m.TogglePause();
                  } else {
                      m.Play("", "random");
                  }
                  static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
              });
    make_ctrl(MATERIAL_SYMBOLS_SKIP_NEXT, 52, 0x282828, 0xFFFFFF, [](lv_event_t* e) {
        MusicPlayer::GetInstance().Next();
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
    });
    make_ctrl(MATERIAL_SYMBOLS_STOP, 46, 0x282828, 0xEF4444, [](lv_event_t* e) {
        MusicPlayer::GetInstance().Stop();
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
    });
}

void SmartOsManager::BuildYoutubeAppViewInternal(lv_obj_t* parent) {
    // Sub-page 1: YouTube Web Dark Mode Search Input with Touch Keyboard
    if (current_sub_page_ == 1) {
        lv_obj_t* card = CreateSettingsListCard(parent, 0x0F0F0F, 0x272727);
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* top = CreateSettingsRow(card, 28);
        lv_obj_t* lbl = lv_label_create(top);
        lv_obj_set_width(lbl, 152);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(lbl, lv_color_hex(0xFF0000), 0);
        lv_label_set_text(lbl, "▶ YouTube Search");

        lv_obj_t* ta = lv_textarea_create(card);
        lv_obj_set_size(ta, 286, 30);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_placeholder_text(ta, "Tìm kiếm trên YouTube...");
        lv_obj_set_style_bg_color(ta, lv_color_hex(0x181818), 0);
        lv_obj_set_style_text_color(ta, lv_color_hex(0xF1F1F1), 0);
        lv_obj_set_style_border_color(ta, lv_color_hex(0xFF0000), 0);

        auto* ictx = new InputBoxCtx{this, ta};
        lv_obj_add_event_cb(ta, [](lv_event_t* e) { delete static_cast<InputBoxCtx*>(lv_event_get_user_data(e)); },
                            LV_EVENT_DELETE, ictx);

        CreateSettingsBtn(
            top, 62, 26, 0xFF0000, "Tìm",
            [](lv_event_t* e) {
                auto* c = static_cast<InputBoxCtx*>(lv_event_get_user_data(e));
                const char* q = lv_textarea_get_text(c->ta);
                if (q && q[0]) {
                    c->os->TriggerYoutubeSearch(q);
                }
            },
            ictx);
        CreateSettingsBtn(
            top, 56, 26, 0x272727, "Đóng",
            [](lv_event_t* e) {
                static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::YOUTUBE, 0);
            },
            this);

        settings_kb_ = CreateCompactTouchKeyboard(parent, ta, true, &settings_kb_);
        return;
    }

    // Sub-page 0: YouTube Home Feed (Sakuga White Paper + Auto-suggested videos)
    lv_obj_t* list = CreateSettingsListCard(parent, BgHex(), BorderHex());

    // 1. Top Search & Topic Chips Bar
    lv_obj_t* act = CreateSettingsRow(list, 28);
    CreateSettingsBtn(
        act, 84, 26, AccentHex(), "🔍 Tìm kiếm",
        [](lv_event_t* e) {
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::YOUTUBE, 1);
        },
        this);

    static const struct { const char* label; const char* query; uint16_t w; } kQuickChips[] = {
        {"Đề xuất", "Lofi Chill Nhạc Trẻ V-Pop", 54},
        {"Lofi",    "Lofi Chill Học Bài",        44},
        {"V-Pop",   "Nhạc Trẻ V-Pop",            48},
        {"Remix",   "Nhạc Remix Hay",            50},
    };
    for (const auto& ch : kQuickChips) {
        auto* ctx = new StrCbCtx{this, ch.query, 0};
        lv_obj_t* b = CreateSettingsBtn(
            act, ch.w, 26, CardAltHex(), ch.label,
            [](lv_event_t* e) {
                auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                c->os->TriggerYoutubeSearch(c->val);
            },
            ctx);
        AttachStrCtxCleanup(b, ctx);
    }

    // 2. Dedicated Now Playing / Player Control Bar (Play/Pause, Stop, Vol-, Vol+)
    lv_obj_t* ctrl_row = CreateSettingsRow(list, 26);
    const bool yt_active = CompanionService::GetInstance().IsYouTubeStreamActive();
    const bool yt_paused = CompanionService::GetInstance().IsYouTubePaused();
    CreateSettingsBtn(
        ctrl_row, 84, 24, yt_paused ? 0x10B981 : 0x272727,
        yt_paused ? "▶ Tiếp tục" : "⏸ Tạm dừng",
        [](lv_event_t* e) {
            CompanionService::GetInstance().ToggleYouTubePaused();
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        ctrl_row, 68, 24, yt_active ? 0xFF0000 : 0x272727, "■ Dừng phát",
        [](lv_event_t* e) {
            CompanionService::GetInstance().StopYouTubePlayback();
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        ctrl_row, 58, 24, 0x272727, "Vol -",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetVolume(s->GetVolume() - 10);
            s->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        ctrl_row, 58, 24, 0x272727, "Vol +",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetVolume(s->GetVolume() + 10);
            s->NotifyStageUpdated();
        },
        this);

    std::vector<OsYoutubeItem> items;
    std::string status_msg;
    std::string playing_id;
    bool searching = yt_searching_.load(std::memory_order_acquire);
    if (xSemaphoreTake(cmd_mutex_, pdMS_TO_TICKS(50)) == pdTRUE) {
        items = yt_results_;
        status_msg = yt_status_msg_;
        playing_id = yt_playing_id_;
        xSemaphoreGive(cmd_mutex_);
    }

    if (items.empty() && !searching) {
        TriggerYoutubeSearch("Lofi Chill Nhạc Trẻ V-Pop");
        searching = true;
        status_msg = "Đang tải video gợi ý như YouTube...";
    } else if (status_msg.empty()) {
        status_msg = yt_active
                         ? "● Đang phát (chạm 1 lần hiện thanh tua • 2 lần để thoát)"
                         : "Đề xuất cho bạn — chạm vào video để xem:";
    }

    lv_obj_t* desc = lv_label_create(list);
    lv_obj_set_width(desc, 286);
    lv_label_set_long_mode(desc, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(desc, lv_color_hex(searching ? 0x3EA6FF : 0xAAAAAA), 0);
    lv_label_set_text(desc, status_msg.c_str());

    if (!items.empty()) {
        for (size_t i = 0; i < items.size(); ++i) {
            const auto& v = items[i];
            bool is_sel = (!playing_id.empty() && playing_id == v.id);

            lv_obj_t* btn = lv_obj_create(list);
            lv_obj_set_size(btn, 286, 52);
            lv_obj_set_style_bg_color(btn, lv_color_hex(is_sel ? 0x271515 : 0x181818), 0);
            lv_obj_set_style_bg_color(btn, lv_color_hex(0xFF0000), LV_STATE_PRESSED);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(btn, 10, 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_border_color(btn, lv_color_hex(is_sel ? 0xFF0000 : 0x272727), 0);
            lv_obj_set_style_pad_hor(btn, 4, 0);
            lv_obj_set_style_pad_ver(btn, 3, 0);
            lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);
            lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

            if (i < kMaxYtResults && yt_thumb_ready_[i] && yt_thumb_bufs_[i] != nullptr) {
                lv_obj_t* th = lv_image_create(btn);
                lv_image_set_src(th, &yt_thumb_dscs_[i]);
                lv_obj_align(th, LV_ALIGN_LEFT_MID, 0, 0);
                lv_obj_clear_flag(th, LV_OBJ_FLAG_CLICKABLE);
            } else {
                lv_obj_t* ph = lv_obj_create(btn);
                lv_obj_set_size(ph, kYtThumbW, kYtThumbH);
                lv_obj_align(ph, LV_ALIGN_LEFT_MID, 0, 0);
                lv_obj_set_style_bg_color(ph, lv_color_hex(0x0F0F0F), 0);
                lv_obj_set_style_radius(ph, 6, 0);
                lv_obj_set_style_border_width(ph, 1, 0);
                lv_obj_set_style_border_color(ph, lv_color_hex(0xFF0000), 0);
                lv_obj_clear_flag(ph, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
                lv_obj_t* ic = lv_label_create(ph);
                if (const lv_font_t* icf = display_->GetIconFont()) {
                    lv_obj_set_style_text_font(ic, icf, 0);
                }
                lv_obj_set_style_text_color(ic, lv_color_hex(0xFF0000), 0);
                lv_label_set_text(ic, MATERIAL_SYMBOLS_PLAY_ARROW);
                lv_obj_center(ic);
            }

            char line1[160];
            snprintf(line1, sizeof(line1), "%d. %s", static_cast<int>(i + 1), v.title.c_str());
            lv_obj_t* t1 = lv_label_create(btn);
            lv_obj_set_width(t1, 208);
            lv_label_set_long_mode(t1, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(t1, lv_color_hex(is_sel ? 0xFF4E45 : 0xF1F1F1), 0);
            lv_label_set_text(t1, line1);
            lv_obj_align(t1, LV_ALIGN_TOP_LEFT, 64, 1);

            char line2[128];
            snprintf(line2, sizeof(line2), "%s • [%s]%s",
                     v.channel.c_str(), v.duration.c_str(), is_sel ? " • ĐANG PHÁT" : "");
            lv_obj_t* t2 = lv_label_create(btn);
            lv_obj_set_width(t2, 208);
            lv_label_set_long_mode(t2, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(t2, lv_color_hex(is_sel ? 0x3EA6FF : 0xAAAAAA), 0);
            lv_label_set_text(t2, line2);
            lv_obj_align(t2, LV_ALIGN_BOTTOM_LEFT, 64, -1);

            auto* ctx = new StrCbCtx{this, "", static_cast<int>(i)};
            lv_obj_add_event_cb(
                btn,
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    c->os->SelectYoutubeVideo(static_cast<size_t>(c->extra));
                },
                LV_EVENT_CLICKED, ctx);
            AttachStrCtxCleanup(btn, ctx);
        }
    } else if (!searching) {
        static const char* const kYtPresets[] = {
            "Lofi Chill Học Bài Không Lời",
            "Nhạc Trẻ V-Pop Chọn Lọc",
            "Nhạc Acoustic Cafe Sáng",
            "Bolero Trữ Tình Hay Nhất"
        };
        for (const char* p : kYtPresets) {
            auto* ctx = new StrCbCtx{this, p, 0};
            lv_obj_t* b = CreateSettingsBtn(
                list, 286, 28, 0x272727, p,
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    c->os->TriggerYoutubeSearch(c->val);
                },
                ctx);
            AttachStrCtxCleanup(b, ctx);
        }
    }
}

void SmartOsManager::BuildSettingsSummaryViewInternal(lv_obj_t* parent) {
    switch (current_sub_page_) {
        case 1:
            BuildSettingsWifiViewInternal(parent);
            return;
        case 2:
            BuildSettingsDisplayViewInternal(parent);
            return;
        case 3:
            BuildSettingsWallpaperViewInternal(parent);
            return;
        case 4:
            BuildSettingsStorageViewInternal(parent);
            return;
        case 5:
            BuildSettingsSysInfoViewInternal(parent);
            return;
        default:
            break;
    }

    lv_obj_t* list = CreateSettingsListCard(parent, CardHex(), BorderHex());
    lv_obj_t* hdr = lv_label_create(list);
    lv_obj_set_style_text_color(hdr, lv_color_hex(AccentHex()), 0);
    lv_label_set_text(hdr, "Cài đặt hệ thống (Settings)");

    struct HubItem {
        int sub;
        const char* icon;
        uint32_t color;
        const char* title;
        std::string subtitle;
    };

    std::string wifi_sub = WifiManager::GetInstance().IsConnected()
                               ? (WifiManager::GetInstance().GetSsid() + " • Đã kết nối")
                               : (WifiManager::GetInstance().IsConfigMode() ? "Đang phát AP cấu hình" : "Chưa kết nối");
    static const char* const kRotShort[] = {"0° Ngang", "90° Dọc", "180° Lật", "270° Dọc"};
    char disp_sub[80];
    snprintf(disp_sub, sizeof(disp_sub), "Âm %d%% • Sáng %d%% • %s",
             GetVolume(), GetBrightness(), kRotShort[GetScreenRotation() & 3u]);

    std::string wp_cur = WallpaperManager::GetInstance().GetActiveWallpaper();
    std::string wp_sub = wp_cur.empty() ? "Mặc định theo giao diện" : wp_cur;

    uint64_t tot_b = 0, free_b = 0;
    char sd_sub[64];
    if (GetSdStorageBytes(&tot_b, &free_b) && tot_b > 0) {
        snprintf(sd_sub, sizeof(sd_sub), "Trống %llu / %llu MB",
                 static_cast<unsigned long long>(free_b / (1024ULL * 1024ULL)),
                 static_cast<unsigned long long>(tot_b / (1024ULL * 1024ULL)));
    } else {
        snprintf(sd_sub, sizeof(sd_sub), "%s", sd_mounted_.load() ? "Đã gắn (/sdcard)" : "Chưa gắn thẻ SD");
    }

    MemoryMetrics mm = ResourceManager::GetInstance().GetMetrics();
    char sys_sub[64];
    snprintf(sys_sub, sizeof(sys_sub), "v2.4.2 • SRAM %uKB • PSRAM %uKB",
             static_cast<unsigned>(mm.free_internal_sram / 1024),
             static_cast<unsigned>(mm.free_psram / 1024));

    const HubItem items[] = {
        {1, MATERIAL_SYMBOLS_WIFI,         0x6D28D9, "1. WiFi & Mạng",            wifi_sub},
        {2, MATERIAL_SYMBOLS_VOLUME_UP,    0xF59E0B, "2. Âm thanh & Màn hình",    disp_sub},
        {3, MATERIAL_SYMBOLS_IMAGE,        0x8B5CF6, "3. Hình nền (Wallpaper)",   wp_sub},
        {4, MATERIAL_SYMBOLS_SD_CARD,      0x10B981, "4. Bộ nhớ & Quản lý SD",    sd_sub},
        {5, MATERIAL_SYMBOLS_MEMORY,       0x64748B, "5. Thông tin hệ thống",     sys_sub},
    };

    const int rw = ScrW() - 34;
    for (const auto& it : items) {
        lv_obj_t* btn = lv_button_create(list);
        lv_obj_set_size(btn, rw, 52);
        lv_obj_set_style_radius(btn, 10, 0);
        lv_obj_set_style_bg_color(btn, lv_color_hex(CardAltHex()), 0);
        lv_obj_set_style_border_width(btn, 1, 0);
        lv_obj_set_style_border_color(btn, lv_color_hex(BorderHex()), 0);
        lv_obj_set_style_shadow_width(btn, 0, 0);
        lv_obj_set_style_pad_hor(btn, 5, 0);
        lv_obj_set_style_pad_ver(btn, 3, 0);
        lv_obj_clear_flag(btn, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* badge = lv_obj_create(btn);
        lv_obj_set_size(badge, 28, 28);
        lv_obj_align(badge, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(badge, 8, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(it.color), 0);
        lv_obj_set_style_border_width(badge, 0, 0);
        lv_obj_clear_flag(badge, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        lv_obj_t* ic = lv_label_create(badge);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(ic, icf, 0);
        }
        lv_obj_set_style_text_color(ic, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_text(ic, it.icon);
        lv_obj_center(ic);

        lv_obj_t* t1 = lv_label_create(btn);
        lv_obj_set_width(t1, rw - 50);
        lv_label_set_long_mode(t1, LV_LABEL_LONG_CLIP);
        lv_obj_align(t1, LV_ALIGN_TOP_LEFT, 36, 0);
        lv_obj_set_style_text_color(t1, lv_color_hex(TextPrimaryHex()), 0);
        lv_label_set_text(t1, it.title);

        lv_obj_t* t2 = lv_label_create(btn);
        lv_obj_set_width(t2, rw - 50);
        lv_label_set_long_mode(t2, LV_LABEL_LONG_CLIP);
        lv_obj_align(t2, LV_ALIGN_BOTTOM_LEFT, 36, 0);
        lv_obj_set_style_text_color(t2, lv_color_hex(TextSecondaryHex()), 0);
        lv_label_set_text(t2, it.subtitle.c_str());

        uintptr_t packed = PackActionArg(OsAppId::SETTINGS, it.sub);
        lv_obj_add_event_cb(
            btn,
            [](lv_event_t* e) {
                OsAppId aid;
                int sub;
                UnpackActionArg(lv_event_get_user_data(e), aid, sub);
                SmartOsManager::GetInstance().LaunchApp(aid, sub);
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(packed));
    }
}

void SmartOsManager::BuildSettingsWifiViewInternal(lv_obj_t* parent) {
    // Password entry dialog when user selects an encrypted SSID
    if (!wifi_target_ssid_.empty()) {
        lv_obj_t* card = CreateSettingsListCard(parent, CardHex(), BorderHex());
        lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* top = CreateSettingsRow(card, 28);
        lv_obj_t* lbl = lv_label_create(top);
        lv_obj_set_width(lbl, 150);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(lbl, lv_color_hex(AccentHex()), 0);
        std::string prompt = "Mật khẩu: " + wifi_target_ssid_;
        lv_label_set_text(lbl, prompt.c_str());

        lv_obj_t* ta = lv_textarea_create(card);
        lv_obj_set_size(ta, 286, 30);
        lv_textarea_set_one_line(ta, true);
        lv_textarea_set_placeholder_text(ta, "Nhập mật khẩu WiFi...");
        lv_obj_set_style_bg_color(ta, lv_color_hex(CardAltHex()), 0);
        lv_obj_set_style_text_color(ta, lv_color_hex(TextPrimaryHex()), 0);

        struct WifiPwdCtx {
            SmartOsManager* os;
            lv_obj_t* ta;
        };
        auto* pctx = new WifiPwdCtx{this, ta};
        lv_obj_add_event_cb(ta, [](lv_event_t* e) { delete static_cast<WifiPwdCtx*>(lv_event_get_user_data(e)); },
                            LV_EVENT_DELETE, pctx);

        CreateSettingsBtn(
            top, 62, 26, 0x10B981, "Kết nối",
            [](lv_event_t* e) {
                auto* c = static_cast<WifiPwdCtx*>(lv_event_get_user_data(e));
                const char* pwd = lv_textarea_get_text(c->ta);
                c->os->ConnectWifiNetwork(c->os->wifi_target_ssid_, pwd ? pwd : "");
            },
            pctx);
        CreateSettingsBtn(
            top, 56, 26, 0x64748B, "Hủy",
            [](lv_event_t* e) {
                auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
                self->wifi_target_ssid_.clear();
                self->NotifyStageUpdated();
            },
            this);

        settings_kb_ = CreateCompactTouchKeyboard(parent, ta, IsDarkMode(), &settings_kb_);
        return;
    }

    lv_obj_t* list = CreateSettingsListCard(parent, CardHex(), BorderHex());
    AddSettingsSubHeader(list, "WiFi & Kết nối Mạng", AccentHex(), this);

    auto& wm = WifiManager::GetInstance();
    char st_buf[192];
    if (wm.IsConfigMode()) {
        snprintf(st_buf, sizeof(st_buf), "Trạng thái: Đang phát AP cấu hình\nSSID: %s • URL: %s",
                 wm.GetApSsid().c_str(), wm.GetApWebUrl().c_str());
    } else if (wm.IsConnected()) {
        std::string cur_ip = ip_address_.empty() ? wm.GetIpAddress() : ip_address_;
        snprintf(st_buf, sizeof(st_buf), "Trạng thái: Đã kết nối (Connected)\nSSID: %s\nIP Address: %s • Tín hiệu: %d dBm",
                 wm.GetSsid().c_str(), cur_ip.c_str(), wm.GetRssi());
    } else {
        snprintf(st_buf, sizeof(st_buf), "Trạng thái: %s\nIP Address: Chưa cấp phát",
                 IsWifiEnabled() ? "Chưa kết nối (Disconnected)" : "Đã tắt WiFi");
    }
    lv_obj_t* st_lbl = lv_label_create(list);
    lv_obj_set_width(st_lbl, 286);
    lv_obj_set_style_text_color(st_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(st_lbl, st_buf);

    lv_obj_t* act_row = CreateSettingsRow(list, 30);
    CreateSettingsBtn(
        act_row, 68, 28, IsWifiEnabled() ? 0x10B981 : 0x64748B,
        IsWifiEnabled() ? "WiFi:Bật" : "WiFi:Tắt",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetWifiEnabled(!s->IsWifiEnabled());
            s->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        act_row, 68, 28, 0x6D28D9, IsWifiScanning() ? "Đang quét" : "Quét",
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->TriggerWifiScan(); },
        this);
    CreateSettingsBtn(
        act_row, 70, 28, 0xEF4444, "Ngắt",
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->DisconnectWifi(); },
        this);
    CreateSettingsBtn(
        act_row, 68, 28, 0xF59E0B, "Phát AP",
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->StartWifiConfigAp(); },
        this);

    // Saved Networks
    const auto& saved = SsidManager::GetInstance().GetSsidList();
    if (!saved.empty()) {
        lv_obj_t* sv_hdr = lv_label_create(list);
        lv_obj_set_style_text_color(sv_hdr, lv_color_hex(TextSecondaryHex()), 0);
        lv_label_set_text(sv_hdr, "Mạng đã lưu:");
        for (size_t i = 0; i < saved.size(); ++i) {
            lv_obj_t* r = CreateSettingsRow(list, 28);
            lv_obj_t* sl = lv_label_create(r);
            lv_obj_set_width(sl, 162);
            lv_label_set_long_mode(sl, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(sl, lv_color_hex(TextPrimaryHex()), 0);
            lv_label_set_text(sl, saved[i].ssid.c_str());

            auto* c1 = new StrCbCtx{this, saved[i].ssid, static_cast<int>(i)};
            lv_obj_t* b_use = CreateSettingsBtn(
                r, 58, 24, 0x0EA5E9, "Kết nối",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    SsidManager::GetInstance().SetDefaultSsid(c->extra);
                    Application::GetInstance().Schedule([]() {
                        esp_wifi_disconnect();
                        WifiManager::GetInstance().StartStation();
                    });
                    c->os->NotifyStageUpdated();
                },
                c1);
            AttachStrCtxCleanup(b_use, c1);

            auto* c2 = new StrCbCtx{this, saved[i].ssid, static_cast<int>(i)};
            lv_obj_t* b_del = CreateSettingsBtn(
                r, 52, 24, 0xEF4444, "Xóa",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    SsidManager::GetInstance().RemoveSsid(c->extra);
                    c->os->NotifyStageUpdated();
                },
                c2);
            AttachStrCtxCleanup(b_del, c2);
        }
    }

    // Scanned Networks
    auto aps = GetScannedWifiAps();
    lv_obj_t* sc_hdr = lv_label_create(list);
    lv_obj_set_style_text_color(sc_hdr, lv_color_hex(TextSecondaryHex()), 0);
    lv_label_set_text(sc_hdr, aps.empty() ? "Nhấn 'Quét mạng' để tìm WiFi xung quanh" : "Mạng tìm thấy (chạm để nối):");

    for (const auto& ap : aps) {
        char line[96];
        snprintf(line, sizeof(line), "%s (%ddBm%s)", ap.ssid.c_str(), ap.rssi, ap.open_auth ? " • Mở" : " • Khóa");
        auto* ctx = new StrCbCtx{this, ap.ssid, ap.open_auth ? 1 : 0};
        lv_obj_t* b = CreateSettingsBtn(
            list, 286, 28, 0x334155, line,
            [](lv_event_t* e) {
                auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                if (c->extra == 1) {
                    c->os->ConnectWifiNetwork(c->val, "");
                } else {
                    c->os->wifi_target_ssid_ = c->val;
                    c->os->NotifyStageUpdated();
                }
            },
            ctx);
        AttachStrCtxCleanup(b, ctx);
    }
}

void SmartOsManager::BuildSettingsDisplayViewInternal(lv_obj_t* parent) {
    lv_obj_t* list = CreateSettingsListCard(parent, CardHex(), BorderHex());
    AddSettingsSubHeader(list, "Âm thanh & Màn hình 4 hướng", 0xF59E0B, this);
    const int rw = ScrW() - 34;

    // 1. Sound & Volume Settings (Cài đặt Âm thanh)
    char vol_txt[64];
    snprintf(vol_txt, sizeof(vol_txt), "Âm lượng loa: %d%%%s",
             GetVolume(), GetVolume() == 0 ? " (Đã tắt tiếng)" : "");
    lv_obj_t* vol_lbl = lv_label_create(list);
    lv_obj_set_style_text_color(vol_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(vol_lbl, vol_txt);

    lv_obj_t* vol_slider = lv_slider_create(list);
    lv_obj_set_size(vol_slider, rw - 10, 14);
    lv_slider_set_range(vol_slider, 0, 100);
    lv_slider_set_value(vol_slider, GetVolume(), LV_ANIM_OFF);
    lv_obj_set_style_bg_color(vol_slider, lv_color_hex(BorderHex()), LV_PART_MAIN);
    lv_obj_set_style_bg_color(vol_slider, lv_color_hex(0x10B981), LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(vol_slider, lv_color_hex(0x10B981), LV_PART_KNOB);
    lv_obj_add_event_cb(
        vol_slider,
        [](lv_event_t* e) {
            int v = lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(e)));
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            self->SetVolume(v);
        },
        LV_EVENT_VALUE_CHANGED, this);

    lv_obj_t* r_vol = CreateSettingsRow(list, 28);
    const int vw = (rw - 16) / 5;
    static const char* const kVolLbls[] = {"Bật/Tắt", "-10%", "+10%", "100%", "Thử loa"};
    static const uint32_t kVolCols[] = {0x475569, 0x334155, 0x334155, 0x0EA5E9, 0x10B981};
    for (int i = 0; i < 5; ++i) {
        uint32_t col = (i == 0 && GetVolume() == 0) ? 0xEF4444 : kVolCols[i];
        const char* lbl = (i == 0) ? (GetVolume() == 0 ? "Bật" : "Tắt") : kVolLbls[i];
        CreateSettingsBtn(
            r_vol, (i == 4) ? (vw + 4) : vw, 26, col, lbl,
            [](lv_event_t* e) {
                int act = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                auto& s = SmartOsManager::GetInstance();
                if (act == 0) s.SetVolume(s.GetVolume() == 0 ? 80 : 0);
                else if (act == 1) s.SetVolume(s.GetVolume() - 10);
                else if (act == 2) s.SetVolume(s.GetVolume() + 10);
                else if (act == 3) s.SetVolume(100);
                else {
                    if (s.GetVolume() == 0) s.SetVolume(70);
                    Application::GetInstance().PlaySound(Lang::Sounds::OGG_POPUP);
                }
                s.NotifyStageUpdated();
            },
            reinterpret_cast<void*>(static_cast<intptr_t>(i)));
    }

    // 2. 4-Way Screen Rotation Settings (Góc xoay màn hình 4 hướng)
    static const char* const kRotDesc[] = {
        "0° Ngang chuẩn", "90° Dọc phải", "180° Ngang ngược", "270° Dọc trái"
    };
    static const char* const kRotBtns[] = {"0° Ngang", "90° Dọc", "180° Lật", "270° Dọc"};
    uint8_t cur_rot = GetScreenRotation() & 3u;
    char rot_txt[64];
    snprintf(rot_txt, sizeof(rot_txt), "Góc màn hình: %s", kRotDesc[cur_rot]);
    lv_obj_t* rot_lbl = lv_label_create(list);
    lv_obj_set_style_text_color(rot_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(rot_lbl, rot_txt);

    lv_obj_t* r_rot = CreateSettingsRow(list, 28);
    const int bw4 = (rw - 12) / 4;
    for (int dir = 0; dir < 4; ++dir) {
        CreateSettingsBtn(
            r_rot, bw4, 26, (cur_rot == dir) ? 0x6D28D9 : 0x334155, kRotBtns[dir],
            [](lv_event_t* e) {
                int d = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                SmartOsManager::GetInstance().SetScreenRotation(static_cast<uint8_t>(d));
            },
            reinterpret_cast<void*>(static_cast<intptr_t>(dir)));
    }

    // 3. Brightness slider
    char bri_txt[48];
    snprintf(bri_txt, sizeof(bri_txt), "Độ sáng đèn nền: %d%%", GetBrightness());
    lv_obj_t* bri_lbl = lv_label_create(list);
    lv_obj_set_style_text_color(bri_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(bri_lbl, bri_txt);

    lv_obj_t* slider = lv_slider_create(list);
    lv_obj_set_size(slider, rw - 10, 14);
    lv_slider_set_range(slider, 10, 100);
    lv_slider_set_value(slider, GetBrightness(), LV_ANIM_OFF);
    lv_obj_add_event_cb(
        slider,
        [](lv_event_t* e) {
            int v = lv_slider_get_value(static_cast<lv_obj_t*>(lv_event_get_target(e)));
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            self->SetBrightness(v);
        },
        LV_EVENT_VALUE_CHANGED, this);

    // 4. Dark Mode + Transitions + Anim Speed
    lv_obj_t* r_theme = CreateSettingsRow(list, 28);
    const int bw3 = (rw - 8) / 3;
    CreateSettingsBtn(
        r_theme, bw3, 26, IsDarkMode() ? 0x3B82F6 : 0x475569,
        IsDarkMode() ? "Nền: Tối" : "Nền: Sáng",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetDarkMode(!s->IsDarkMode());
        },
        this);
    CreateSettingsBtn(
        r_theme, bw3, 26, IsTransitionsEnabled() ? 0x10B981 : 0x64748B,
        IsTransitionsEnabled() ? "Hiệu ứng:Bật" : "Hiệu ứng:Tắt",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetTransitionsEnabled(!s->IsTransitionsEnabled());
            s->NotifyStageUpdated();
        },
        this);
    static const char* const kSpdNames[] = {"Tốc: Nhanh", "Tốc: Chuẩn", "Tốc: Mượt"};
    CreateSettingsBtn(
        r_theme, bw3, 26, 0x8B5CF6, kSpdNames[std::min<uint8_t>(GetAnimSpeed(), 2)],
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetAnimSpeed((s->GetAnimSpeed() + 1) % 3);
            s->NotifyStageUpdated();
        },
        this);

    // 3. Auto GIF + Timeout Presets (15s, 30s, 1m, 3m, 5m, +/- custom)
    char ss_hdr_txt[80];
    snprintf(ss_hdr_txt, sizeof(ss_hdr_txt), "Auto GIF: %s • Thời gian chờ: %us",
             IsAutoScreenSaverEnabled() ? "Bật" : "Tắt",
             static_cast<unsigned>(GetScreenSaverTimeoutSec()));
    lv_obj_t* ss_lbl = lv_label_create(list);
    lv_obj_set_style_text_color(ss_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(ss_lbl, ss_hdr_txt);

    lv_obj_t* r_t1 = CreateSettingsRow(list, 28);
    CreateSettingsBtn(
        r_t1, 66, 26, IsAutoScreenSaverEnabled() ? 0x10B981 : 0x64748B,
        IsAutoScreenSaverEnabled() ? "Auto:Bật" : "Auto:Tắt",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetAutoScreenSaverEnabled(!s->IsAutoScreenSaverEnabled());
            s->NotifyStageUpdated();
        },
        this);
    static const int kPresets[] = {15, 30, 60, 180, 300};
    static const char* const kPresetLbls[] = {"15s", "30s", "1p", "3p", "5p"};
    for (int i = 0; i < 5; ++i) {
        bool sel = (static_cast<int>(GetScreenSaverTimeoutSec()) == kPresets[i]);
        CreateSettingsBtn(
            r_t1, 40, 26, sel ? 0x6D28D9 : 0x334155, kPresetLbls[i],
            [](lv_event_t* e) {
                uint32_t sec = static_cast<uint32_t>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                auto& s = SmartOsManager::GetInstance();
                s.SetScreenSaverTimeoutSec(sec);
                s.NotifyStageUpdated();
            },
            reinterpret_cast<void*>(static_cast<intptr_t>(kPresets[i])));
    }

    // Custom timeout +/- 10s & Play Now
    lv_obj_t* r_t2 = CreateSettingsRow(list, 28);
    CreateSettingsBtn(
        r_t2, 88, 26, 0x475569, "Chờ -10s",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            uint32_t v = s->GetScreenSaverTimeoutSec();
            s->SetScreenSaverTimeoutSec(v > 15 ? v - 10 : 5);
            s->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        r_t2, 88, 26, 0x475569, "Chờ +10s",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetScreenSaverTimeoutSec(s->GetScreenSaverTimeoutSec() + 10);
            s->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        r_t2, 98, 26, 0x8B5CF6, "Phát GIF ngay",
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->StartScreenSaver(); },
        this);

    // 4. Double Tap & Exit Gesture
    lv_obj_t* r_dt = CreateSettingsRow(list, 28);
    CreateSettingsBtn(
        r_dt, 92, 26, IsDoubleTapEnabled() ? 0x10B981 : 0x64748B,
        IsDoubleTapEnabled() ? "Đúp: Bật" : "Đúp: Tắt",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetDoubleTapEnabled(!s->IsDoubleTapEnabled());
            s->NotifyStageUpdated();
        },
        this);
    char win_lbl[32];
    snprintf(win_lbl, sizeof(win_lbl), "Nhịp: %ums", GetDoubleTapWindowMs());
    CreateSettingsBtn(
        r_dt, 92, 26, 0x0EA5E9, win_lbl,
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            uint16_t cur = s->GetDoubleTapWindowMs();
            uint16_t nxt = (cur < 350) ? 400 : (cur < 550 ? 600 : 250);
            s->SetDoubleTapWindowMs(nxt);
            s->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        r_dt, 92, 26, 0x334155, IsSingleTapExitSaver() ? "Thoát:1 chạm" : "Thoát:Đúp",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->SetSingleTapExitSaver(!s->IsSingleTapExitSaver());
            s->NotifyStageUpdated();
        },
        this);

    // 5. Default GIF Picker & Mode + Jump to Wallpaper
    auto& gm = GifManager::GetInstance();
    char def_txt[96];
    snprintf(def_txt, sizeof(def_txt), "GIF: %s (%s)", gm.GetCurrentGif().c_str(),
             gm.GetPlayMode() == GifPlayMode::SINGLE_GIF ? "1 GIF" : "Luân phiên");
    lv_obj_t* def_lbl = lv_label_create(list);
    lv_obj_set_width(def_lbl, 286);
    lv_label_set_long_mode(def_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(def_lbl, lv_color_hex(TextSecondaryHex()), 0);
    lv_label_set_text(def_lbl, def_txt);

    lv_obj_t* r_gif = CreateSettingsRow(list, 28);
    CreateSettingsBtn(
        r_gif, 64, 26, 0x334155, "< GIF",
        [](lv_event_t* e) {
            GifManager::GetInstance().PrevGif(false);
            GifManager::GetInstance().SetDefaultGif(GifManager::GetInstance().GetCurrentGif());
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        r_gif, 64, 26, 0x334155, "GIF >",
        [](lv_event_t* e) {
            GifManager::GetInstance().NextGif(false);
            GifManager::GetInstance().SetDefaultGif(GifManager::GetInstance().GetCurrentGif());
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        r_gif, 74, 26, 0x0EA5E9, gm.GetPlayMode() == GifPlayMode::SINGLE_GIF ? "1 GIF" : "Xoay vòng",
        [](lv_event_t* e) {
            auto& g = GifManager::GetInstance();
            g.SetPlayMode(g.GetPlayMode() == GifPlayMode::SINGLE_GIF ? GifPlayMode::ROTATE_PLAYLIST
                                                                     : GifPlayMode::SINGLE_GIF);
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);
    CreateSettingsBtn(
        r_gif, 74, 26, 0x8B5CF6, "Hình nền",
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->LaunchApp(OsAppId::SETTINGS, 3); },
        this);
}

void SmartOsManager::BuildSettingsWallpaperViewInternal(lv_obj_t* parent) {
    // Full-stage Preview Mode when wp_preview_id_ is active
    if (!wp_preview_id_.empty() && wp_preview_buf_ != nullptr) {
        memset(&wp_preview_dsc_, 0, sizeof(wp_preview_dsc_));
        wp_preview_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
        wp_preview_dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
        wp_preview_dsc_.header.w = 320;
        wp_preview_dsc_.header.h = 240;
        wp_preview_dsc_.header.stride = 320 * 2;
        wp_preview_dsc_.data_size = WallpaperManager::kFrameBytes;
        wp_preview_dsc_.data = reinterpret_cast<const uint8_t*>(wp_preview_buf_);

        lv_obj_t* prev_img = lv_image_create(parent);
        lv_image_set_src(prev_img, &wp_preview_dsc_);
        lv_obj_set_pos(prev_img, 0, -22);

        lv_obj_t* bar = CreateSettingsRow(parent, 34);
        lv_obj_set_size(bar, 300, 34);
        lv_obj_align(bar, LV_ALIGN_BOTTOM_MID, 0, -4);
        CreateSettingsBtn(
            bar, 142, 30, 0x10B981, "Đặt làm Hình nền",
            [](lv_event_t* e) {
                auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
                WallpaperManager::GetInstance().SetActiveWallpaper(s->wp_preview_id_);
                s->wp_preview_id_.clear();
                if (s->wp_preview_buf_) {
                    heap_caps_free(s->wp_preview_buf_);
                    s->wp_preview_buf_ = nullptr;
                }
                s->NotifyStageUpdated();
            },
            this);
        CreateSettingsBtn(
            bar, 142, 30, 0x475569, "Đóng xem trước",
            [](lv_event_t* e) {
                auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
                s->wp_preview_id_.clear();
                if (s->wp_preview_buf_) {
                    heap_caps_free(s->wp_preview_buf_);
                    s->wp_preview_buf_ = nullptr;
                }
                s->NotifyStageUpdated();
            },
            this);
        return;
    }

    lv_obj_t* list = CreateSettingsListCard(parent, CardHex(), BorderHex());
    AddSettingsSubHeader(list, "Hình nền (JPG/PNG/BMP)", 0x8B5CF6, this);

    auto& wm = WallpaperManager::GetInstance();
    auto items = wm.ScanWallpapers();
    std::string active = wm.GetActiveWallpaper();

    lv_obj_t* top_r = CreateSettingsRow(list, 28);
    lv_obj_t* cur_lbl = lv_label_create(top_r);
    lv_obj_set_width(cur_lbl, 196);
    lv_label_set_long_mode(cur_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(cur_lbl, lv_color_hex(TextSecondaryHex()), 0);
    std::string st = "Đang dùng: " + (active.empty() ? std::string("Mặc định") : active);
    lv_label_set_text(cur_lbl, st.c_str());

    CreateSettingsBtn(
        top_r, 84, 26, 0x64748B, "Mặc định",
        [](lv_event_t* e) {
            WallpaperManager::GetInstance().SetActiveWallpaper("");
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->NotifyStageUpdated();
        },
        this);

    for (const auto& w : items) {
        lv_obj_t* r = CreateSettingsRow(list, 30);
        lv_obj_t* l = lv_label_create(r);
        lv_obj_set_width(l, w.is_preset ? 172 : 126);
        lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_color(l, lv_color_hex(w.id == active ? AccentHex() : TextPrimaryHex()), 0);
        lv_label_set_text(l, w.label.c_str());

        auto* c_prev = new StrCbCtx{this, w.id, 0};
        lv_obj_t* b_prev = CreateSettingsBtn(
            r, 50, 26, 0x0EA5E9, "Xem",
            [](lv_event_t* e) {
                auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                if (c->os->wp_preview_buf_ == nullptr) {
                    c->os->wp_preview_buf_ = static_cast<uint16_t*>(
                        heap_caps_malloc(WallpaperManager::kFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                }
                if (c->os->wp_preview_buf_ != nullptr &&
                    WallpaperManager::GetInstance().DecodeToRgb565(c->val, c->os->wp_preview_buf_)) {
                    c->os->wp_preview_id_ = c->val;
                    c->os->NotifyStageUpdated();
                }
            },
            c_prev);
        AttachStrCtxCleanup(b_prev, c_prev);

        auto* c_set = new StrCbCtx{this, w.id, 0};
        lv_obj_t* b_set = CreateSettingsBtn(
            r, 50, 26, 0x10B981, "Đặt",
            [](lv_event_t* e) {
                auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                WallpaperManager::GetInstance().SetActiveWallpaper(c->val);
                c->os->NotifyStageUpdated();
            },
            c_set);
        AttachStrCtxCleanup(b_set, c_set);

        if (!w.is_preset) {
            auto* c_del = new StrCbCtx{this, w.id, 0};
            lv_obj_t* b_del = CreateSettingsBtn(
                r, 46, 26, 0xEF4444, "Xóa",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    WallpaperManager::GetInstance().DeleteWallpaper(c->val);
                    c->os->NotifyStageUpdated();
                },
                c_del);
            AttachStrCtxCleanup(b_del, c_del);
        }
    }
}

void SmartOsManager::BuildSettingsStorageViewInternal(lv_obj_t* parent) {
    lv_obj_t* list = CreateSettingsListCard(parent, CardHex(), BorderHex());
    AddSettingsSubHeader(list, "Bộ nhớ Thẻ SD & Tệp tin", 0x10B981, this);

    uint64_t tot_b = 0, free_b = 0;
    bool ok = GetSdStorageBytes(&tot_b, &free_b);
    uint64_t used_b = (ok && tot_b >= free_b) ? (tot_b - free_b) : 0;

    char cap_buf[120];
    if (ok && tot_b > 0) {
        int pct = static_cast<int>((used_b * 100ULL) / tot_b);
        snprintf(cap_buf, sizeof(cap_buf), "Tổng: %llu MB • Dùng: %llu MB (%d%%) • Trống: %llu MB",
                 static_cast<unsigned long long>(tot_b / (1024ULL * 1024ULL)),
                 static_cast<unsigned long long>(used_b / (1024ULL * 1024ULL)),
                 pct,
                 static_cast<unsigned long long>(free_b / (1024ULL * 1024ULL)));
    } else {
        snprintf(cap_buf, sizeof(cap_buf), "Thẻ nhớ SD: Chưa gắn hoặc không đọc được FATFS");
    }
    lv_obj_t* cap_lbl = lv_label_create(list);
    lv_obj_set_width(cap_lbl, 286);
    lv_obj_set_style_text_color(cap_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(cap_lbl, cap_buf);

    lv_obj_t* chk_row = CreateSettingsRow(list, 26);
    lv_obj_t* h_lbl = lv_label_create(chk_row);
    lv_obj_set_width(h_lbl, 192);
    lv_label_set_long_mode(h_lbl, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(h_lbl, lv_color_hex(TextSecondaryHex()), 0);
    lv_label_set_text(h_lbl, sd_health_status_.empty() ? "Chưa kiểm tra lỗi SD" : sd_health_status_.c_str());

    CreateSettingsBtn(
        chk_row, 88, 24, 0x0EA5E9, "Kiểm tra SD",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            s->CheckSdHealth();
            s->NotifyStageUpdated();
        },
        this);

    auto gifs = GifManager::GetInstance().ScanSdGifs();
    auto wps = WallpaperManager::GetInstance().ScanWallpapers();
    auto songs = MusicPlayer::GetInstance().GetSongList();
    int wp_sd_cnt = 0;
    for (const auto& w : wps) if (!w.is_preset) wp_sd_cnt++;

    lv_obj_t* tab_row = CreateSettingsRow(list, 28);
    char t0[24], t1[28], t2[24];
    snprintf(t0, sizeof(t0), "GIF (%u)", static_cast<unsigned>(gifs.size()));
    snprintf(t1, sizeof(t1), "Nền (%d)", wp_sd_cnt);
    snprintf(t2, sizeof(t2), "Nhạc (%u)", static_cast<unsigned>(songs.size()));

    const char* tab_titles[] = {t0, t1, t2};
    for (int i = 0; i < 3; ++i) {
        auto* ctx = new StrCbCtx{this, "", i};
        lv_obj_t* tb = CreateSettingsBtn(
            tab_row, 92, 26, (storage_cat_tab_ == i) ? 0x6D28D9 : 0x334155, tab_titles[i],
            [](lv_event_t* e) {
                auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                c->os->storage_cat_tab_ = static_cast<uint8_t>(c->extra);
                c->os->NotifyStageUpdated();
            },
            ctx);
        AttachStrCtxCleanup(tb, ctx);
    }

    if (storage_cat_tab_ == 0) {
        for (const auto& g : gifs) {
            lv_obj_t* r = CreateSettingsRow(list, 28);
            char lb[96];
            snprintf(lb, sizeof(lb), "%s (%u KB)", g.name.c_str(), static_cast<unsigned>(g.size_bytes / 1024));
            lv_obj_t* l = lv_label_create(r);
            lv_obj_set_width(l, 134);
            lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(l, lv_color_hex(TextPrimaryHex()), 0);
            lv_label_set_text(l, lb);

            auto* c_play = new StrCbCtx{this, g.name, 0};
            lv_obj_t* pb = CreateSettingsBtn(
                r, 46, 24, 0x0EA5E9, "Xem",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    GifManager::GetInstance().SelectGif(c->val, true);
                },
                c_play);
            AttachStrCtxCleanup(pb, c_play);

            auto* c_def = new StrCbCtx{this, g.name, 0};
            lv_obj_t* sb = CreateSettingsBtn(
                r, 46, 24, 0x10B981, "Đặt",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    GifManager::GetInstance().SetDefaultGif(c->val);
                    c->os->NotifyStageUpdated();
                },
                c_def);
            AttachStrCtxCleanup(sb, c_def);

            auto* ctx = new StrCbCtx{this, g.name, 0};
            lv_obj_t* db = CreateSettingsBtn(
                r, 46, 24, 0xEF4444, "Xóa",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    GifManager::GetInstance().DeleteSdGif(c->val);
                    c->os->NotifyStageUpdated();
                },
                ctx);
            AttachStrCtxCleanup(db, ctx);
        }
    } else if (storage_cat_tab_ == 1) {
        for (const auto& w : wps) {
            if (w.is_preset) continue;
            lv_obj_t* r = CreateSettingsRow(list, 28);
            char lb[96];
            snprintf(lb, sizeof(lb), "%s (%u KB)", w.label.c_str(), static_cast<unsigned>(w.size_bytes / 1024));
            lv_obj_t* l = lv_label_create(r);
            lv_obj_set_width(l, 224);
            lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(l, lv_color_hex(TextPrimaryHex()), 0);
            lv_label_set_text(l, lb);

            auto* ctx = new StrCbCtx{this, w.label, 0};
            lv_obj_t* db = CreateSettingsBtn(
                r, 52, 24, 0xEF4444, "Xóa",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    WallpaperManager::GetInstance().DeleteWallpaper(c->val);
                    c->os->NotifyStageUpdated();
                },
                ctx);
            AttachStrCtxCleanup(db, ctx);
        }
    } else {
        for (const auto& s : songs) {
            lv_obj_t* r = CreateSettingsRow(list, 28);
            char lb[96];
            snprintf(lb, sizeof(lb), "%s (%u KB)", s.name.c_str(), static_cast<unsigned>(s.size_bytes / 1024));
            lv_obj_t* l = lv_label_create(r);
            lv_obj_set_width(l, 224);
            lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(l, lv_color_hex(TextPrimaryHex()), 0);
            lv_label_set_text(l, lb);

            auto* ctx = new StrCbCtx{this, s.path, 0};
            lv_obj_t* db = CreateSettingsBtn(
                r, 52, 24, 0xEF4444, "Xóa",
                [](lv_event_t* e) {
                    auto* c = static_cast<StrCbCtx*>(lv_event_get_user_data(e));
                    if (MusicPlayer::GetInstance().IsPlaying()) {
                        MusicPlayer::GetInstance().Stop();
                    }
                    unlink(c->val.c_str());
                    MusicPlayer::GetInstance().InvalidateCache();
                    c->os->NotifyStageUpdated();
                },
                ctx);
            AttachStrCtxCleanup(db, ctx);
        }
    }
}

void SmartOsManager::BuildSettingsSysInfoViewInternal(lv_obj_t* parent) {
    lv_obj_t* list = CreateSettingsListCard(parent, CardHex(), BorderHex());
    AddSettingsSubHeader(list, "Thông tin Hệ thống", 0x64748B, this);

    MemoryMetrics mm = ResourceManager::GetInstance().GetMetrics();
    size_t min_sram = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    size_t tot_psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    uint32_t up_s = static_cast<uint32_t>(esp_timer_get_time() / 1000000ULL);
    auto& wm = WifiManager::GetInstance();

    char info[340];
    snprintf(info, sizeof(info),
             "Firmware: v2.4.2 (ESP-IDF v6.0.2)\n"
             "SRAM: %u KB (min %u • blk %u)\n"
             "PSRAM: %u / %u KB trống\n"
             "Uptime: %uh %02um %02us\n"
             "WiFi: %s (%s)\n"
             "Thẻ SD: %s",
             static_cast<unsigned>(mm.free_internal_sram / 1024),
             static_cast<unsigned>(min_sram / 1024),
             static_cast<unsigned>(mm.largest_free_internal_block / 1024),
             static_cast<unsigned>(mm.free_psram / 1024),
             static_cast<unsigned>(tot_psram / 1024),
             static_cast<unsigned>(up_s / 3600),
             static_cast<unsigned>((up_s % 3600) / 60),
             static_cast<unsigned>(up_s % 60),
             wm.IsConnected() ? wm.GetSsid().c_str() : "Ngắt kết nối",
             wm.IsConnected() ? "Đã kết nối" : "Offline",
             sd_mounted_.load() ? "Đã gắn (/sdcard)" : "Không có thẻ");

    lv_obj_t* body = lv_label_create(list);
    lv_obj_set_width(body, 286);
    lv_obj_set_style_text_color(body, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(body, info);

    lv_obj_t* act = CreateSettingsRow(list, 32);
    CreateSettingsBtn(
        act, 138, 30, 0x0EA5E9, "Đặt lại UI",
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->ResetUiSettingsToDefaults(); },
        this);
    CreateSettingsBtn(
        act, 138, 30, reboot_confirm_armed_ ? 0xDC2626 : 0xF59E0B,
        reboot_confirm_armed_ ? "Xác nhận Reboot!" : "Khởi động lại",
        [](lv_event_t* e) {
            auto* s = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            if (!s->reboot_confirm_armed_) {
                s->reboot_confirm_armed_ = true;
                s->NotifyStageUpdated();
            } else {
                esp_restart();
            }
        },
        this);
}

void SmartOsManager::BuildNavigationPlaceholderViewInternal(lv_obj_t* parent) {
    BuildHomeViewInternal(parent);
}

void SmartOsManager::BuildScreenSaverViewInternal() {
    DestroyScreenSaverViewInternal();
    if (display_ == nullptr) {
        return;
    }

    // Hide OS chrome completely (Status Bar, IP, WiFi, Clock, Nav Bar)
    if (os_root_ != nullptr) {
        lv_obj_add_flag(os_root_, LV_OBJ_FLAG_HIDDEN);
    }

    // Full-screen black container with zero UI chrome; streamed frame-by-frame via GifManager
    screensaver_layer_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(screensaver_layer_, 320, 240);
    lv_obj_set_pos(screensaver_layer_, 0, 0);
    lv_obj_set_style_bg_color(screensaver_layer_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screensaver_layer_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(screensaver_layer_, 0, 0);
    lv_obj_set_style_radius(screensaver_layer_, 0, 0);
    lv_obj_set_style_pad_all(screensaver_layer_, 0, 0);
    lv_obj_clear_flag(screensaver_layer_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(screensaver_layer_);

    display_->SetRobotFaceVisible(false);
    GifManager::GetInstance().AttachToLayerInternal(screensaver_layer_);
}

void SmartOsManager::DestroyScreenSaverViewInternal() {
    bool stopped = exit_saver_stopped_.exchange(false, std::memory_order_acq_rel);
    GifManager::GetInstance().DetachAndFreeInternal(stopped);
    if (screensaver_layer_ != nullptr) {
        lv_obj_delete(screensaver_layer_);
        screensaver_layer_ = nullptr;
        screensaver_img_ = nullptr;
    }
    if (os_root_ != nullptr) {
        lv_obj_clear_flag(os_root_, LV_OBJ_FLAG_HIDDEN);
    }
}

void SmartOsManager::RebuildOverlayInternal() {
    drawer_grid_ = nullptr;
    drawer_search_ta_ = nullptr;
    drawer_kb_ = nullptr;

    if (overlay_backdrop_ != nullptr) {
        lv_obj_delete(overlay_backdrop_);
        overlay_backdrop_ = nullptr;
    }

    if (current_overlay_ == OsOverlay::NONE || os_root_ == nullptr) {
        return;
    }

    switch (current_overlay_) {
        case OsOverlay::APP_DRAWER:
            BuildAppDrawerInternal();
            break;
        case OsOverlay::RECENT_APPS:
            BuildRecentAppsInternal();
            break;
        case OsOverlay::QUICK_SETTINGS:
            BuildQuickSettingsInternal();
            break;
        default:
            break;
    }

    if (nav_bar_ != nullptr) {
        lv_obj_move_foreground(nav_bar_);
    }
}

void SmartOsManager::BuildAppDrawerInternal() {
    overlay_backdrop_ = lv_obj_create(os_root_);
    lv_obj_set_size(overlay_backdrop_, 320, 184);
    lv_obj_set_pos(overlay_backdrop_, 0, 22);
    lv_obj_set_style_radius(overlay_backdrop_, 0, 0);
    lv_obj_set_style_bg_color(overlay_backdrop_, lv_color_hex(BgHex()), 0);
    lv_obj_set_style_bg_opa(overlay_backdrop_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay_backdrop_, 0, 0);
    lv_obj_set_style_pad_all(overlay_backdrop_, 6, 0);
    lv_obj_clear_flag(overlay_backdrop_, LV_OBJ_FLAG_SCROLLABLE);

    // Top row: Search Box + Sort Button + Close
    drawer_search_ta_ = lv_textarea_create(overlay_backdrop_);
    lv_obj_set_size(drawer_search_ta_, 172, 30);
    lv_obj_set_pos(drawer_search_ta_, 0, 0);
    lv_textarea_set_one_line(drawer_search_ta_, true);
    lv_textarea_set_placeholder_text(drawer_search_ta_, "Tìm ứng dụng...");
    lv_textarea_set_text(drawer_search_ta_, drawer_search_query_.c_str());
    lv_obj_set_style_radius(drawer_search_ta_, 10, 0);
    lv_obj_set_style_bg_color(drawer_search_ta_, lv_color_hex(CardHex()), 0);
    lv_obj_set_style_text_color(drawer_search_ta_, lv_color_hex(TextPrimaryHex()), 0);
    lv_obj_set_style_border_color(drawer_search_ta_, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_pad_ver(drawer_search_ta_, 4, 0);

    // Sort cycle button
    lv_obj_t* sort_btn = lv_button_create(overlay_backdrop_);
    lv_obj_set_size(sort_btn, 92, 30);
    lv_obj_set_pos(sort_btn, 176, 0);
    lv_obj_set_style_radius(sort_btn, 10, 0);
    lv_obj_set_style_bg_color(sort_btn, lv_color_hex(CardHex()), 0);
    lv_obj_set_style_border_width(sort_btn, 1, 0);
    lv_obj_set_style_border_color(sort_btn, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_shadow_width(sort_btn, 0, 0);
    lv_obj_t* sort_lbl = lv_label_create(sort_btn);
    lv_obj_set_style_text_color(sort_lbl, lv_color_hex(AccentHex()), 0);
    const char* sort_txt = "Mặc định";
    if (drawer_sort_mode_ == DrawerSortMode::NAME_ASC) sort_txt = "Tên A-Z";
    else if (drawer_sort_mode_ == DrawerSortMode::NAME_DESC) sort_txt = "Tên Z-A";
    else if (drawer_sort_mode_ == DrawerSortMode::RECENT_FIRST) sort_txt = "Gần đây";
    lv_label_set_text(sort_lbl, sort_txt);
    lv_obj_center(sort_lbl);
    lv_obj_add_event_cb(
        sort_btn,
        [](lv_event_t* e) {
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            int next = (static_cast<int>(self->drawer_sort_mode_) + 1) % 4;
            self->drawer_sort_mode_ = static_cast<DrawerSortMode>(next);
            self->pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
            self->ScheduleAsyncDispatch();
        },
        LV_EVENT_CLICKED, this);

    // Clear / Close button
    lv_obj_t* cls_btn = lv_button_create(overlay_backdrop_);
    lv_obj_set_size(cls_btn, 36, 30);
    lv_obj_set_pos(cls_btn, 272, 0);
    lv_obj_set_style_radius(cls_btn, 10, 0);
    lv_obj_set_style_bg_color(cls_btn, lv_color_hex(CardHex()), 0);
    lv_obj_set_style_border_width(cls_btn, 1, 0);
    lv_obj_set_style_border_color(cls_btn, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_shadow_width(cls_btn, 0, 0);
    lv_obj_t* cls_lbl = lv_label_create(cls_btn);
    if (const lv_font_t* icf = display_->GetIconFont()) {
        lv_obj_set_style_text_font(cls_lbl, icf, 0);
    }
    lv_obj_set_style_text_color(cls_lbl, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(cls_lbl, MATERIAL_SYMBOLS_CLOSE);
    lv_obj_center(cls_lbl);
    lv_obj_add_event_cb(
        cls_btn,
        [](lv_event_t* e) {
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            if (!self->drawer_search_query_.empty()) {
                self->drawer_search_query_.clear();
                self->pending_flags_.fetch_or(PENDING_OVERLAY_UPDATE, std::memory_order_release);
                self->ScheduleAsyncDispatch();
            } else {
                self->CloseOverlays();
            }
        },
        LV_EVENT_CLICKED, this);

    // Scrollable App Grid
    drawer_grid_ = lv_obj_create(overlay_backdrop_);
    lv_obj_set_size(drawer_grid_, 308, 138);
    lv_obj_set_pos(drawer_grid_, 0, 34);
    lv_obj_set_style_bg_opa(drawer_grid_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(drawer_grid_, 0, 0);
    lv_obj_set_style_pad_all(drawer_grid_, 2, 0);
    lv_obj_set_style_pad_row(drawer_grid_, 6, 0);
    lv_obj_set_style_pad_column(drawer_grid_, 6, 0);
    lv_obj_set_flex_flow(drawer_grid_, LV_FLEX_FLOW_ROW_WRAP);
    lv_obj_set_flex_align(drawer_grid_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

    // On-demand touch keyboard for Search
    lv_obj_add_event_cb(
        drawer_search_ta_,
        [](lv_event_t* e) {
            auto* self = static_cast<SmartOsManager*>(lv_event_get_user_data(e));
            lv_event_code_t code = lv_event_get_code(e);
            if (code == LV_EVENT_CLICKED) {
                if (self->drawer_kb_ == nullptr && self->overlay_backdrop_ != nullptr) {
                    self->drawer_kb_ = CreateCompactTouchKeyboard(
                        self->overlay_backdrop_, self->drawer_search_ta_, self->IsDarkMode(),
                        &self->drawer_kb_);
                }
            } else if (code == LV_EVENT_VALUE_CHANGED) {
                const char* txt = lv_textarea_get_text(self->drawer_search_ta_);
                self->drawer_search_query_ = txt ? txt : "";
                self->PopulateDrawerListInternal();
            }
        },
        LV_EVENT_ALL, this);

    PopulateDrawerListInternal();
}

void SmartOsManager::PopulateDrawerListInternal() {
    if (drawer_grid_ == nullptr) {
        return;
    }
    lv_obj_clean(drawer_grid_);

    std::vector<size_t> indices;
    std::string q = ToLowerAscii(drawer_search_query_);
    for (size_t i = 0; i < kDrawerAppCount; ++i) {
        if (!q.empty()) {
            std::string t = ToLowerAscii(kDrawerApps[i].title);
            if (t.find(q) == std::string::npos) {
                continue;
            }
        }
        indices.push_back(i);
    }

    if (drawer_sort_mode_ == DrawerSortMode::NAME_ASC) {
        std::sort(indices.begin(), indices.end(), [](size_t a, size_t b) {
            return strcmp(kDrawerApps[a].title, kDrawerApps[b].title) < 0;
        });
    } else if (drawer_sort_mode_ == DrawerSortMode::NAME_DESC) {
        std::sort(indices.begin(), indices.end(), [](size_t a, size_t b) {
            return strcmp(kDrawerApps[a].title, kDrawerApps[b].title) > 0;
        });
    } else if (drawer_sort_mode_ == DrawerSortMode::RECENT_FIRST) {
        std::sort(indices.begin(), indices.end(), [this](size_t a, size_t b) {
            uint32_t ta = 0, tb = 0;
            for (const auto& r : recent_apps_) {
                if (r.app == kDrawerApps[a].app_id && r.sub_page == kDrawerApps[a].sub_page) ta = r.last_used_sec + 1;
                if (r.app == kDrawerApps[b].app_id && r.sub_page == kDrawerApps[b].sub_page) tb = r.last_used_sec + 1;
            }
            return ta > tb;
        });
    }

    for (size_t idx : indices) {
        const auto& desc = kDrawerApps[idx];
        lv_obj_t* item = lv_button_create(drawer_grid_);
        lv_obj_set_size(item, 70, 64);
        lv_obj_set_style_radius(item, 12, 0);
        lv_obj_set_style_bg_color(item, lv_color_hex(CardHex()), 0);
        lv_obj_set_style_border_width(item, 1, 0);
        lv_obj_set_style_border_color(item, lv_color_hex(BorderHex()), 0);
        lv_obj_set_style_shadow_width(item, 0, 0);
        lv_obj_set_style_pad_all(item, 3, 0);

        lv_obj_t* badge = lv_obj_create(item);
        lv_obj_set_size(badge, 36, 36);
        lv_obj_align(badge, LV_ALIGN_TOP_MID, 0, 1);
        lv_obj_set_style_radius(badge, 10, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(desc.badge_hex), 0);
        lv_obj_set_style_border_width(badge, 0, 0);
        lv_obj_set_style_pad_all(badge, 0, 0);
        lv_obj_clear_flag(badge, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));

        lv_obj_t* ic = lv_label_create(badge);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(ic, icf, 0);
        }
        lv_obj_set_style_text_color(ic, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_text(ic, desc.icon_utf8);
        lv_obj_center(ic);

        lv_obj_t* lbl = lv_label_create(item);
        lv_obj_set_width(lbl, 64);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(TextPrimaryHex()), 0);
        lv_obj_align(lbl, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_label_set_text(lbl, desc.title);

        uintptr_t packed = PackActionArg(desc.app_id, desc.sub_page);
        lv_obj_add_event_cb(
            item,
            [](lv_event_t* e) {
                OsAppId aid;
                int sub;
                UnpackActionArg(lv_event_get_user_data(e), aid, sub);
                SmartOsManager::GetInstance().LaunchApp(aid, sub);
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(packed));
    }
}

void SmartOsManager::BuildRecentAppsInternal() {
    overlay_backdrop_ = lv_obj_create(os_root_);
    lv_obj_set_size(overlay_backdrop_, 320, 184);
    lv_obj_set_pos(overlay_backdrop_, 0, 22);
    lv_obj_set_style_radius(overlay_backdrop_, 0, 0);
    lv_obj_set_style_bg_color(overlay_backdrop_, lv_color_hex(BgHex()), 0);
    lv_obj_set_style_bg_opa(overlay_backdrop_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay_backdrop_, 0, 0);
    lv_obj_set_style_pad_all(overlay_backdrop_, 6, 0);
    lv_obj_clear_flag(overlay_backdrop_, LV_OBJ_FLAG_SCROLLABLE);

    // Header: Title + Free RAM + Clear All
    MemoryMetrics mm = ResourceManager::GetInstance().GetMetrics();
    char hdr_buf[64];
    snprintf(hdr_buf, sizeof(hdr_buf), "Gần đây • RAM %uK/%uK",
             static_cast<unsigned>(mm.free_internal_sram / 1024),
             static_cast<unsigned>(mm.free_psram / 1024));

    lv_obj_t* hdr = lv_label_create(overlay_backdrop_);
    lv_obj_set_pos(hdr, 2, 5);
    lv_obj_set_style_text_color(hdr, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(hdr, hdr_buf);

    lv_obj_t* clr_btn = lv_button_create(overlay_backdrop_);
    lv_obj_set_size(clr_btn, 86, 26);
    lv_obj_set_pos(clr_btn, 220, 1);
    lv_obj_set_style_radius(clr_btn, 8, 0);
    lv_obj_set_style_bg_color(clr_btn, lv_color_hex(0xEF4444), 0);
    lv_obj_set_style_shadow_width(clr_btn, 0, 0);
    lv_obj_t* clr_lbl = lv_label_create(clr_btn);
    lv_obj_set_style_text_color(clr_lbl, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(clr_lbl, "Đóng hết");
    lv_obj_center(clr_lbl);
    lv_obj_add_event_cb(
        clr_btn,
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->CloseAllRecentApps(); },
        LV_EVENT_CLICKED, this);

    lv_obj_t* list = lv_obj_create(overlay_backdrop_);
    lv_obj_set_size(list, 308, 138);
    lv_obj_set_pos(list, 0, 32);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_style_pad_all(list, 2, 0);
    lv_obj_set_style_pad_row(list, 6, 0);
    lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);

    if (recent_apps_.empty()) {
        lv_obj_t* empty = lv_label_create(list);
        lv_obj_set_width(empty, 296);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(empty, lv_color_hex(TextSecondaryHex()), 0);
        lv_label_set_text(empty, "\nChưa có ứng dụng chạy gần đây.\nTài nguyên hệ thống đang tối ưu.");
        return;
    }

    for (const auto& entry : recent_apps_) {
        const AppDescriptor* desc = &kDrawerApps[0];
        for (const auto& d : kDrawerApps) {
            if (d.app_id == entry.app) {
                desc = &d;
                break;
            }
        }

        lv_obj_t* row = lv_obj_create(list);
        lv_obj_set_size(row, 300, 42);
        lv_obj_set_style_radius(row, 10, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(CardHex()), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, lv_color_hex(BorderHex()), 0);
        lv_obj_set_style_pad_hor(row, 8, 0);
        lv_obj_set_style_pad_ver(row, 4, 0);
        lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* badge = lv_obj_create(row);
        lv_obj_set_size(badge, 30, 30);
        lv_obj_align(badge, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(badge, 8, 0);
        lv_obj_set_style_bg_color(badge, lv_color_hex(desc->badge_hex), 0);
        lv_obj_set_style_border_width(badge, 0, 0);
        lv_obj_clear_flag(badge, (lv_obj_flag_t)(LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE));
        lv_obj_t* ic = lv_label_create(badge);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(ic, icf, 0);
        }
        lv_obj_set_style_text_color(ic, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_text(ic, desc->icon_utf8);
        lv_obj_center(ic);

        lv_obj_t* t_lbl = lv_label_create(row);
        lv_obj_align(t_lbl, LV_ALIGN_LEFT_MID, 38, 0);
        lv_obj_set_style_text_color(t_lbl, lv_color_hex(TextPrimaryHex()), 0);
        std::string row_txt = desc->title;
        if (entry.app == current_app_.load()) {
            row_txt += " (Đang mở)";
        } else if (entry.app == OsAppId::MUSIC && MusicPlayer::GetInstance().IsPlaying()) {
            row_txt += " (Đang phát)";
        }
        lv_label_set_text(t_lbl, row_txt.c_str());

        uintptr_t packed = PackActionArg(entry.app, entry.sub_page);
        lv_obj_add_event_cb(
            row,
            [](lv_event_t* e) {
                OsAppId aid;
                int sub;
                UnpackActionArg(lv_event_get_user_data(e), aid, sub);
                SmartOsManager::GetInstance().LaunchApp(aid, sub);
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(packed));

        // Close single app button
        lv_obj_t* x_btn = lv_button_create(row);
        lv_obj_set_size(x_btn, 32, 30);
        lv_obj_align(x_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_radius(x_btn, 8, 0);
        lv_obj_set_style_bg_color(x_btn, lv_color_hex(0xEF4444), 0);
        lv_obj_set_style_shadow_width(x_btn, 0, 0);
        lv_obj_t* x_ic = lv_label_create(x_btn);
        if (const lv_font_t* icf = display_->GetIconFont()) {
            lv_obj_set_style_text_font(x_ic, icf, 0);
        }
        lv_obj_set_style_text_color(x_ic, lv_color_hex(0xFFFFFF), 0);
        lv_label_set_text(x_ic, MATERIAL_SYMBOLS_CLOSE);
        lv_obj_center(x_ic);
        lv_obj_add_event_cb(
            x_btn,
            [](lv_event_t* e) {
                OsAppId aid;
                int sub;
                UnpackActionArg(lv_event_get_user_data(e), aid, sub);
                SmartOsManager::GetInstance().CloseApp(aid);
            },
            LV_EVENT_CLICKED, reinterpret_cast<void*>(packed));
    }
}

void SmartOsManager::BuildQuickSettingsInternal() {
    const int sw = ScrW();
    const int sh = StageH();
    overlay_backdrop_ = lv_obj_create(os_root_);
    lv_obj_set_size(overlay_backdrop_, sw, sh);
    lv_obj_set_pos(overlay_backdrop_, 0, 22);
    lv_obj_set_style_radius(overlay_backdrop_, 0, 0);
    lv_obj_set_style_bg_color(overlay_backdrop_, lv_color_hex(BgHex()), 0);
    lv_obj_set_style_bg_opa(overlay_backdrop_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(overlay_backdrop_, 0, 0);
    lv_obj_set_style_pad_all(overlay_backdrop_, 6, 0);
    lv_obj_clear_flag(overlay_backdrop_, LV_OBJ_FLAG_SCROLLABLE);

    // Top Segmented Tabs: [ Cài đặt nhanh ] | [ Thông báo (N) ] | [ ▲ ]
    auto make_tab = [&](const char* txt, int x, int w, bool active, lv_event_cb_t cb) {
        lv_obj_t* b = lv_button_create(overlay_backdrop_);
        lv_obj_set_size(b, w, 26);
        lv_obj_set_pos(b, x, 0);
        lv_obj_set_style_radius(b, 8, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(active ? AccentHex() : CardHex()), 0);
        lv_obj_set_style_border_width(b, active ? 0 : 1, 0);
        lv_obj_set_style_border_color(b, lv_color_hex(BorderHex()), 0);
        lv_obj_set_style_shadow_width(b, 0, 0);
        lv_obj_t* l = lv_label_create(b);
        lv_obj_set_style_text_color(l, lv_color_hex(active ? 0xFFFFFF : TextPrimaryHex()), 0);
        lv_label_set_text(l, txt);
        lv_obj_center(l);
        lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, this);
    };

    char notif_tab_buf[32];
    snprintf(notif_tab_buf, sizeof(notif_tab_buf), "Thông báo (%u)",
             static_cast<unsigned>(notifications_.size()));

    const int tab_w = (sw - 56) / 2;
    make_tab("Cài đặt nhanh", 0, tab_w, !qs_show_notifs_, [](lv_event_t* e) {
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->OpenQuickSettings(false);
    });
    make_tab(notif_tab_buf, tab_w + 4, tab_w, qs_show_notifs_, [](lv_event_t* e) {
        static_cast<SmartOsManager*>(lv_event_get_user_data(e))->OpenQuickSettings(true);
    });

    lv_obj_t* up_btn = lv_button_create(overlay_backdrop_);
    lv_obj_set_size(up_btn, 36, 26);
    lv_obj_set_pos(up_btn, sw - 48, 0);
    lv_obj_set_style_radius(up_btn, 8, 0);
    lv_obj_set_style_bg_color(up_btn, lv_color_hex(CardHex()), 0);
    lv_obj_set_style_border_width(up_btn, 1, 0);
    lv_obj_set_style_border_color(up_btn, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_shadow_width(up_btn, 0, 0);
    lv_obj_t* up_ic = lv_label_create(up_btn);
    if (const lv_font_t* icf = display_->GetIconFont()) {
        lv_obj_set_style_text_font(up_ic, icf, 0);
    }
    lv_obj_set_style_text_color(up_ic, lv_color_hex(TextPrimaryHex()), 0);
    lv_label_set_text(up_ic, MATERIAL_SYMBOLS_KEYBOARD_ARROW_UP);
    lv_obj_center(up_ic);
    lv_obj_add_event_cb(
        up_btn,
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->CloseOverlays(); },
        LV_EVENT_CLICKED, this);

    if (!qs_show_notifs_) {
        static const char* kRotQsNames[4] = {"Xoay: 0°", "Xoay: 90°", "Xoay: 180°", "Xoay: 270°"};
        const uint8_t cur_rot = screen_rotation_.load() & 0x03;
        // 6 Quick Tiles (3 x 2)
        struct QsTile {
            const char* icon;
            const char* label;
            bool active;
            int id;
        };
        const QsTile tiles[6] = {
            {wifi_enabled_.load() ? MATERIAL_SYMBOLS_WIFI : MATERIAL_SYMBOLS_WIFI_OFF, "WiFi", wifi_enabled_.load(), 0},
            {MATERIAL_SYMBOLS_BRIGHTNESS_6, dark_mode_.load() ? "Tối: Bật" : "Tối: Tắt", dark_mode_.load(), 1},
            {MATERIAL_SYMBOLS_REFRESH, kRotQsNames[cur_rot], cur_rot != 0, 2},
            {MATERIAL_SYMBOLS_VOLUME_UP, "Âm & Màn", false, 3},
            {MATERIAL_SYMBOLS_MIC, "Robot AI", false, 4},
            {MATERIAL_SYMBOLS_SETTINGS, "Cài đặt", false, 5},
        };

        const int tile_w = (sw - 22) / 3;
        const int tile_step = tile_w + 5;
        for (int i = 0; i < 6; ++i) {
            int col = i % 3;
            int row = i / 3;
            lv_obj_t* tb = lv_button_create(overlay_backdrop_);
            lv_obj_set_size(tb, tile_w, 38);
            lv_obj_set_pos(tb, col * tile_step, 30 + row * 42);
            lv_obj_set_style_radius(tb, 10, 0);
            lv_obj_set_style_bg_color(tb, lv_color_hex(tiles[i].active ? AccentHex() : CardHex()), 0);
            lv_obj_set_style_border_width(tb, tiles[i].active ? 0 : 1, 0);
            lv_obj_set_style_border_color(tb, lv_color_hex(BorderHex()), 0);
            lv_obj_set_style_shadow_width(tb, 0, 0);
            lv_obj_set_style_pad_hor(tb, 4, 0);

            lv_obj_t* ic = lv_label_create(tb);
            if (const lv_font_t* icf = display_->GetIconFont()) {
                lv_obj_set_style_text_font(ic, icf, 0);
            }
            lv_obj_set_style_text_color(ic, lv_color_hex(tiles[i].active ? 0xFFFFFF : AccentHex()), 0);
            lv_label_set_text(ic, tiles[i].icon);
            lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);

            lv_obj_t* tl = lv_label_create(tb);
            lv_obj_set_width(tl, tile_w - 26);
            lv_label_set_long_mode(tl, LV_LABEL_LONG_CLIP);
            lv_obj_set_style_text_color(tl, lv_color_hex(tiles[i].active ? 0xFFFFFF : TextPrimaryHex()), 0);
            lv_label_set_text(tl, tiles[i].label);
            lv_obj_align(tl, LV_ALIGN_LEFT_MID, 20, 0);

            lv_obj_add_event_cb(
                tb,
                [](lv_event_t* e) {
                    int tid = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
                    auto& os = SmartOsManager::GetInstance();
                    switch (tid) {
                        case 0: os.SetWifiEnabled(!os.IsWifiEnabled()); break;
                        case 1: os.SetDarkMode(!os.IsDarkMode()); break;
                        case 2: os.SetScreenRotation((os.GetScreenRotation() + 1) & 0x03); break;
                        case 3: os.LaunchApp(OsAppId::SETTINGS, 2); break;
                        case 4: os.LaunchApp(OsAppId::ROBOT_FACE, 0); break;
                        case 5: os.LaunchApp(OsAppId::SETTINGS, 0); break;
                        default: break;
                    }
                },
                LV_EVENT_CLICKED, reinterpret_cast<void*>(static_cast<intptr_t>(tiles[i].id)));
        }

        // Sliders: Brightness & Volume
        auto make_slider_row = [&](const char* icon, int y, int init_val, int min_v, lv_event_cb_t cb) {
            lv_obj_t* ic = lv_label_create(overlay_backdrop_);
            if (const lv_font_t* icf = display_->GetIconFont()) {
                lv_obj_set_style_text_font(ic, icf, 0);
            }
            lv_obj_set_style_text_color(ic, lv_color_hex(AccentHex()), 0);
            lv_label_set_text(ic, icon);
            lv_obj_set_pos(ic, 4, y + 3);

            lv_obj_t* sl = lv_slider_create(overlay_backdrop_);
            lv_obj_set_size(sl, sw - 52, 12);
            lv_obj_set_pos(sl, 32, y + 6);
            lv_slider_set_range(sl, min_v, 100);
            lv_slider_set_value(sl, init_val, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(sl, lv_color_hex(BorderHex()), LV_PART_MAIN);
            lv_obj_set_style_bg_color(sl, lv_color_hex(AccentHex()), LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(sl, lv_color_hex(AccentHex()), LV_PART_KNOB);
            lv_obj_add_event_cb(sl, cb, LV_EVENT_VALUE_CHANGED, this);
        };

        make_slider_row(MATERIAL_SYMBOLS_BRIGHTNESS_6, 118, brightness_.load(), 5, [](lv_event_t* e) {
            lv_obj_t* s = static_cast<lv_obj_t*>(lv_event_get_target(e));
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->SetBrightness(lv_slider_get_value(s));
        });
        make_slider_row(MATERIAL_SYMBOLS_VOLUME_UP, 146, volume_.load(), 0, [](lv_event_t* e) {
            lv_obj_t* s = static_cast<lv_obj_t*>(lv_event_get_target(e));
            static_cast<SmartOsManager*>(lv_event_get_user_data(e))->SetVolume(lv_slider_get_value(s));
        });
        return;
    }

    // Notification Center List
    lv_obj_t* n_list = lv_obj_create(overlay_backdrop_);
    lv_obj_set_size(n_list, 308, 140);
    lv_obj_set_pos(n_list, 0, 30);
    lv_obj_set_style_bg_opa(n_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(n_list, 0, 0);
    lv_obj_set_style_pad_all(n_list, 2, 0);
    lv_obj_set_style_pad_row(n_list, 5, 0);
    lv_obj_set_flex_flow(n_list, LV_FLEX_FLOW_COLUMN);

    if (notifications_.empty()) {
        lv_obj_t* empty = lv_label_create(n_list);
        lv_obj_set_width(empty, 296);
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(empty, lv_color_hex(TextSecondaryHex()), 0);
        lv_label_set_text(empty, "\nKhông có thông báo mới.");
        return;
    }

    // Clear all button inside Notification Center
    lv_obj_t* clr_btn = lv_button_create(n_list);
    lv_obj_set_size(clr_btn, 298, 26);
    lv_obj_set_style_radius(clr_btn, 8, 0);
    lv_obj_set_style_bg_color(clr_btn, lv_color_hex(CardHex()), 0);
    lv_obj_set_style_border_width(clr_btn, 1, 0);
    lv_obj_set_style_border_color(clr_btn, lv_color_hex(BorderHex()), 0);
    lv_obj_set_style_shadow_width(clr_btn, 0, 0);
    lv_obj_t* cl = lv_label_create(clr_btn);
    lv_obj_set_style_text_color(cl, lv_color_hex(0xEF4444), 0);
    lv_label_set_text(cl, "Xóa toàn bộ thông báo");
    lv_obj_center(cl);
    lv_obj_add_event_cb(
        clr_btn,
        [](lv_event_t* e) { static_cast<SmartOsManager*>(lv_event_get_user_data(e))->ClearNotifications(); },
        LV_EVENT_CLICKED, this);

    for (const auto& n : notifications_) {
        lv_obj_t* item = lv_obj_create(n_list);
        lv_obj_set_width(item, 298);
        lv_obj_set_height(item, LV_SIZE_CONTENT);
        lv_obj_set_style_radius(item, 10, 0);
        lv_obj_set_style_bg_color(item, lv_color_hex(CardHex()), 0);
        lv_obj_set_style_border_width(item, 1, 0);
        uint32_t bcol = BorderHex();
        if (n.level == NotifLevel::ERROR_CRIT) bcol = 0xEF4444;
        else if (n.level == NotifLevel::WARNING) bcol = 0xF59E0B;
        else if (n.level == NotifLevel::MUSIC) bcol = 0x10B981;
        lv_obj_set_style_border_color(item, lv_color_hex(bcol), 0);
        lv_obj_set_style_pad_all(item, 6, 0);
        lv_obj_clear_flag(item, LV_OBJ_FLAG_SCROLLABLE);

        lv_obj_t* txt = lv_label_create(item);
        lv_obj_set_width(txt, 282);
        lv_obj_set_style_text_color(txt, lv_color_hex(TextPrimaryHex()), 0);
        std::string line = "[" + n.title + "] " + n.body;
        lv_label_set_text(txt, line.c_str());
    }
}

void SmartOsManager::UpdateStatusBarInternal() {
    if (status_bar_ == nullptr) {
        return;
    }

    // 1. Time & Date
    time_t now = time(nullptr);
    struct tm tm_info;
    localtime_r(&now, &tm_info);

    char hm_str[16];
    char date_str[40];
    if (tm_info.tm_year > 120) {
        snprintf(hm_str, sizeof(hm_str), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
        static const char* kWeekdays[] = {
            "Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"
        };
        snprintf(date_str, sizeof(date_str), "%s, %02d/%02d",
                 kWeekdays[tm_info.tm_wday % 7], tm_info.tm_mday, tm_info.tm_mon + 1);
    } else {
        uint32_t up_min = static_cast<uint32_t>((esp_timer_get_time() / 1000000ULL) / 60ULL);
        snprintf(hm_str, sizeof(hm_str), "%02u:%02u",
                 static_cast<unsigned>((8 + up_min / 60) % 24),
                 static_cast<unsigned>(up_min % 60));
        snprintf(date_str, sizeof(date_str), "Đang đồng bộ giờ...");
    }

    if (sb_time_lbl_ != nullptr) {
        lv_label_set_text(sb_time_lbl_, hm_str);
    }
    if (home_clock_lbl_ != nullptr) {
        lv_label_set_text(home_clock_lbl_, hm_str);
    }
    if (home_date_lbl_ != nullptr) {
        lv_label_set_text(home_date_lbl_, date_str);
    }

    // 2. Unread notifications indicator
    bool has_unread = false;
    for (const auto& n : notifications_) {
        if (n.unread) {
            has_unread = true;
            break;
        }
    }
    if (sb_notif_lbl_ != nullptr) {
        if (has_unread) {
            lv_obj_clear_flag(sb_notif_lbl_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(sb_notif_lbl_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // 3. WiFi & RSSI
    std::string live_ip = QueryCurrentIp();
    if (!live_ip.empty()) {
        ip_address_ = live_ip;
    } else if (!wifi_enabled_.load(std::memory_order_relaxed)) {
        ip_address_.clear();
    }

    wifi_ap_record_t ap_info = {};
    const bool wifi_ok = (!live_ip.empty() && esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK);
    int rssi = wifi_ok ? ap_info.rssi : -100;
    last_rssi_.store(rssi, std::memory_order_relaxed);

    if (sb_wifi_lbl_ != nullptr) {
        if (!wifi_ok) {
            lv_label_set_text(sb_wifi_lbl_, MATERIAL_SYMBOLS_WIFI_OFF);
            lv_obj_set_style_text_color(sb_wifi_lbl_, lv_color_hex(0xEF4444), 0);
        } else if (rssi >= -65) {
            lv_label_set_text(sb_wifi_lbl_, MATERIAL_SYMBOLS_WIFI);
            lv_obj_set_style_text_color(sb_wifi_lbl_, lv_color_hex(AccentHex()), 0);
        } else if (rssi >= -78) {
            lv_label_set_text(sb_wifi_lbl_, MATERIAL_SYMBOLS_WIFI_2_BAR);
            lv_obj_set_style_text_color(sb_wifi_lbl_, lv_color_hex(AccentHex()), 0);
        } else {
            lv_label_set_text(sb_wifi_lbl_, MATERIAL_SYMBOLS_WIFI_1_BAR);
            lv_obj_set_style_text_color(sb_wifi_lbl_, lv_color_hex(0xF59E0B), 0);
        }
    }

    if (home_net_lbl_ != nullptr) {
        if (wifi_ok) {
            std::string ssid = WifiManager::GetInstance().GetSsid();
            std::string net_disp = ssid.empty() ? "● Đã kết nối" : ("● " + ssid);
            lv_label_set_text(home_net_lbl_, net_disp.c_str());
            lv_obj_set_style_text_color(home_net_lbl_, lv_color_hex(0x059669), 0);
        } else {
            lv_label_set_text(home_net_lbl_, wifi_enabled_.load() ? "○ Chờ WiFi..." : "○ WiFi tắt");
            lv_obj_set_style_text_color(home_net_lbl_, lv_color_hex(TextSecondaryHex()), 0);
        }
    }

    // 4. Center pill & Home subtitle (Never show IP on status bar)
    auto& mp = MusicPlayer::GetInstance();
    if (mp.IsPlaying()) {
        std::string song = SesameFaceDisplay::SanitizeText(mp.GetCurrentSong());
        if (sb_center_lbl_ != nullptr) {
            lv_label_set_text(sb_center_lbl_, song.empty() ? "Đang phát nhạc" : song.c_str());
        }
        if (home_sub_lbl_ != nullptr) {
            std::string sub = "Nhạc: " + (song.empty() ? "Đang phát" : song);
            lv_label_set_text(home_sub_lbl_, sub.c_str());
        }
    } else {
        if (sb_center_lbl_ != nullptr) {
            lv_label_set_text(sb_center_lbl_, wifi_ok ? "Smart OS • Online" : "Smart OS • Offline");
        }
        if (home_sub_lbl_ != nullptr) {
            lv_label_set_text(home_sub_lbl_, sd_mounted_.load() ? "▲ Mở kho App" : "Chưa có SD");
        }
    }

    // 5. Battery
    int batt = 100;
    bool chg = false, dchg = false;
    Board::GetInstance().GetBatteryLevel(batt, chg, dchg);
    batt = std::clamp(batt, 0, 100);

    if (sb_batt_pct_lbl_ != nullptr) {
        char b_txt[12];
        snprintf(b_txt, sizeof(b_txt), "%d%%", batt);
        lv_label_set_text(sb_batt_pct_lbl_, b_txt);
    }
    if (sb_batt_icon_lbl_ != nullptr) {
        const char* b_sym = MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_FULL;
        uint32_t b_col = 0x10B981;
        if (chg) {
            b_sym = MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_BOLT;
            b_col = 0x10B981;
        } else if (batt <= 15) {
            b_sym = MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_ALERT;
            b_col = 0xEF4444;
        } else if (batt <= 35) {
            b_sym = MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_2;
            b_col = 0xF59E0B;
        } else if (batt <= 65) {
            b_sym = MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_4;
        } else if (batt <= 85) {
            b_sym = MATERIAL_SYMBOLS_BATTERY_ANDROID_FRAME_6;
        }
        lv_label_set_text(sb_batt_icon_lbl_, b_sym);
        lv_obj_set_style_text_color(sb_batt_icon_lbl_, lv_color_hex(b_col), 0);
    }
}

void SmartOsManager::CheckSystemHealthInternal() {
    // 1. WiFi connection transition notifications
    std::string live_ip = QueryCurrentIp();
    const bool wifi_connected = !live_ip.empty();
    if (tick_counter_ > 16) {
        if (!wifi_connected && prev_wifi_connected_ && wifi_enabled_.load()) {
            PostNotification(NotifLevel::WARNING, "Mất WiFi", "Thiết bị đã mất kết nối mạng WiFi.");
        } else if (wifi_connected && !prev_wifi_connected_) {
            std::string ssid = WifiManager::GetInstance().GetSsid();
            PostNotification(NotifLevel::INFO, "Đã kết nối WiFi",
                             ssid.empty() ? "Đã kết nối mạng WiFi ổn định." : ("Mạng: " + ssid));
        }
    }
    prev_wifi_connected_ = wifi_connected;

    // 2. SD card status check
    struct stat st = {};
    const bool sd_ok = (stat("/sdcard", &st) == 0) && sd_mounted_.load(std::memory_order_relaxed);
    if (!sd_ok && prev_sd_ok_) {
        PostNotification(NotifLevel::WARNING, "Thẻ nhớ SD", "Không phát hiện thẻ SD hoặc lỗi đọc /sdcard.");
    } else if (sd_ok && !prev_sd_ok_) {
        PostNotification(NotifLevel::INFO, "Thẻ nhớ SD", "Thẻ nhớ SD đã sẵn sàng hoạt động.");
    }
    prev_sd_ok_ = sd_ok;

    // 3. Low RAM check
    size_t free_sram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if ((free_sram < 18 * 1024 || free_psram < 512 * 1024) && !low_ram_warned_) {
        low_ram_warned_ = true;
        char msg[96];
        snprintf(msg, sizeof(msg), "SRAM còn %u KB, PSRAM còn %u KB.",
                 static_cast<unsigned>(free_sram / 1024),
                 static_cast<unsigned>(free_psram / 1024));
        PostNotification(NotifLevel::ERROR_CRIT, "Cảnh báo thiếu RAM", msg);
    } else if (free_sram > 28 * 1024 && free_psram > 1024 * 1024) {
        low_ram_warned_ = false;
    }

    // 4. Music playback status notification
    auto& mp = MusicPlayer::GetInstance();
    if (mp.IsPlaying()) {
        std::string cur = mp.GetCurrentSong();
        if (!cur.empty() && cur != last_music_notif_song_) {
            last_music_notif_song_ = cur;
            PostNotification(NotifLevel::MUSIC, "Đang phát nhạc", cur);
        }
    } else {
        last_music_notif_song_.clear();
    }

    // 5. Auto Screen Saver idle check (when enabled)
    if (auto_screensaver_enabled_.load(std::memory_order_relaxed) &&
        current_app_.load(std::memory_order_acquire) != OsAppId::SCREENSAVER &&
        current_app_.load(std::memory_order_acquire) != OsAppId::NAVIGATION &&
        !(display_ != nullptr && display_->IsYoutubePlaybackActive())) {
        uint32_t now_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000ULL);
        uint32_t idle_ms = now_ms - last_touch_ms_.load(std::memory_order_relaxed);
        if (idle_ms >= screensaver_timeout_ms_.load(std::memory_order_relaxed)) {
            StartScreenSaver();
        }
    }
}
