#include <stdint.h>
#include <string.h>
#include "wifi.h"
#include "ui.h"
#include "app.h"

// 连接WiFi时的等待界面
void wifi_page_display(void)
{
    static const char *ssid = WIFI_SSID;
    
    // 计算WiFi名称的起始x坐标，使其居中显示
    uint16_t ssid_startx = 0;
    int ssid_len = strlen(ssid) * font20_maple_bold.size / 2;       // 字符个数 ×（20号字宽度20/2=10）= 文字总宽
    if (ssid_len < UI_WIDTH)            // 如果WiFi名称长度小于屏幕宽度，则居中显示
        ssid_startx = (UI_WIDTH - ssid_len + 1) / 2;
    
    const uint16_t color_bg = mkcolor(0, 0, 0);
    ui_fill_color(0, 0, UI_WIDTH - 1, UI_HEIGHT - 1, color_bg);
    ui_draw_image(30, 15, &img_wifi);
    ui_write_string(88, 191, "WiFi", mkcolor(0, 255, 234), color_bg, &font32_maple_bold);
    ui_write_string(ssid_startx, 231, ssid, mkcolor(255, 255, 255), color_bg, &font20_maple_bold);
    ui_write_string(84, 263, "连接中", mkcolor(148, 198, 255), color_bg, &font24_maple_bold);
}
