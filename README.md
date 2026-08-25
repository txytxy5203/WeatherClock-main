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

> 按开发时间线整理，记录每个问题的现象、根因、解决办法，方便复盘和面试复习。

---

## 一、驱动层问题（LED / 屏幕 / AHT20 / RTC）

### 1. LED 不亮 —— 野指针
- **现象**：`main.c` 里用 `led_desc_t led;` 后直接 `led->Port = GPIOA`，LED 不亮甚至死机。
- **根因**：`led_desc_t` 是个指针类型（`typedef struct led_desc* led_desc_t`），`led` 没初始化就解引用，等于往随机内存地址写数据。
- **解决**：改用实体结构体 `struct led_desc led;`，成员用 `.` 访问，传地址 `&led` 给驱动。

### 2. 程序卡死在 LSE 晶振就绪等待
- **现象**：`while(RCC_GetFlagStatus(RCC_FLAG_LSERDY) == RESET);` 卡死。
- **根因**：板子没有焊 32.768kHz 外部晶振（LSE），打开 LSE 永远等不到就绪。
- **解决**：改用芯片内部低速时钟 LSI（`RCC_LSICmd / RCC_RTCCLKConfig(LSE→LSI)`），精度略低但靠 SNTP 定期校准弥补。

### 3. ST7789 颜色偏色
- **现象**：屏幕能亮、能显示，但颜色不对。
- **根因**：`st7789.c` 初始化序列里第二个 gamma 寄存器写成了 `0xE0`（正压），实际应该是 `0xE1`（负压 gamma）。
- **解决**：把第二个 `0xE0` 改成 `0xE1`。

### 4. AHT20 读回全 0xFF
- **现象**：读 JEDEC ID / 温湿度全是 0xFF，芯片无响应。
- **根因**：① GPIO 用了开漏输出（OD），SCL/SDA 没有驱动能力拉到高，SPI/I2C 的 SCL/MOSI 要用推挽（PP）；② 缺少 `I2C_Cmd(I2C2, ENABLE)`。
- **解决**：GPIO 改推挽输出，补上 `I2C_Cmd`。

### 5. AHT20 初始化时 `aht20_write` 返回 false
- **现象**：初始化走到发 0xBE 命令就失败。
- **根因**：`aht20_read` 里事件常量用错了——接收方向应该等 `I2C_EVENT_MASTER_RECEIVER_MODE_SELECTED`，却写了 `MASTER_TRANSMITTER_MODE_SELECTED`，导致等待超时、且没发 STOP，总线留渣。
- **解决**：改成正确的 RECEIVER 事件常量。

---

## 二、ESP32 AT 通信问题（阶段1 之前）

### 6. 发 AT 返回 `□` 乱码
- **现象**：SSCOM 里发 `AT`，返回的是 `□` 而不是 OK，但能看到 ESP32 的启动日志。
- **根因**：ESP32-C3 的 AT 命令挂在 **UART1（GPIO6=RX / GPIO7=TX）**，而 USB 口是 **UART0**，只输出日志、不接收 AT 命令。
- **解决**：USB-TTL 交叉接到 GPIO6/GPIO7（或 STM32 直接接这两脚），别往 USB 口发 AT。

### 7. `[AT] init failed` / AT 回 ERROR
- **现象**：STM32 发 AT 后 ESP32 回 ERROR。
- **根因**：① `esp_at.c` 里 USART1 和 USART2 混用（引脚/中断/USART 不匹配）；② 发送用 DMA1_Stream6，但 **USART1_TX 的正确 DMA 流是 DMA2_Stream7**。
- **解决**：统一用 USART1，DMA 改成 DMA2_Stream7 + Channel4。

### 8. 长命令失败（短命令 OK）
- **现象**：`AT` 能通，`AT+CWMODE=1` 失败。
- **根因**：`esp_at_usart_wait_receive` 在发送后清零 `rxlen`，长命令的回显在发送中就进中断、被清零丢掉，导致 OK 匹配错位。
- **解决**：清零动作移到**发送之前**。

