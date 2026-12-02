#include "sesame_face_display.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <cstring>
#include <ctime>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include "application.h"
#include "board.h"
#include "display/lvgl_display/lvgl_theme.h"
#include "assets/lang_config.h"
#include "settings.h"
#include "music_player.h"
#include "smart_os_manager.h"
#include "config.h"
#include <cJSON.h>
#include <driver/gpio.h>
#include "jpeg_to_image.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"

#define TAG "SesameFaceDisplay"

static bool IsYoutubeJpeg320x240(const uint8_t* data, size_t size) {
    if (data == nullptr || size < 4 || data[0] != 0xFF || data[1] != 0xD8) {
        return false;
    }

    size_t offset = 2;
    while (offset + 1 < size) {
        if (data[offset++] != 0xFF) {
            return false;
        }
        while (offset < size && data[offset] == 0xFF) {
            ++offset;
        }
        if (offset >= size) {
            return false;
        }

        const uint8_t marker = data[offset++];
        if (marker == 0xD9 || marker == 0xDA) {
            return false;
        }
        if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            continue;
        }
        if (offset + 2 > size) {
            return false;
        }

        const size_t segment_size = (static_cast<size_t>(data[offset]) << 8) | data[offset + 1];
        if (segment_size < 2 || segment_size > size - offset) {
            return false;
        }

        const bool is_start_of_frame =
            (marker >= 0xC0 && marker <= 0xC3) || (marker >= 0xC5 && marker <= 0xC7) ||
            (marker >= 0xC9 && marker <= 0xCB) || (marker >= 0xCD && marker <= 0xCF);
        if (is_start_of_frame) {
            if (segment_size < 8) {
                return false;
            }
            const size_t height = (static_cast<size_t>(data[offset + 3]) << 8) | data[offset + 4];
            const size_t width = (static_cast<size_t>(data[offset + 5]) << 8) | data[offset + 6];
            return width == 320 && height == 240;
        }

        offset += segment_size;
    }
    return false;
}


// Chuẩn hóa chuỗi tiếng Việt giữ trọn vẹn dấu tiếng Việt theo bảng font Noto Sans Common
static std::string SanitizeVietnamese(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ) {
        unsigned char c = (unsigned char)input[i];
        if (c < 0x80) {
            out.push_back((char)c);
            i++;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < input.size()) {
            out.push_back((char)c);
            out.push_back(input[i + 1]);
            i += 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < input.size()) {
            uint32_t cp = ((c & 0x0F) << 12) | (((unsigned char)input[i + 1] & 0x3F) << 6) | ((unsigned char)input[i + 2] & 0x3F);
            switch (cp) {
                case 0x1EB5: // ẵ -> ắ
                    out.append("\xE1\xBA\xAF"); break;
                case 0x1EB9: // ẹ -> e
                    out.push_back('e'); break;
                case 0x1EE1: // ỡ -> ớ
                    out.append("\xE1\xBB\x9B"); break;
                case 0x1EF3: case 0x1EF7: case 0x1EF9: case 0x1EF5: // ỳ, ỷ, ỹ, ỵ -> ý
                    out.append("\xC3\xBD"); break;
                case 0x1ED8: // Ộ -> ộ
                    out.append("\xE1\xBB\x99"); break;
                case 0x1EA0: case 0x1EA2: // Ạ, Ả -> A
                    out.push_back('A'); break;
                case 0x1EAC: // Ậ -> ậ
                    out.append("\xE1\xBA\xAD"); break;
                case 0x1EE8: // Ứ -> ứ
                    out.append("\xE1\xBB\xA9"); break;
                case 0x1EEA: // Ừ -> ư
                    out.append("\xE1\xBB\xAB"); break;
                case 0x1EEC: // Ử -> ử
                    out.append("\xE1\xBB\xAD"); break;
                case 0x1EEE: // Ữ -> ữ
                    out.append("\xE1\xBB\xAF"); break;
                case 0x1EF0: // Ự -> ự
                    out.append("\xE1\xBB\xB1"); break;
                default:
                    if (cp >= 0x2000 && cp <= 0x2BFF) {
                        out.push_back(' ');
                    } else {
                        out.append(input.substr(i, 3));
                    }
                    break;
            }
            i += 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < input.size()) {
            out.push_back(' ');
            i += 4;
        } else {
            i++;
        }
    }
    return out;
}

