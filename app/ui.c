#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"
#include "st7789.h"
#include "ui.h"
#include "font.h"
#include "image.h"

typedef enum
{
    // 填充颜色
    UI_ACTION_FILL_COLOR,
    // 写字符串
    UI_ACTION_WRITE_STRING,
    // 绘制图片
    UI_ACTION_DRAW_IMAGE,
} ui_action_t;

// UI 消息结构体，包含了所有的 UI 操作参数
typedef struct
{
    ui_action_t action;
    // 这里使用union是为了节省内存 因为每次只会使用其中的一种操作（fill、write、draw）
    union
    {
        struct
        {
            uint16_t x;
            uint16_t y;
            uint16_t width;
            uint16_t height;
            uint16_t color;
        } fill_color;
        struct
        {
            uint16_t x;
            uint16_t y;
            const char *str;
            uint16_t color;
            uint16_t bg_color;
            const font_t *font;
        } write_string;
        struct
        {
            uint16_t x;
            uint16_t y;
            const image_t *image;
        } draw_image;
    };
} ui_message_t;

// UI 任务队列   处理所有的 UI 操作，避免多个任务同时操作屏幕导致的混乱
static QueueHandle_t ui_queue;

// 专门画屏幕的任务，所有的 UI 操作都通过消息队列发送给这个任务来处理
static void ui_func(void *param)
{
    ui_message_t msg;
    
    // 把慢速硬件初始化放独立任务
    // 只执行一次
    st7789_init();
    
    while (1)
    {
        // 等消息 
        // 没消息，任务挂起，保存现场
        // 有消息，恢复现场，继续执行
        xQueueReceive(ui_queue, &msg, portMAX_DELAY);
        
        switch (msg.action)
        {
            case UI_ACTION_FILL_COLOR:
                st7789_fill_color(msg.fill_color.x, msg.fill_color.y,
                                msg.fill_color.width, msg.fill_color.height,
                                msg.fill_color.color);
                break;
            case UI_ACTION_WRITE_STRING:
                st7789_write_string(msg.write_string.x, msg.write_string.y,
                                    msg.write_string.str,
                                    msg.write_string.color, msg.write_string.bg_color,
                                    msg.write_string.font);
                vPortFree((void*)msg.write_string.str);
                break;
            case UI_ACTION_DRAW_IMAGE:
                st7789_draw_image(msg.draw_image.x, msg.draw_image.y,
                                msg.draw_image.image);
                break;
            default:
                printf("Unknown UI action: %d\n", msg.action);
                break;
        }
    }
}

void ui_init(void)
{
    ui_queue = xQueueCreate(16, sizeof(ui_message_t));      // 创建一个队列，最多可以存放 16 个 UI 消息
    configASSERT(ui_queue);
    xTaskCreate(ui_func, "ui", 1024, NULL, 8, NULL);        // 创建 UI 任务，优先级为 8 (freeRTOS)
}

void ui_fill_color(uint16_t x, uint16_t y, uint16_t width, uint16_t height, uint16_t color)
{
    ui_message_t msg;
    msg.action = UI_ACTION_FILL_COLOR;
    msg.fill_color.x = x;
    msg.fill_color.y = y;
    msg.fill_color.width = width;
    msg.fill_color.height = height;
    msg.fill_color.color = color;
    
    xQueueSend(ui_queue, &msg, portMAX_DELAY);
}

void ui_write_string(uint16_t x, uint16_t y, const char *str, uint16_t color, uint16_t bg_color, const font_t *font)
{
    // 由于字符串可能是局部变量或者栈上的数据，所以需要在堆上分配内存来保存字符串
    // 确保在 UI 任务中使用时不会出错
    char *pstr = pvPortMalloc(strlen(str) + 1);
    if (pstr == NULL)
    {
        printf("ui write string malloc failed: %s", str);
        return;
    }
    strcpy(pstr, str);
    
    ui_message_t msg;
    msg.action = UI_ACTION_WRITE_STRING;
    msg.write_string.x = x;
    msg.write_string.y = y;
    msg.write_string.str = pstr;
    msg.write_string.color = color;
    msg.write_string.bg_color = bg_color;
    msg.write_string.font = font;
    
    xQueueSend(ui_queue, &msg, portMAX_DELAY);
}

void ui_draw_image(uint16_t x, uint16_t y, const image_t *image)
{
    ui_message_t msg;
    msg.action = UI_ACTION_DRAW_IMAGE;
    msg.draw_image.x = x;
    msg.draw_image.y = y;
    msg.draw_image.image = image;
    
    xQueueSend(ui_queue, &msg, portMAX_DELAY);
}
