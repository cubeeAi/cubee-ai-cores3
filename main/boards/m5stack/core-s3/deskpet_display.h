#pragma once
#include "deskpet_face.h"
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_io.h>
#include <lvgl.h>
#include <string>

// 对话状态只在 LVGL 的刷新回调中采样。配网期间由主任务写入独立提示。
class DeskpetDisplay {
public:
    void Start(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t panel);
    void Show(const std::string& message);
private:
    void RefreshFace();
    cubee::DeskpetFace face_{1};
    std::array<uint8_t, 1024> pixels_{};
    alignas(4) std::array<uint16_t, 128 * 64> canvas_pixels_{};
    lv_obj_t* face_canvas_ = nullptr;
    lv_obj_t* hint_ = nullptr;
    bool setup_ = true;
    int previous_ = -1;
};
