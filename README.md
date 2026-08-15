# WeatherClock
梅花嵌入式天气时钟项目源码

## 项目架构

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


## 硬件图片
## 软件实现细节
### tim_delay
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
## 遇到的问题