### 9. `printf` 与 ESP32 串口冲突
- **现象**：调试信息和 AT 命令互相污染。
- **根因**：`printf`（fputc）和 ESP32 通信都用 USART1，`ESP_AT_DEBUG=1` 时 debug 信息被当成 AT 命令发出去。
- **解决**：`ESP_AT_DEBUG=0`；调试串口迁到 USART2（PA2/PA3），和 ESP32 的 USART1 分离。

---

## 三、JSON 解析问题

### 10. JSON 解析失败
- **现象**：`strstr` 找不到 `text` / `temperature` 字段。
- **根因**：① 心知天气返回的 JSON 冒号后有空格（`"text": "阴"`），搜索串没带空格；② 接收缓冲区没有 `\0` 结束符，`strlen/strstr` 读到垃圾数据。
- **解决**：搜索串补空格，或改成"跳冒号空格"的通用写法；接收后补 `rxbuf[rxlen] = '\0'`。

---

## 四、阶段1：自研协议替代 AT（ESP-IDF 开发）

### 11. ESP-IDF 找不到 idf.py
- **现象**：`The path for ESP-IDF is not valid: /tools/idf.py not found`。
- **根因**：把"工具目录"（tools）的值填进了"ESP-IDF 源码目录"字段。
- **解决**：源码目录填 `D:\esp\esp-idf`，工具目录填 `D:\esp\tools`，两者并列别嵌套。

### 12. `esp_sntp` 组件解析失败
- **现象**：`Failed to resolve component 'esp_sntp'`。
- **根因**：ESP-IDF v5.2 把 SNTP 从独立组件迁移到了 **lwip** 组件。
- **解决**：`REQUIRES` 里 `esp_sntp` 改成 `lwip`。

### 13. `sntp_init` 重定义冲突
- **现象**：`redefinition of 'sntp_init'`。
- **根因**：SDK 的 `esp_sntp.h` 已有一个 `sntp_init`，我的函数重名。
- **解决**：改名为 `init_sntp`。

### 14. 固件超过 1MB 分区
- **现象**：`app partition is too small ... overflow 0x19a0`。
- **根因**：加了 MQTT/TLS/证书 bundle 后固件涨到约 1.05MB，超出默认 factory 分区的 1MB。
- **解决**：自定义 `partitions.csv`，把 factory 分区扩到 2M。

### 15. 分区表超 2MB flash
- **现象**：`Partitions tables occupies 2.1MB ... does not fit in configured flash size 2MB`。
- **根因**：ESP-IDF 默认 flash size 是 2MB，但芯片实际是 4MB。
- **解决**：`sdkconfig.defaults` 加 `CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y`。

### 16. sdkconfig 中文编码报错
- **现象**：`Malformed utf-8 ... UnicodeDecodeError`。
- **根因**：`sdkconfig.defaults` 里的中文注释被存成 GBK，而 kconfig 工具强制用 UTF-8 读取。
- **解决**：配置文件里**只写 ASCII**，不要放中文。

### 17. 时间差 8 小时
- **现象**：SNTP 同步到的时间比北京时间慢 8 小时。
- **根因**：SNTP 默认返回 UTC 世界时，没设置时区。
- **解决**：`app_main` 里 `setenv("TZ", "CST-8", 1); tzset();`。

### 18. 天气中文乱码
- **现象**：`[WEATHER] 涓婃捣, 鏅?`（SSCOM 显示乱码）。
- **根因**：天气 API 返回 UTF-8 中文，SSCOM 按 GBK 显示导致乱码。
- **解决**：天气 API 语言从 `zh-Hans` 改回 `en`（屏幕显示用的是图标+数字+硬编码城市，不受影响）。

---

## 五、阶段2：MQTT 上云