SesameFaceDisplay::SesameFaceDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                                     int width, int height, int offset_x, int offset_y,
                                     bool mirror_x, bool mirror_y, bool swap_xy)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y,
                    swap_xy, true) {
    LoadRgbSettings();
    // Cấu hình chân LED tích hợp GPIO 42
    gpio_config_t led_io_conf = {
        .pin_bit_mask = (1ULL << BUILTIN_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&led_io_conf);
    gpio_set_level(BUILTIN_LED_GPIO, 0);

}


SesameFaceDisplay::~SesameFaceDisplay() {
    HideYoutubeOverlay();
    for (int i = 0; i < 2; ++i) {
        if (yt_frame_buffers_[i] != nullptr) {
            heap_caps_free(yt_frame_buffers_[i]);
            yt_frame_buffers_[i] = nullptr;
        }
    }
    {
        DisplayLockGuard lock(this);
        if (anim_timer_ != nullptr) {
            lv_timer_delete(anim_timer_);
            anim_timer_ = nullptr;
        }
        if (gif_controller_) {
            gif_controller_->Stop();
            gif_controller_.reset();
        }
    }
}

std::string SesameFaceDisplay::SanitizeText(const std::string& input) {
    return SanitizeVietnamese(input);
}

const lv_font_t* SesameFaceDisplay::GetTextFont() const {
    if (current_theme_ == nullptr) return nullptr;
    auto* t = static_cast<LvglTheme*>(current_theme_);
    return (t->text_font() != nullptr) ? t->text_font()->font() : nullptr;
}

const lv_font_t* SesameFaceDisplay::GetIconFont() const {
    if (current_theme_ == nullptr) return nullptr;
    auto* t = static_cast<LvglTheme*>(current_theme_);
    return (t->icon_font() != nullptr) ? t->icon_font()->font() : nullptr;
}

const lv_font_t* SesameFaceDisplay::GetLargeIconFont() const {
    if (current_theme_ == nullptr) return nullptr;
    auto* t = static_cast<LvglTheme*>(current_theme_);
    return (t->large_icon_font() != nullptr) ? t->large_icon_font()->font() : nullptr;
}

void SesameFaceDisplay::SetRobotFaceVisible(bool visible) {
    DisplayLockGuard lock(this);
    robot_face_visible_ = visible;
    if (robot_face_root_ != nullptr) {
        if (visible) {
            lv_obj_clear_flag(robot_face_root_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(robot_face_root_);
        } else {
            lv_obj_add_flag(robot_face_root_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (visible) {
        if (!gif_controller_ && !youtube_video_active_.load(std::memory_order_relaxed)) {
            SetEmotionInternal(current_emotion_.empty() ? "0" : current_emotion_.c_str());
        } else if (gif_controller_ && !youtube_video_active_.load(std::memory_order_relaxed)) {
            gif_controller_->Resume();
        }
    } else if (!fullscreen_gif_mode_) {
        if (face_img_ != nullptr) {
            lv_image_set_src(face_img_, nullptr);
        }
        if (gif_controller_) {
            gif_controller_->Stop();
            gif_controller_.reset();
        }
    }
}

void SesameFaceDisplay::SetFullScreenGifMode(bool enable, lv_obj_t* host_layer) {
    DisplayLockGuard lock(this);
    fullscreen_gif_mode_ = enable;
    screensaver_face_img_ = nullptr;
    if (enable && host_layer != nullptr) {
        screensaver_face_img_ = lv_image_create(host_layer);
        lv_obj_center(screensaver_face_img_);
        lv_obj_clear_flag(screensaver_face_img_, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));
        if (!gif_controller_) {
            SetEmotionInternal(current_emotion_.empty() ? "0" : current_emotion_.c_str());
        }
        if (gif_controller_ && gif_controller_->IsLoaded()) {
            lv_image_set_src(screensaver_face_img_, gif_controller_->image_dsc());
            uint16_t gh = gif_controller_->height();
            if (gh > 0) {
                uint32_t scale = (232 * LV_SCALE_NONE) / gh;
                lv_image_set_scale(screensaver_face_img_, scale);
            }
            lv_obj_center(screensaver_face_img_);
            gif_controller_->Resume();
        }
    } else {
        if (robot_face_visible_) {
            if (!gif_controller_) {
                SetEmotionInternal(current_emotion_.empty() ? "0" : current_emotion_.c_str());
            } else {
                if (face_img_ != nullptr) {
                    lv_image_set_src(face_img_, gif_controller_->image_dsc());
                }
                gif_controller_->Resume();
            }
        } else {
            if (face_img_ != nullptr) {
                lv_image_set_src(face_img_, nullptr);
            }
            if (gif_controller_) {
                gif_controller_->Stop();
                gif_controller_.reset();
            }
        }
    }
}

void SesameFaceDisplay::ApplyFont() {
    if (current_theme_ == nullptr) return;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    if (lvgl_theme->text_font() && lvgl_theme->text_font()->font()) {
        const lv_font_t* font = lvgl_theme->text_font()->font();
        auto screen = lv_screen_active();
        lv_obj_set_style_text_font(screen, font, 0);

        if (notif_msg_label_) lv_obj_set_style_text_font(notif_msg_label_, font, 0);
        if (weather_city_) lv_obj_set_style_text_font(weather_city_, font, 0);
        if (weather_cond_) lv_obj_set_style_text_font(weather_cond_, font, 0);
        if (clock_digital_time_label_) lv_obj_set_style_text_font(clock_digital_time_label_, font, 0);
        if (clock_date_label_) lv_obj_set_style_text_font(clock_date_label_, font, 0);
        if (custom_status_label_) lv_obj_set_style_text_font(custom_status_label_, font, 0);
        if (header_ip_) lv_obj_set_style_text_font(header_ip_, font, 0);
        if (header_title_) lv_obj_set_style_text_font(header_title_, font, 0);
        if (header_batt_) lv_obj_set_style_text_font(header_batt_, font, 0);
        SmartOsManager::GetInstance().RefreshTextFontInternal();
    }
}

void SesameFaceDisplay::SetupUI() {
    Display::SetupUI();

    {
    DisplayLockGuard lock(this);

    auto screen = lv_screen_active();
    lv_obj_clean(screen);

    // Nền Dark Cyber Midnight siêu sắc nét
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x080C14), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    // Container Robot Face Mode (320 x 206 px, nằm phía trên thanh điều hướng OS 34px)
    robot_face_root_ = lv_obj_create(screen);
    lv_obj_set_size(robot_face_root_, 320, 206);
    lv_obj_set_pos(robot_face_root_, 0, 0);
    lv_obj_set_style_bg_color(robot_face_root_, lv_color_hex(0x080C14), 0);
    lv_obj_set_style_bg_opa(robot_face_root_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(robot_face_root_, 0, 0);
    lv_obj_set_style_radius(robot_face_root_, 0, 0);
    lv_obj_set_style_pad_all(robot_face_root_, 0, 0);
    lv_obj_clear_flag(robot_face_root_, LV_OBJ_FLAG_SCROLLABLE);

    // =========================================================================
    // 1. NEON HEADER BAR (320 x 22 px)
    // =========================================================================
    neon_header_ = lv_obj_create(robot_face_root_);
    lv_obj_set_size(neon_header_, 320, 22);
    lv_obj_align(neon_header_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_radius(neon_header_, 0, 0);
    lv_obj_set_style_bg_color(neon_header_, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_bg_opa(neon_header_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(neon_header_, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(neon_header_, 2, 0);
    lv_obj_set_style_border_side(neon_header_, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_pad_hor(neon_header_, 8, 0);
    lv_obj_set_style_pad_ver(neon_header_, 0, 0);
    lv_obj_set_flex_flow(neon_header_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(neon_header_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(neon_header_, LV_SCROLLBAR_MODE_OFF);

    // Header Trái: Status Dot + Logo
    lv_obj_t* h_left = lv_obj_create(neon_header_);
    lv_obj_set_size(h_left, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(h_left, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(h_left, 0, 0);
    lv_obj_set_style_pad_all(h_left, 0, 0);
    lv_obj_set_flex_flow(h_left, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(h_left, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    header_status_dot_ = lv_obj_create(h_left);
    lv_obj_set_size(header_status_dot_, 7, 7);
    lv_obj_set_style_radius(header_status_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(header_status_dot_, lv_color_hex(0x10B981), 0);
    lv_obj_set_style_border_width(header_status_dot_, 0, 0);
    lv_obj_set_style_margin_right(header_status_dot_, 5, 0);

    header_title_ = lv_label_create(h_left);
    lv_obj_set_style_text_color(header_title_, lv_color_hex(0x00F5FF), 0);
    lv_label_set_text(header_title_, "ANH TÚ");

    // Header Giữa: IP Web Companion
    header_ip_ = lv_label_create(neon_header_);
    lv_obj_set_style_text_color(header_ip_, lv_color_hex(0x94A3B8), 0);
    lv_label_set_text(header_ip_, "Chờ WiFi...");

    // Header Phải: Pin
    lv_obj_t* h_right = lv_obj_create(neon_header_);
    lv_obj_set_size(h_right, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(h_right, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(h_right, 0, 0);
    lv_obj_set_style_pad_all(h_right, 0, 0);
    lv_obj_set_flex_flow(h_right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(h_right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    header_batt_ = lv_label_create(h_right);
    lv_obj_set_style_text_color(header_batt_, lv_color_hex(0x10B981), 0);
    lv_label_set_text(header_batt_, "Pin: 100%");

    // =========================================================================
    // 2. ZONE MID: Container chính (314 x 154 px) - ROBOT FACE GIF TRUNG TÂM
    // =========================================================================
    mid_container_ = lv_obj_create(robot_face_root_);
    lv_obj_set_size(mid_container_, 314, 154);
    lv_obj_align(mid_container_, LV_ALIGN_TOP_MID, 0, 23);
    lv_obj_set_style_bg_opa(mid_container_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mid_container_, 0, 0);
    lv_obj_set_style_pad_all(mid_container_, 0, 0);
    lv_obj_set_flex_flow(mid_container_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mid_container_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(mid_container_, LV_SCROLLBAR_MODE_OFF);

    // Card Khuôn Mặt Robot GIF Hoạt Hình To & Nổi Bật (310 x 150 px - Chạm để nói chuyện AI)
    ai_card_ = lv_obj_create(mid_container_);
    lv_obj_set_size(ai_card_, 310, 150);
    lv_obj_center(ai_card_);
    lv_obj_set_style_bg_color(ai_card_, lv_color_hex(0x070B14), 0);
    lv_obj_set_style_radius(ai_card_, 12, 0);
    lv_obj_set_style_border_color(ai_card_, lv_color_hex(0x00F5FF), 0);
    lv_obj_set_style_border_width(ai_card_, 2, 0);
    lv_obj_set_style_pad_all(ai_card_, 4, 0);
    lv_obj_set_scrollbar_mode(ai_card_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(ai_card_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ai_card_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(ai_card_, [](lv_event_t*) {
        MusicPlayer::GetInstance().Stop();
        Application::GetInstance().Schedule([]() {
            Application::GetInstance().ToggleChatState();
        });
    }, LV_EVENT_CLICKED, nullptr);

    // Màn hình kính OLED cong rộng 300 x 140 px hiển thị 74 biểu cảm robot
    face_visor_ = lv_obj_create(ai_card_);
    lv_obj_set_size(face_visor_, 300, 140);
    lv_obj_center(face_visor_);
    lv_obj_set_style_bg_color(face_visor_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_radius(face_visor_, 10, 0);
    lv_obj_set_style_border_color(face_visor_, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(face_visor_, 1, 0);
    lv_obj_set_style_pad_all(face_visor_, 0, 0);
    lv_obj_set_scrollbar_mode(face_visor_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(face_visor_, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    face_img_ = lv_image_create(face_visor_);
    lv_obj_center(face_img_);
    lv_obj_clear_flag(face_img_, (lv_obj_flag_t)(LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE));

    // Đặt các con trỏ thẻ cũ về nullptr an toàn
    clock_card_ = nullptr;
    dial_circle_ = nullptr;
    hour_hand_line_ = nullptr;
    min_hand_line_ = nullptr;
    sec_hand_line_ = nullptr;
    center_cap_ = nullptr;
    sub_clock_box_ = nullptr;
    clock_digital_time_label_ = nullptr;
    clock_date_label_ = nullptr;
    right_col_ = nullptr;
    weather_card_ = nullptr;
    weather_city_ = nullptr;
    weather_icon_ = nullptr;
    weather_temp_ = nullptr;
    weather_hum_ = nullptr;
    weather_cond_ = nullptr;

    // =========================================================================
    // 3. BOTTOM SLIM STATUS & CHAT BAR (314 x 24 px)
    // =========================================================================
    notif_card_ = lv_obj_create(robot_face_root_);
    lv_obj_set_size(notif_card_, 314, 24);
    lv_obj_align(notif_card_, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_set_style_bg_color(notif_card_, lv_color_hex(0x0F172A), 0);
    lv_obj_set_style_radius(notif_card_, 6, 0);
    lv_obj_set_style_border_color(notif_card_, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_border_width(notif_card_, 2, 0);
    lv_obj_set_style_pad_hor(notif_card_, 8, 0);
    lv_obj_set_style_pad_ver(notif_card_, 2, 0);
    lv_obj_set_scrollbar_mode(notif_card_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(notif_card_, LV_OBJ_FLAG_SCROLLABLE);

    custom_status_label_ = lv_label_create(notif_card_);
    lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
    lv_obj_set_width(custom_status_label_, 298);
    lv_label_set_long_mode(custom_status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(custom_status_label_, "Sẵn sàng nhận lệnh giọng nói ('Hi Robot')");

    // Cập nhật font chữ
    ApplyFont();

    // Khởi tạo hoạt ảnh GIF robot đầu tiên
    SetEmotionInternal("0");

    // Khởi tạo persistent ping-pong buffers cho YouTube (0 heap allocation khi phát video)
    for (int i = 0; i < 2; ++i) {
        if (yt_frame_buffers_[i] == nullptr) {
            yt_frame_buffers_[i] = static_cast<uint8_t*>(
                heap_caps_aligned_alloc(16, 320 * 240 * sizeof(uint16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (yt_frame_buffers_[i] == nullptr) {
                yt_frame_buffers_[i] = static_cast<uint8_t*>(
                    heap_caps_aligned_alloc(16, 320 * 240 * sizeof(uint16_t),
                                            MALLOC_CAP_8BIT));
            }
        }
        if (yt_frame_buffers_[i] != nullptr) {
            memset(&yt_image_dsc_[i], 0, sizeof(yt_image_dsc_[i]));
            yt_image_dsc_[i].header.magic = LV_IMAGE_HEADER_MAGIC;
            yt_image_dsc_[i].header.cf = LV_COLOR_FORMAT_RGB565;
            yt_image_dsc_[i].header.w = 320;
            yt_image_dsc_[i].header.h = 240;
            yt_image_dsc_[i].header.stride = 320 * sizeof(uint16_t);
            yt_image_dsc_[i].data = yt_frame_buffers_[i];
            yt_image_dsc_[i].data_size = 320 * 240 * sizeof(uint16_t);
        }
    }

    // Overlay video nằm trên dashboard, được ẩn cho tới khi có frame YouTube đầu tiên.
    youtube_overlay_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(youtube_overlay_, 320, 240);
    lv_obj_center(youtube_overlay_);
    lv_obj_set_style_bg_color(youtube_overlay_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(youtube_overlay_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(youtube_overlay_, 0, 0);
    lv_obj_set_style_pad_all(youtube_overlay_, 0, 0);
    lv_obj_clear_flag(youtube_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    youtube_image_ = lv_image_create(youtube_overlay_);
    lv_obj_set_size(youtube_image_, 320, 240);
    lv_obj_center(youtube_image_);
    youtube_waiting_label_ = lv_label_create(youtube_overlay_);
    lv_obj_set_width(youtube_waiting_label_, 280);
    lv_obj_set_style_text_align(youtube_waiting_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(youtube_waiting_label_, lv_color_hex(0xE2E8F0), 0);
    lv_label_set_text(youtube_waiting_label_, "Đang chờ video từ máy tính\nChạm 2 lần để thoát");
    lv_obj_center(youtube_waiting_label_);
    lv_obj_add_flag(youtube_overlay_, LV_OBJ_FLAG_HIDDEN);

    // Keep the former RGB bezel styling fixed and the onboard LED off.
    UpdateRgbBorders();

    // Run UI updates in LVGL's own task, which already owns the display lock.
    anim_timer_ = lv_timer_create(LvglTickTask, 100, this);
    if (anim_timer_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create UI update timer");
    }
    } // End DisplayLockGuard scope before initializing SmartOsManager

    SmartOsManager::GetInstance().Init(this);
}

void SesameFaceDisplay::ShowYoutubeWaiting() {
    std::unique_ptr<LvglImage> previous_frame;
    {
        DisplayLockGuard lock(this);
        youtube_video_active_.store(true, std::memory_order_relaxed);
        youtube_waiting_hidden_.store(false, std::memory_order_relaxed);
        lv_timer_enable(false);
        if (gif_controller_) {
            gif_controller_->Pause();
        }
        if (youtube_overlay_ == nullptr || youtube_image_ == nullptr) {
            return;
        }
        previous_frame = std::move(youtube_frame_);
        lv_image_set_src(youtube_image_, nullptr);
        lv_obj_add_flag(youtube_image_, LV_OBJ_FLAG_HIDDEN);
        if (youtube_waiting_label_ != nullptr) {
            lv_obj_clear_flag(youtube_waiting_label_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_move_foreground(youtube_overlay_);
        lv_obj_clear_flag(youtube_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    SmartOsManager::GetInstance().OnYoutubeStateChanged(true);
}

void SesameFaceDisplay::UpdateClockHands(int hour, int min, int sec) {
    const int cx = 76;
    const int cy = 64;

    // Kim Giờ: dài 22px (chỉ quét trong nửa trên mặt đồng hồ)
    float ang_h = (hour % 12 + min / 60.0f) * (2.0f * M_PI / 12.0f) - M_PI / 2.0f;
    hour_pts_[0] = { (lv_value_precise_t)cx, (lv_value_precise_t)cy };
    hour_pts_[1] = { (lv_value_precise_t)(cx + (int)roundf(22.0f * cosf(ang_h))),
                     (lv_value_precise_t)(cy + (int)roundf(22.0f * sinf(ang_h))) };
    if (hour_hand_line_) lv_line_set_points(hour_hand_line_, hour_pts_, 2);

    // Kim Phút: dài 36px (không chạm ô sub-clock bên dưới)
    float ang_m = (min + sec / 60.0f) * (2.0f * M_PI / 60.0f) - M_PI / 2.0f;
    min_pts_[0] = { (lv_value_precise_t)cx, (lv_value_precise_t)cy };
    min_pts_[1] = { (lv_value_precise_t)(cx + (int)roundf(36.0f * cosf(ang_m))),
                    (lv_value_precise_t)(cy + (int)roundf(36.0f * sinf(ang_m))) };
    if (min_hand_line_) lv_line_set_points(min_hand_line_, min_pts_, 2);

    // Kim Giây: dài 46px thanh mảnh, đối trọng 10px (đỉnh dưới max y=110, cách ô số 16px)
    float ang_s = sec * (2.0f * M_PI / 60.0f) - M_PI / 2.0f;
    sec_pts_[0] = { (lv_value_precise_t)(cx - (int)roundf(10.0f * cosf(ang_s))),
                    (lv_value_precise_t)(cy - (int)roundf(10.0f * sinf(ang_s))) };
    sec_pts_[1] = { (lv_value_precise_t)(cx + (int)roundf(46.0f * cosf(ang_s))),
                    (lv_value_precise_t)(cy + (int)roundf(46.0f * sinf(ang_s))) };
    if (sec_hand_line_) lv_line_set_points(sec_hand_line_, sec_pts_, 2);
}

void SesameFaceDisplay::UpdatePeriodicStats() {
    time_t now = time(nullptr);
    struct tm tm_info;
    localtime_r(&now, &tm_info);

    if (tm_info.tm_year > 120) { // Đã đồng bộ NTP
        UpdateClockHands(tm_info.tm_hour, tm_info.tm_min, tm_info.tm_sec);

        char time_str[16];
        snprintf(time_str, sizeof(time_str), "%02d:%02d", tm_info.tm_hour, tm_info.tm_min);
        if (clock_digital_time_label_ != nullptr) lv_label_set_text(clock_digital_time_label_, time_str);

        static const char* wd[] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};
        char date_str[32];
        snprintf(date_str, sizeof(date_str), "%s, %02d/%02d", wd[tm_info.tm_wday % 7], tm_info.tm_mday, tm_info.tm_mon + 1);
        if (clock_date_label_ != nullptr) lv_label_set_text(clock_date_label_, date_str);
    } else {
        int sec = (anim_tick_ / 10) % 60;
        int min = (anim_tick_ / 600) % 60;
        UpdateClockHands(10, min, sec);

        char time_str[16];
        snprintf(time_str, sizeof(time_str), "10:%02d", min);
        if (clock_digital_time_label_ != nullptr) lv_label_set_text(clock_digital_time_label_, time_str);
        if (clock_date_label_ != nullptr) lv_label_set_text(clock_date_label_, "Thứ Hai, 20/10");
    }

    // Pin
    int batt_level = 100;
    bool charging = false, discharging = false;
    auto& board = Board::GetInstance();
    if (board.GetBatteryLevel(batt_level, charging, discharging)) {
        if (header_batt_ != nullptr) {
            char b_buf[16];
            snprintf(b_buf, sizeof(b_buf), "Pin: %d%%%s", batt_level, charging ? "+" : "");
            lv_label_set_text(header_batt_, b_buf);
        }
    }

    auto& app = Application::GetInstance();
    DeviceState ds = app.GetDeviceState();

    // Cập nhật trạng thái hiển thị phát nhạc nếu đang phát nhạc
    if (MusicPlayer::GetInstance().IsPlaying()) {
        if (!has_new_notif_ && custom_status_label_ != nullptr) {
            std::string cur = MusicPlayer::GetInstance().GetCurrentSong();
            std::string s = "🎵 Đang phát: " + (cur.empty() ? "Nhạc thẻ nhớ" : cur);
            lv_label_set_text(custom_status_label_, s.c_str());
            lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0xFBBF24), 0);
        }
    }

    // Tự động chuyển đổi hiển thị biểu cảm GIF khi đang mở Robot Face hoặc Screen Saver
    if (!youtube_video_active_.load(std::memory_order_relaxed) &&
        (robot_face_visible_ || fullscreen_gif_mode_) && auto_cycle_ &&
        (ds != kDeviceStateListening && ds != kDeviceStateSpeaking)) {
        // Cứ mỗi 5 giây (50 ticks x 100ms) chuyển sang 1 biểu cảm tiếp theo
        if (anim_tick_ - last_cycle_tick_ >= 50) {
            last_cycle_tick_ = anim_tick_;
            CycleNextEmotionInternal();
        }
    }

    // Xử lý đếm lùi thông báo
    if (has_new_notif_) {
        if (notif_show_ticks_ > 0) {
            notif_show_ticks_--;
            uint32_t border_col = (notif_show_ticks_ % 6 < 3) ? 0xEC4899 : 0x00F5FF;
            if (notif_card_ != nullptr) {
                lv_obj_set_style_border_color(notif_card_, lv_color_hex(border_col), 0);
                lv_obj_set_style_border_width(notif_card_, 2, 0);
            }
        } else {
            has_new_notif_ = false;
            if (notif_card_ != nullptr) {
                lv_obj_set_style_border_color(notif_card_, lv_color_hex(0x1E293B), 0);
                lv_obj_set_style_border_width(notif_card_, 2, 0);
            }
        }
    }
}


// Chuyển đổi mã màu RGB kèm độ sáng (0 - 100%) thành lv_color_t
void SesameFaceDisplay::SetRgbMode(RgbEffectMode) {
    DisplayLockGuard lock(this);
    rgb_mode_ = RGB_MODE_OFF;
    rgb_enabled_ = false;
    UpdateRgbBorders();
    SaveRgbSettings();
}

void SesameFaceDisplay::SetRgbEnabled(bool) {
    DisplayLockGuard lock(this);
    rgb_enabled_ = false;
    rgb_mode_ = RGB_MODE_OFF;
    UpdateRgbBorders();
    SaveRgbSettings();
}

void SesameFaceDisplay::SetRgbCustomColor(uint8_t, uint8_t, uint8_t) {
    DisplayLockGuard lock(this);
    rgb_enabled_ = false;
    rgb_mode_ = RGB_MODE_OFF;
    UpdateRgbBorders();
    SaveRgbSettings();
}

std::string SesameFaceDisplay::GetRgbHexColor() const {
    char buf[10];
    snprintf(buf, sizeof(buf), "#%02X%02X%02X", rgb_r_, rgb_g_, rgb_b_);
    return std::string(buf);
}

void SesameFaceDisplay::SetRgbHexColor(const std::string& hex) {
    std::string h = hex;
    if (!h.empty() && h[0] == '#') {
        h = h.substr(1);
    }
    if (h.length() == 6) {
        uint32_t val = (uint32_t)strtoul(h.c_str(), nullptr, 16);
        uint8_t r = (val >> 16) & 0xFF;
        uint8_t g = (val >> 8) & 0xFF;
        uint8_t b = val & 0xFF;
        SetRgbCustomColor(r, g, b);
    }
}

void SesameFaceDisplay::SetRgbBrightness(uint8_t brightness) {
    DisplayLockGuard lock(this);
    if (brightness > 100) brightness = 100;
    rgb_brightness_ = brightness;
    UpdateRgbBorders();
    SaveRgbSettings();
}

void SesameFaceDisplay::SetRgbSpeed(uint8_t speed) {
    DisplayLockGuard lock(this);
    if (speed < 1) speed = 1;
    if (speed > 10) speed = 10;
    rgb_speed_ = speed;
    SaveRgbSettings();
}

void SesameFaceDisplay::AddRgbFavorite(const std::string& name, const std::string& hex, RgbEffectMode mode, uint8_t brightness, uint8_t speed) {
    DisplayLockGuard lock(this);
    RgbFavoriteItem item;
    char id_buf[32];
    snprintf(id_buf, sizeof(id_buf), "fav_%llu", (unsigned long long)(esp_timer_get_time() / 1000));
    item.id = id_buf;
    item.name = name.empty() ? ("Màu " + hex) : name;
    item.hex = hex;
    item.mode = mode;
    item.brightness = (brightness > 100) ? 100 : brightness;
    item.speed = (speed < 1 || speed > 10) ? 5 : speed;

    std::string h = hex;
    if (!h.empty() && h[0] == '#') h = h.substr(1);
    if (h.length() == 6) {
        uint32_t val = (uint32_t)strtoul(h.c_str(), nullptr, 16);
        item.r = (val >> 16) & 0xFF;
        item.g = (val >> 8) & 0xFF;
        item.b = val & 0xFF;
    } else {
        item.r = rgb_r_;
        item.g = rgb_g_;
        item.b = rgb_b_;
    }

    rgb_favorites_.push_back(item);
    SaveRgbSettings();
    ESP_LOGI(TAG, "Added RGB Favorite: %s (%s, mode %d)", item.name.c_str(), item.hex.c_str(), (int)item.mode);
}

void SesameFaceDisplay::DeleteRgbFavorite(const std::string& id) {
    DisplayLockGuard lock(this);
    for (auto it = rgb_favorites_.begin(); it != rgb_favorites_.end(); ++it) {
        if (it->id == id) {
            ESP_LOGI(TAG, "Deleted RGB Favorite: %s", it->name.c_str());
            rgb_favorites_.erase(it);
            SaveRgbSettings();
            break;
        }
    }
}

void SesameFaceDisplay::ApplyRgbFavorite(const std::string& id) {
    DisplayLockGuard lock(this);
    for (const auto& fav : rgb_favorites_) {
        if (fav.id == id) {
            rgb_r_ = fav.r;
            rgb_g_ = fav.g;
            rgb_b_ = fav.b;
            rgb_mode_ = RGB_MODE_OFF;
            rgb_brightness_ = fav.brightness;
            rgb_speed_ = fav.speed;
            rgb_enabled_ = false;
            UpdateRgbBorders();
            SaveRgbSettings();
            ESP_LOGI(TAG, "Applied RGB Favorite: %s", fav.name.c_str());
            break;
        }
    }
}

void SesameFaceDisplay::LoadRgbSettings() {
    Settings s("rgb_cfg", false);
    // Ignore stale settings from previous firmware versions: RGB is disabled on this device.
    rgb_enabled_ = false;
    rgb_mode_ = RGB_MODE_OFF;
    rgb_r_ = s.GetInt("r", 0);
    rgb_g_ = s.GetInt("g", 245);
    rgb_b_ = s.GetInt("b", 255);
    rgb_brightness_ = s.GetInt("bri", 100);
    rgb_speed_ = s.GetInt("spd", 5);

    std::string fav_json = s.GetString("fav", "");
    rgb_favorites_.clear();
    if (!fav_json.empty()) {
        cJSON* root = cJSON_Parse(fav_json.c_str());
        if (root && cJSON_IsArray(root)) {
            int n = cJSON_GetArraySize(root);
            for (int i = 0; i < n; ++i) {
                cJSON* item = cJSON_GetArrayItem(root, i);
                if (item) {
                    RgbFavoriteItem fav;
                    cJSON* j_id = cJSON_GetObjectItem(item, "id");
                    cJSON* j_name = cJSON_GetObjectItem(item, "name");
                    cJSON* j_hex = cJSON_GetObjectItem(item, "hex");
                    cJSON* j_r = cJSON_GetObjectItem(item, "r");
                    cJSON* j_g = cJSON_GetObjectItem(item, "g");
                    cJSON* j_b = cJSON_GetObjectItem(item, "b");
                    cJSON* j_mode = cJSON_GetObjectItem(item, "mode");
                    cJSON* j_bri = cJSON_GetObjectItem(item, "bri");
                    cJSON* j_spd = cJSON_GetObjectItem(item, "spd");

                    if (j_id && j_id->valuestring) fav.id = j_id->valuestring;
                    if (j_name && j_name->valuestring) fav.name = j_name->valuestring;
                    if (j_hex && j_hex->valuestring) fav.hex = j_hex->valuestring;
                    if (j_r) fav.r = j_r->valueint;
                    if (j_g) fav.g = j_g->valueint;
                    if (j_b) fav.b = j_b->valueint;
                    if (j_mode) fav.mode = (RgbEffectMode)j_mode->valueint;
                    if (j_bri) fav.brightness = j_bri->valueint;
                    if (j_spd) fav.speed = j_spd->valueint;
                    rgb_favorites_.push_back(fav);
                }
            }
            cJSON_Delete(root);
        }
    }

    if (rgb_favorites_.empty()) {
        rgb_favorites_.push_back({"fav_1", "Xanh Băng Cyber", "#00f5ff", 0, 245, 255, RGB_MODE_BREATHING, 100, 5});
        rgb_favorites_.push_back({"fav_2", "Tím Huyền Ảo", "#a855f7", 168, 85, 247, RGB_MODE_RAINBOW_WAVE, 100, 6});
        rgb_favorites_.push_back({"fav_3", "Ngọn Lửa Ấm Áp", "#ff6b00", 255, 107, 0, RGB_MODE_FIRE, 100, 6});
        rgb_favorites_.push_back({"fav_4", "Xanh Lá Matrix", "#10b981", 16, 185, 129, RGB_MODE_CHASE, 100, 5});
    }
}

void SesameFaceDisplay::SaveRgbSettings() {
    Settings s("rgb_cfg", true);
    s.SetBool("en", rgb_enabled_);
    s.SetInt("mode", (int)rgb_mode_);
    s.SetInt("r", rgb_r_);
    s.SetInt("g", rgb_g_);
    s.SetInt("b", rgb_b_);
    s.SetInt("bri", rgb_brightness_);
    s.SetInt("spd", rgb_speed_);

    cJSON* root = cJSON_CreateArray();
    for (const auto& fav : rgb_favorites_) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "id", fav.id.c_str());
        cJSON_AddStringToObject(item, "name", fav.name.c_str());
        cJSON_AddStringToObject(item, "hex", fav.hex.c_str());
        cJSON_AddNumberToObject(item, "r", fav.r);
        cJSON_AddNumberToObject(item, "g", fav.g);
        cJSON_AddNumberToObject(item, "b", fav.b);
        cJSON_AddNumberToObject(item, "mode", (int)fav.mode);
        cJSON_AddNumberToObject(item, "bri", fav.brightness);
        cJSON_AddNumberToObject(item, "spd", fav.speed);
        cJSON_AddItemToArray(root, item);
    }
    char* json_str = cJSON_PrintUnformatted(root);
    if (json_str) {
        s.SetString("fav", json_str);
        cJSON_free(json_str);
    }
    cJSON_Delete(root);
}

void SesameFaceDisplay::UpdateRgbBorders() {
    const lv_color_t border_color = lv_color_hex(0x1E293B);
    if (neon_header_ != nullptr) lv_obj_set_style_border_color(neon_header_, border_color, 0);
    if (clock_card_ != nullptr) lv_obj_set_style_border_color(clock_card_, border_color, 0);
    if (dial_circle_ != nullptr) lv_obj_set_style_border_color(dial_circle_, border_color, 0);
    if (sub_clock_box_ != nullptr) lv_obj_set_style_border_color(sub_clock_box_, border_color, 0);
    if (weather_card_ != nullptr) lv_obj_set_style_border_color(weather_card_, border_color, 0);
    if (ai_card_ != nullptr) lv_obj_set_style_border_color(ai_card_, border_color, 0);
    if (face_visor_ != nullptr) lv_obj_set_style_border_color(face_visor_, lv_color_hex(0x0F172A), 0);
    if (notif_card_ != nullptr && !has_new_notif_) lv_obj_set_style_border_color(notif_card_, border_color, 0);
    gpio_set_level(BUILTIN_LED_GPIO, 0);
}

void SesameFaceDisplay::UpdateFaceFrame() {
    // Hoạt ảnh GIF tự động cập nhật từng khung hình qua lvgl_gif
}

// This callback runs from LVGL's timer handler while its display lock is held.
void SesameFaceDisplay::LvglTickTask(lv_timer_t* timer) {
    auto* self = static_cast<SesameFaceDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr) return;

    if (self->youtube_video_active_.load(std::memory_order_relaxed)) {
        return;
    }

    uint32_t tick = self->anim_tick_.fetch_add(1, std::memory_order_relaxed) + 1;

    // Cap nhat stats moi 1 giay (10 ticks x 100ms)
    if (tick % 10 == 0) {
        self->UpdatePeriodicStats();
    }
    self->UpdateFaceFrame();
}

void SesameFaceDisplay::SetEmojiCollection(std::shared_ptr<EmojiCollection> collection) {
    DisplayLockGuard lock(this);
    emoji_collection_ = collection;
    // Tự động khởi chạy GIF ngay khi bộ sưu tập GIF sẵn sàng
    SetEmotionInternal(current_emotion_.empty() ? "0" : current_emotion_.c_str());
}

const LvglImage* SesameFaceDisplay::GetGifImage(const std::string& name) {
    if (emoji_collection_ != nullptr) {
        const LvglImage* img = emoji_collection_->GetEmojiImage(name.c_str());
        if (img != nullptr) return img;
    }
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    if (lvgl_theme != nullptr && lvgl_theme->emoji_collection() != nullptr) {
        const LvglImage* img = lvgl_theme->emoji_collection()->GetEmojiImage(name.c_str());
        if (img != nullptr) return img;
    }
    // Tìm trực tiếp qua Assets partition (index.json & mmap)
    void* ptr = nullptr;
    size_t size = 0;
    std::string filename = name + ".gif";
    if (Assets::GetInstance().GetAssetData(filename, ptr, size)) {
        if (emoji_collection_ == nullptr) {
            emoji_collection_ = std::make_shared<EmojiCollection>();
        }
        auto* raw_img = new LvglRawImage(ptr, size);
        emoji_collection_->AddEmoji(name, raw_img);
        return raw_img;
    }
    return nullptr;
}

static const char* kAllGifs[74] = {
    "0", "UwU", "angry", "angry2", "angry3", "aot", "bee", "chong_mat", "cry", "cry2",
    "cuoi", "cuoi_khinh_bi", "dasai", "dasai2", "demon_slayer", "den_giao_thong", "den_pha", "den_pha_ex", "devil", "devil_2",
    "devil_eyes", "distracted", "egg", "gian_du", "glitch", "gundam", "hand_some", "happy_2", "hat_xi", "hat_xi_2",
    "hehe", "intro", "keep_it_up", "khoc", "leu_leu", "love", "love2", "mochi", "mochidoo", "music",
    "neon", "ngac_nhien", "ngap", "nheo_mat", "nhin_ben_phai", "nhin_ben_trai", "nhin_xuong", "noname", "police", "pong",
    "rain", "rainbow", "sakura", "samurai", "scared", "sleepy", "smile", "smirk", "speed", "speed_ex",
    "squint", "star", "sung_nuoc", "sung_nuoc_2", "sushi", "thong_long", "thu_nho", "toc_do", "turbo", "up_size_down",
    "wheels", "xi_khoi", "xi_lua", "yakura"
};

void SesameFaceDisplay::CycleNextEmotion() {
    DisplayLockGuard lock(this);
    CycleNextEmotionInternal();
}

void SesameFaceDisplay::CycleNextEmotionInternal() {
    if (lock_single_emotion_ && !auto_cycle_) return;
    lock_single_emotion_ = false;

    if (!combo_playlist_.empty()) {
        combo_idx_ = (combo_idx_ + 1) % combo_playlist_.size();
        SetEmotionInternal(combo_playlist_[combo_idx_].c_str());
    } else {
        current_cycle_idx_ = (current_cycle_idx_ + 1) % 74;
        SetEmotionInternal(kAllGifs[current_cycle_idx_]);
    }
}

void SesameFaceDisplay::SetEmotion(const char* emotion) {
    if (emotion == nullptr) return;
    if (youtube_video_active_.load(std::memory_order_relaxed)) return;
    DisplayLockGuard lock(this);
    SetEmotionInternal(emotion);
}

void SesameFaceDisplay::SetEmotionInternal(const char* emotion) {
    if (emotion == nullptr) return;
    if (youtube_video_active_.load(std::memory_order_relaxed)) return;
    current_emotion_ = emotion;
    last_cycle_tick_ = anim_tick_;

    std::string target_gif = emotion;
    if (target_gif == "neutral") {
        target_gif = "0";
    } else if (target_gif == "happy") {
        target_gif = "happy_2";
    } else if (target_gif == "sad") {
        target_gif = "cry";
    } else if (target_gif == "angry") {
        target_gif = "gian_du";
    } else if (target_gif == "shocked") {
        target_gif = "scared";
    } else if (target_gif == "confused") {
        target_gif = "chong_mat";
    } else if (target_gif == "thinking") {
        target_gif = "distracted";
    } else if (target_gif == "sleepy" || target_gif == "sleep") {
        target_gif = "sleepy";
    } else if (target_gif == "love") {
        target_gif = "love";
    } else if (target_gif == "music") {
        target_gif = "music";
    } else if (target_gif == "winking" || target_gif == "wink") {
        target_gif = "smirk";
    } else if (target_gif == "laughing" || target_gif == "laugh") {
        target_gif = "cuoi";
    }

    const LvglImage* img = GetGifImage(target_gif);
    if (img == nullptr && target_gif != "0") {
        img = GetGifImage("0");
    }

    // Dừng GIF cũ trước khi phát mới
    if (gif_controller_) {
        gif_controller_->Stop();
        gif_controller_.reset();
    }

    // Nếu không hiển thị Robot Face và không ở chế độ FullScreen GIF, giải phóng ~80KB decoder
    if (!robot_face_visible_ && !fullscreen_gif_mode_) {
        if (face_img_ != nullptr) {
            lv_image_set_src(face_img_, nullptr);
        }
        return;
    }

    // Phát hoạt ảnh GIF
    if (img != nullptr && img->IsGif()) {
        gif_controller_ = std::make_unique<LvglGif>(img->image_dsc());
        if (gif_controller_->IsLoaded()) {
            gif_controller_->SetFrameCallback([this]() {
                if (youtube_video_active_.load(std::memory_order_relaxed)) return;
                if (fullscreen_gif_mode_ && screensaver_face_img_ != nullptr && gif_controller_ != nullptr) {
                    lv_obj_invalidate(screensaver_face_img_);
                } else if (robot_face_visible_ && face_img_ != nullptr && gif_controller_ != nullptr) {
                    lv_obj_invalidate(face_img_);
                }
            });

            uint16_t gh = gif_controller_->height();
            if (fullscreen_gif_mode_ && screensaver_face_img_ != nullptr) {
                lv_image_set_src(screensaver_face_img_, gif_controller_->image_dsc());
                if (gh > 0) {
                    uint32_t scale = (232 * LV_SCALE_NONE) / gh;
                    lv_image_set_scale(screensaver_face_img_, scale);
                }
                lv_obj_center(screensaver_face_img_);
            } else if (face_img_ != nullptr) {
                lv_image_set_src(face_img_, gif_controller_->image_dsc());
                if (gh > 0) {
                    // Tự động scale vừa khít chiều cao visor kính 130px (kính cao 140px)
                    uint32_t scale = (130 * LV_SCALE_NONE) / gh;
                    lv_image_set_scale(face_img_, scale);
                }
                lv_obj_center(face_img_);
            }
            gif_controller_->Start();
        } else {
            ESP_LOGW(TAG, "Failed to load GIF for emotion: %s", target_gif.c_str());
            gif_controller_.reset();
        }
    }

    // Hiển thị tên biểu cảm ở thanh dưới nếu không có thông báo ưu tiên
    if (custom_status_label_ != nullptr && !has_new_notif_ && !MusicPlayer::GetInstance().IsPlaying()) {
        std::string s = "🎭 Biểu cảm: " + target_gif;
        lv_label_set_text(custom_status_label_, s.c_str());
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
    }
}

std::unique_ptr<LvglImage> SesameFaceDisplay::DecodeYoutubeFrame(const uint8_t* jpeg_data,
                                                                 size_t jpeg_len) {
    constexpr size_t kMaxYoutubeJpegBytes = 36 * 1024;
    if (jpeg_data == nullptr || jpeg_len == 0 || jpeg_len > kMaxYoutubeJpegBytes) {
        return nullptr;
    }
    if (!IsYoutubeJpeg320x240(jpeg_data, jpeg_len)) {
        return nullptr;
    }

    uint8_t* image_data = nullptr;
    size_t image_size = 0;
    size_t width = 0;
    size_t height = 0;
    size_t stride = 0;
    esp_err_t err = jpeg_to_image(jpeg_data, jpeg_len, &image_data, &image_size, &width, &height,
                                  &stride);
    if (err != ESP_OK) {
        if (image_data != nullptr) {
            heap_caps_free(image_data);
        }
        return nullptr;
    }

    if (width != 320 || height != 240 || stride < width * sizeof(uint16_t) ||
        image_size < stride * height) {
        heap_caps_free(image_data);
        return nullptr;
    }

    return std::make_unique<LvglAllocatedImage>(
        image_data, image_size, static_cast<int>(width), static_cast<int>(height),
        static_cast<int>(stride), LV_COLOR_FORMAT_RGB565);
}

bool SesameFaceDisplay::ShowYoutubeFrame(std::unique_ptr<LvglImage> next_frame) {
    if (next_frame == nullptr) {
        return false;
    }

    std::unique_ptr<LvglImage> previous_frame;
    {
        DisplayLockGuard lock(this);
        if (youtube_overlay_ == nullptr || youtube_image_ == nullptr) {
            return false;
        }
        previous_frame = std::move(youtube_frame_);
        youtube_frame_ = std::move(next_frame);
        lv_image_set_src(youtube_image_, youtube_frame_->image_dsc());
        lv_obj_clear_flag(youtube_image_, LV_OBJ_FLAG_HIDDEN);
        if (youtube_waiting_label_ != nullptr) {
            lv_obj_add_flag(youtube_waiting_label_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_move_foreground(youtube_overlay_);
        lv_obj_clear_flag(youtube_overlay_, LV_OBJ_FLAG_HIDDEN);
        youtube_video_active_.store(true, std::memory_order_relaxed);
    }
    return true;
}

bool SesameFaceDisplay::DecodeYoutubeFrameDirect(const uint8_t* jpeg_data, size_t jpeg_len, size_t target_buffer_idx) {
    if (jpeg_data == nullptr || jpeg_len == 0 || target_buffer_idx >= 2) {
        return false;
    }
    uint8_t* target_buf = yt_frame_buffers_[target_buffer_idx];
    if (target_buf == nullptr) {
        return false;
    }

    jpeg_dec_config_t config = DEFAULT_JPEG_DEC_CONFIG();
    config.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    config.rotate = JPEG_ROTATE_0D;

    jpeg_dec_handle_t jpeg_dec = nullptr;
    if (jpeg_dec_open(&config, &jpeg_dec) != JPEG_ERR_OK) {
        return false;
    }

    jpeg_dec_io_t io = {};
    io.inbuf = const_cast<uint8_t*>(jpeg_data);
    io.inbuf_len = static_cast<int>(jpeg_len);

    jpeg_dec_header_info_t header_info = {};
    if (jpeg_dec_parse_header(jpeg_dec, &io, &header_info) != JPEG_ERR_OK) {
        jpeg_dec_close(jpeg_dec);
        return false;
    }

    if (header_info.width != 320 || header_info.height != 240) {
        jpeg_dec_close(jpeg_dec);
        return false;
    }

    io.outbuf = target_buf;
    jpeg_error_t ret = jpeg_dec_process(jpeg_dec, &io);
    jpeg_dec_close(jpeg_dec);
    return (ret == JPEG_ERR_OK);
}

bool SesameFaceDisplay::ShowYoutubeFrameDirect(size_t buffer_idx) {
    if (buffer_idx >= 2 || yt_frame_buffers_[buffer_idx] == nullptr || panel_ == nullptr) {
        return false;
    }

    youtube_video_active_.store(true, std::memory_order_relaxed);
    if (!youtube_waiting_hidden_.exchange(true, std::memory_order_relaxed)) {
        Application::GetInstance().Schedule([this]() {
            DisplayLockGuard lock(this);
            if (youtube_waiting_label_ != nullptr) {
                lv_obj_add_flag(youtube_waiting_label_, LV_OBJ_FLAG_HIDDEN);
            }
            if (!SmartOsManager::GetInstance().IsYoutubeOsdVisible()) {
                lv_timer_enable(false);
            }
        });
    }
    esp_lcd_panel_draw_bitmap(panel_, 0, 0, 320, 240, yt_frame_buffers_[buffer_idx]);
    return true;
}

void SesameFaceDisplay::HideYoutubeOverlay() {
    std::unique_ptr<LvglImage> previous_frame;
    {
        DisplayLockGuard lock(this);
        youtube_video_active_.store(false, std::memory_order_relaxed);
        youtube_waiting_hidden_.store(false, std::memory_order_relaxed);
        lv_timer_enable(true);
        if (youtube_overlay_ != nullptr) {
            lv_obj_add_flag(youtube_overlay_, LV_OBJ_FLAG_HIDDEN);
        }
        if (youtube_image_ != nullptr) {
            lv_image_set_src(youtube_image_, nullptr);
        }
        previous_frame = std::move(youtube_frame_);
        if (gif_controller_ && (robot_face_visible_ || fullscreen_gif_mode_)) {
            gif_controller_->Resume();
        }
        lv_obj_invalidate(lv_screen_active());
    }
    SmartOsManager::GetInstance().OnYoutubeStateChanged(false);
}

void SesameFaceDisplay::SetStatus(const char* status) {
    if (youtube_video_active_.load(std::memory_order_relaxed)) return;
    DisplayLockGuard lock(this);
    if (custom_status_label_ == nullptr || status == nullptr) return;

    if (strcmp(status, Lang::Strings::LISTENING) == 0) {
        lv_label_set_text(custom_status_label_, "Đang lắng nghe bạn...");
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0xFBBF24), 0);
        SetEmotionInternal("thinking");
    } else if (strcmp(status, Lang::Strings::SPEAKING) == 0) {
        lv_label_set_text(custom_status_label_, "Đang trò chuyện cùng bạn...");
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x10B981), 0);
        SetEmotionInternal("happy");
    } else if (strcmp(status, Lang::Strings::CONNECTING) == 0) {
        lv_label_set_text(custom_status_label_, "Đang kết nối...");
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x38BDF8), 0);
        SetEmotionInternal("thinking");
    } else if (strcmp(status, Lang::Strings::STANDBY) == 0) {
        lv_label_set_text(custom_status_label_, "Sẵn sàng nhận lệnh giọng nói & thông báo");
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
        SetEmotionInternal("neutral");
    } else {
        std::string s_clean = SanitizeVietnamese(status);
        lv_label_set_text(custom_status_label_, s_clean.c_str());
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
    }
}

void SesameFaceDisplay::SetChatMessage(const char* role, const char* content) {
    if (youtube_video_active_.load(std::memory_order_relaxed)) return;
    DisplayLockGuard lock(this);
    if (content == nullptr) return;

    if (custom_status_label_ != nullptr) {
        if (content[0] == '\0') {
            lv_label_set_text(custom_status_label_, "Sẵn sàng nhận lệnh giọng nói ('Hi Robot')");
            lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
            return;
        }

        std::string c_clean = SanitizeVietnamese(content);
        std::string full_msg;
        if (strcmp(role, "user") == 0) {
            full_msg = "Bạn: " + c_clean;
            lv_label_set_text(custom_status_label_, full_msg.c_str());
            lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x38BDF8), 0);
        } else if (strcmp(role, "assistant") == 0) {
            full_msg = "ANH TÚ: " + c_clean;
            lv_label_set_text(custom_status_label_, full_msg.c_str());
            lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
        } else {
            full_msg = c_clean;
            lv_label_set_text(custom_status_label_, full_msg.c_str());
            lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0xFBBF24), 0);
        }
    }
    if (notif_msg_label_ != nullptr) {
        std::string c_clean = SanitizeVietnamese(content);
        lv_label_set_text(notif_msg_label_, c_clean.c_str());
    }
}

void SesameFaceDisplay::SetNotification(const std::string& app, const std::string& text) {
    if (youtube_video_active_.load(std::memory_order_relaxed)) return;
    DisplayLockGuard lock(this);
    notif_app_str_ = app;
    notif_text_str_ = text;
    has_new_notif_ = true;
    notif_show_ticks_ = 150; // 15 giây

    if (custom_status_label_ != nullptr) {
        std::string t_clean = SanitizeVietnamese(text);
        std::string badge = "[" + app + "] " + t_clean;
        lv_label_set_text(custom_status_label_, badge.c_str());
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0xEC4899), 0);
    }
    if (notif_msg_label_ != nullptr) {
        std::string t_clean = SanitizeVietnamese(text);
        lv_label_set_text(notif_msg_label_, t_clean.c_str());
    }
    ESP_LOGI(TAG, "Notification received: [%s] %s", app.c_str(), text.c_str());
    SmartOsManager::GetInstance().PostNotification(NotifLevel::INFO, app, text);
}

void SesameFaceDisplay::SetWeatherData(int temp_c, int humidity, const char* condition, const char* icon) {
    DisplayLockGuard lock(this);
    weather_temp_val_ = temp_c;
    weather_hum_val_  = humidity;
    weather_cond_str_ = condition ? condition : "";
    weather_icon_str_ = icon ? icon : "[Nắng]";
    if (weather_temp_ != nullptr) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d°C", temp_c);
        lv_label_set_text(weather_temp_, buf);
    }
    if (weather_hum_ != nullptr) {
        char buf[16];
        snprintf(buf, sizeof(buf), "Độ ẩm: %d%%", humidity);
        lv_label_set_text(weather_hum_, buf);
    }
    if (weather_cond_ != nullptr && condition != nullptr) {
        std::string cond_clean = SanitizeVietnamese(condition);
        lv_label_set_text(weather_cond_, cond_clean.c_str());
    }
    if (weather_icon_ != nullptr && icon != nullptr) {
        lv_label_set_text(weather_icon_, icon);
    }
}

void SesameFaceDisplay::SetIpAddress(const std::string& ip) {
    {
        DisplayLockGuard lock(this);
        ip_address_str_ = ip;
        if (header_ip_ != nullptr) {
            if (!ip.empty() && ip != "0.0.0.0") {
                lv_label_set_text(header_ip_, "● Wi-Fi Sẵn sàng");
            } else {
                lv_label_set_text(header_ip_, "○ Chưa kết nối mạng");
            }
        }
    }
    SmartOsManager::GetInstance().SetIpAddress(ip);
}

void SesameFaceDisplay::ShowNotification(const char* notification, int duration_ms) {
    if (notification != nullptr) {
        SetNotification("Hệ thống", notification);
    }
}

void SesameFaceDisplay::ShowNotification(const std::string& notification, int duration_ms) {
    SetNotification("Hệ thống", notification);
}

void SesameFaceDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (custom_status_label_ != nullptr) {
        lv_label_set_text(custom_status_label_, "Sẵn sàng nhận lệnh giọng nói & thông báo");
        lv_obj_set_style_text_color(custom_status_label_, lv_color_hex(0x00F5FF), 0);
    }
    if (notif_msg_label_ != nullptr) {
        lv_label_set_text(notif_msg_label_, "Nói 'Hi Robot' hoặc gửi thông báo từ điện thoại...");
    }
}

void SesameFaceDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);
    current_theme_ = theme;
    ApplyFont();
}

void SesameFaceDisplay::UpdateStatusBar(bool update_all) {
    // Header bar custom được cập nhật trong LVGL timer callback
}
