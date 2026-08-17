#include "ui.h" 

void welcome_page_display(void)
{
    const uint16_t color_bg = mkcolor(0, 0, 0);     // 黑色背景
    ui_fill_color(0, 0, UI_WIDTH - 1, UI_HEIGHT - 1, color_bg);
    // TODO 记得换图片
    ui_draw_image(30, 10, &img_meihua); 
    ui_write_string(56, 233, "天气时钟", mkcolor(86, 165, 255), color_bg, &font32_maple_bold);
    ui_write_string(60, 285, "loading...", mkcolor(255, 255, 255), color_bg, &font24_maple_bold);
}
