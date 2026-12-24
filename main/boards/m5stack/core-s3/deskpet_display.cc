#include "deskpet_display.h"
#include <esp_lvgl_port.h>
#include <esp_random.h>
#include <esp_timer.h>
#include "config.h"
#include "cubee/device_bootstrap.h"

void DeskpetDisplay::Start(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel) {
    lvgl_port_cfg_t config = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&config));
    lvgl_port_display_cfg_t screen_config{};
    screen_config.io_handle = io;
    screen_config.panel_handle = panel;
    screen_config.buffer_size = DISPLAY_WIDTH * 20;
    screen_config.hres = DISPLAY_WIDTH;
    screen_config.vres = DISPLAY_HEIGHT;
    screen_config.color_format = LV_COLOR_FORMAT_RGB565;
    screen_config.flags.buff_dma = true;
    screen_config.flags.swap_bytes = true;
    auto* display = lvgl_port_add_disp(&screen_config);
    if (!display || !lvgl_port_lock(0))
        abort();
    auto* screen = lv_display_get_screen_active(display);
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_text_color(screen, lv_color_white(), 0);
    lv_obj_set_style_text_font(screen, &lv_font_source_han_sans_sc_16_cjk, 0);
    face_ = cubee::DeskpetFace(esp_random());
    face_canvas_ = lv_canvas_create(screen);
    lv_canvas_set_buffer(face_canvas_, canvas_pixels_.data(), 128, 64, LV_COLOR_FORMAT_RGB565);
    lv_image_set_scale(face_canvas_, 640);
    lv_image_set_antialias(face_canvas_, false);
    lv_obj_center(face_canvas_);
    lv_obj_remove_flag(face_canvas_, LV_OBJ_FLAG_CLICKABLE);
    hint_ = lv_label_create(screen);
    lv_obj_align(hint_, LV_ALIGN_BOTTOM_MID, 0, -10);
    lv_label_set_text(hint_, "");
    lv_timer_create(
        [](lv_timer_t* timer) {
            static_cast<DeskpetDisplay*>(lv_timer_get_user_data(timer))->RefreshFace();
        },
        100, this);
    lvgl_port_unlock();
}

// 配网完成后隐藏文字，正常对话只显示表情。
void DeskpetDisplay::Show(const std::string& message) {
    if (!lvgl_port_lock(0))
        return;
    setup_ = !message.empty();
    previous_ = -1;
    lv_label_set_text(hint_, message.c_str());
    lvgl_port_unlock();
}

void DeskpetDisplay::RefreshFace() {
    const auto state = GetCubeeVoiceState();
    if (!setup_ && previous_ != static_cast<int>(state)) {
        previous_ = static_cast<int>(state);
        // 醒来动画一直等到收到媒体就绪事件，不用计时器猜测麦克风何时可用。
        using State = cubee::FaceState;
        const auto next = state == CubeeVoiceState::kStreaming    ? State::Listening
                          : state == CubeeVoiceState::kSpeaking   ? State::Speaking
                          : state == CubeeVoiceState::kConnecting ? State::Waking
                                                                  : State::Sleeping;
        if (next != face_.GetState())
            face_.SetState(next);
        lv_label_set_text(hint_, state == CubeeVoiceState::kMissingIdentity   ? "请检查设备身份分区"
                                 : state == CubeeVoiceState::kWakeUnavailable ? "请检查唤醒模型"
                                 : state == CubeeVoiceState::kFailed       ? "连接失败，请重新唤醒"
                                 : state == CubeeVoiceState::kReconnecting ? "网络重连中"
                                                                           : "");
    }
    face_.Advance(static_cast<uint32_t>(esp_timer_get_time() / 1000));
    face_.Render(pixels_);
    // 复用固定缓冲；像素未变时不启动整幅 SPI 传输，房间文字仍独立刷新。
    bool changed = false;
    for (size_t index = 0; index < canvas_pixels_.size(); ++index) {
        const bool white = (pixels_[index / 8] & (0x80U >> (index % 8))) != 0;
        const uint16_t pixel = white ? 0xFFFF : 0x0000;
        changed |= canvas_pixels_[index] != pixel;
        canvas_pixels_[index] = pixel;
    }
    if (changed) {
        lv_obj_invalidate(face_canvas_);
    }
}
