# 项目描述
基于 STM32F407 + FreeRTOS 的智能天气时钟，SPI 驱动彩屏、I2C 采集温湿度、串口经 ESP32 AT 联网获取时间与天气，以多任务 + 局部刷新实现实时显示。

# 项目架构

┌──────────────────────────────────────────────────────────┐
│ Application（应用层）— app/                              │
│  ├─ main.c          入口：时钟+任务+调度器               │
│  ├─ board.c         板级初始化（BSP 入口）                │
│  ├─ Tasks           app.c + wifi.c（业务任务/定时器）     │
│  ├─ UI APP          ui.c + weather.c（界面抽象/数据解析） │
│       
├──────────────────────────────────────────────────────────┤
│ Middleware（中间层）— third_lib/                         │
│  └─ FreeRTOS        多任务内核
├──────────────────────────────────────────────────────────┤
│ Driver（驱动层）— driver/ + firmware/                    │
│  ├─ BSP/驱动        各外设驱动：                          │
│     st7789(屏) aht20(温湿度) esp_at(WiFi)               │
│     rtc(时钟) console(串口) tim_delay(时基)             │
│     key按键 led灯光 bl24c512(EEPROM)                    │
│        
├──────────────────────────────────────────────────────────┤
│ Hardware（硬件层）— STM32F407 + Sensors                  │
│  └─ STM32F407、ST7789、AHT20、ESP32-C3                   │
└──────────────────────────────────────────────────────────┘
## 多任务架构 + 优先级划分

我创建了 3 个任务：启动任务 `main_init` 优先级 9，UI 绘制任务优先级 8，工作队列任务优先级 5。

- __优先级 9（启动任务）__：开机流程（初始化外设、连 WiFi、画主界面）要最先完成，所以给最高，但它干完就 `vTaskDelete` 自我销毁。
- __优先级 8（UI 任务）__：屏幕是用户直接感知的，必须保持流畅不卡顿，所以给第二高，只负责从队列取消息画屏。
- __优先级 5（工作队列）__：专门干"慢活"（读 AHT20、拉天气、查 WiFi），这些可以慢，所以给最低，让位给 UI。


UI 任务（ui_func，优先级8）
  → 取到一条画图消息
  → 调用 st7789_fill_color / st7789_write_string
    → 最终进入 st7789_write_gram
      → DMA_Cmd 启动 DMA
      → xSemaphoreTake  ← UI 任务在这里"挂起睡觉"
  ── UI 任务睡觉期间，CPU 去跑工作队列任务、启动任务等 ──
  DMA 搬完 → 触发中断 → GiveFromISR → 唤醒 UI 任务
  → UI 任务醒来，继续处理下一条画图消息



# 硬件图片
# 软件实现细节
## tim_delay
使用 TIM6 定时器 + 中断 做一个精确到us的延时工具
```c
uint64_t tim_now(void)
{
    uint64_t now, last_count;
    do {
        last_count = tim_tick_count;
        // 因为中断每 1ms 才跳一次，如果不加计数器当前值 那两次中断之间的时间就会丢失
        // 所以要把 TIM6 计数器当前值（0~999μs）也加进去，精度从 1ms 提升到 1μs
        now = tim_tick_count + TIM_GetCounter(TIM6);    
    } while (last_count != tim_tick_count);
    return now;
}
```

## rtc
rtc操作要两次，保证读写的准确性
```c
// get 和 set RTC 时间的函数，保证时间设置和读取的原子性
void rtc_set_time(const rtc_date_time_t *date_time)
{
    // 为什么写了一遍还读回来检查？RTC 有个规则：
    // 写寄存器时，如果正好跨越了秒边界，可能写入失败或错乱
    // 所以"写完 → 读回 → 对比 → 不对就重来"——保证写准了。

    rtc_date_time_t rtime;
    do {
        _rtc_set_time_once(date_time);
        _rtc_get_time_once(&rtime);             // 写完后立刻读回来
    } while (date_time->second != rtime.second);
}
```
## ui
填充颜色、写字符串、画图 三种操作只可能是其中的一个，所以用union
```c
typedef struct
{
    ui_action_t action;          // 你要画什么？填充颜色 / 写字 / 画图
    union                        // 根据 action 不同，使用不同的一组参数
    {
        struct { x, y, width, height, color } fill_color;
        struct { x, y, str, color, bg_color, font } write_string;
        struct { x, y, image } draw_image;
    };
} ui_message_t;

```

在屏幕上写字符串的时候要拷贝一份，因为字符串可能是局部变量或者栈上的数据

```c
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
    
    ······
```

把 RGB 压缩成 16 位，
屏幕发色数是 **RGB565**（红 5 位、绿 6 位、蓝 5 位），跟电脑的 **RGB888**不同，所以要压缩

```c
#define mkcolor(r, g, b) (((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3))
```

# 遇到的问题

# 待升级

第一优先（最能反驳"老旧/水"，性价比最高）：
1. ESP32 改用 ESP-IDF 自研固件 + 自定义串口协议（替换 AT）
2. 顺带接入 MQTT 上云（阿里云 IoT 或 EMQX）

第二优先（最能加"硬核"分）：
3. STM32 IAP + WiFi OTA（用 W25Q16 暂存）

第三优先（时间充裕才做）：
4. LVGL 换屏
5. cJSON + 配置存储