### 19. MQTT 组件/头文件找不到
- **现象**：先报 `esp_mqtt_client.h` 找不到，再报 `Failed to resolve component 'esp_mqtt'`。
- **根因**：v5.2.7 里组件名叫 **`mqtt`**，头文件叫 **`mqtt_client.h`**（不是 `esp_mqtt` / `esp_mqtt_client.h`）。
- **解决**：实际查 SDK 目录确认，`REQUIRES mqtt` + `#include "mqtt_client.h"`。

### 20. GET 命令连锁失败 + ESP32 收不到命令
- **现象**：STM32 报 `get weather failed` / `wifi info get failed`，ESP32 monitor 里完全没有 `recv cmd`。
- **根因**：STM32 端 `esp_at_usart_write` 丢失了"DMA 发送完成等待"——`DMA_Cmd(ENABLE)` 后没等 TCIF7，DMA 还是忙状态，后续命令发不出去。
- **解决**：补上 `while(DMA_GetFlagStatus(..., TCIF7)==RESET); while(USART_GetFlagStatus(..., TC)==RESET); USART_ClearFlag(...)`。

### 21. WiFi 掉线不恢复
- **现象**：跑一段时间后联网功能全部失效。
- **根因**：固件只启动了 WiFi STA，没有断线重连机制。
- **解决**：注册 `WIFI_EVENT_STA_DISCONNECTED` 事件，断开后自动 `esp_wifi_connect()`；WiFi 凭据固化到固件里，开机自动连。

### 22. `handle_connect_wifi` 阻塞串口任务
- **现象**：ESP32 处理一条命令时，STM32 后续所有命令都超时。
- **根因**：`handle_connect_wifi` 内部等待连接 + 延时最长 12 秒，而 `uart_rx_task` 是单任务，被阻塞后无法接收后续命令。
- **解决**：改成**非阻塞、立即返回**（WiFi 交给固件自动连接）。

### 23. SNTP 重启时机丢失
- **现象**：`get_time` 一直失败，导致 HTTPS 天气也失败（TLS 证书校验依赖正确时间）。
- **根因**：改成非阻塞时误删了 `esp_sntp_restart()`，SNTP 第一次（无网时）失败后默认很久才重试。
- **解决**：在 `IP_EVENT_STA_GOT_IP` 拿到 IP 时 `esp_sntp_restart()`。

---

## 经验总结（高频坑，面试可讲）

1. **外设使用前必须开时钟**：GPIO / USART / I2C / SPI / DMA 时钟使能一个都不能漏。
2. **DMA 通道是芯片写死的映射**：如 USART1_TX=DMA2_Stream7+CH4、SPI2_TX=DMA1_Stream4+CH0，配错就发不出去。
3. **DMA 是异步的**：启动后要等传输完成标志，否则流忙时下一次启动无效。
4. **串口收发缓冲区操作**：清零时机要正确，字符串要补 `\0`。
5. **配置文件用 ASCII**：含中文注释的 `.defaults` 可能被工具按 UTF-8 读崩溃。
6. **网络时序要理清**：WiFi 连上 → 拿 IP → 才重启 SNTP → 时间同步 → 才能用 HTTPS（TLS 依赖正确时间）。
7. **阻塞要谨慎**：处理命令的函数别长时间阻塞，否则单任务串口收发会卡死。
8. **时区要显式设置**：`setenv("TZ","CST-8")` 否则时间是 UTC。

# 已完成的升级（2026-08）

- [x] ? ESP32 改用 ESP-IDF 自研固件 + 自定义 JSON 串口协议（替换 AT 指令）
- [x] ? MQTT 上云（上报温湿度 + 接收云端命令，公共 Broker 验证通过）

# 待升级

第二优先（最能加"硬核"分）：
- [ ] STM32 IAP + WiFi OTA（用 W25Q16 暂存）

第三优先（时间充裕才做）：
- [ ] LVGL 换屏
- [ ] cJSON + 配置存储
- [ ] MQTT 接入阿里云 IoT 平台（替换公共测试 Broker）
