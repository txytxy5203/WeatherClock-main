# STM32F407 物联网天气时钟

一个基于 STM32F407 + FreeRTOS 的物联网天气时钟，从零开始实现，最终具备：彩屏多任务 UI、室内外温湿度/天气实时显示、MQTT 上云、以及断电安全的 WiFi OTA 固件升级能力。

```
┌──────────────────────────────────────────────────────────┐
│                   STM32F407VET6 (主控)                    │
│                                                          │
│   FreeRTOS 多任务：启动任务(9) / UI任务(8) / 工作队列(5)    │
│   + 5 路软件定时器：时间/温湿度/WiFi/天气/校时               │
│                                                          │
│   ┌─────────┐ ┌──────────┐ ┌─────────────┐               │
│   │ ST7789  │ │  AHT20   │ │  UART1 ←─→  │               │
│   │ 240x320 │ │  温湿度   │ │  ESP32-C3   │               │
│   │  SPI2   │ │   I2C2   │ │ (网络代理)   │               │
│   └─────────┘ └──────────┘ └──────┬──────┘               │
│                                   │ WiFi                 │
│                            ┌──────┴──────┐               │
│                            │ 心知天气 API  │               │
│                            │ MQTT Broker  │               │
│                            │ (EMQX公共)   │               │
│                            └─────────────┘               │
└──────────────────────────────────────────────────────────┘
```

---

## 1. 项目简介

| 项目项 | 内容 |
|--------|------|
| 主控芯片 | STM32F407VET6（Cortex-M4，512KB Flash / 128KB+64KB RAM） |
| 实时操作系统 | FreeRTOS（内核 + heap_4 动态内存） |
| 显示 | ST7789 240×320 彩屏（SPI2，DMA 刷屏） |
| 传感器 | AHT20 温湿度（I2C2） |
| 网络模块 | ESP32-C3（UART1，自定义 JSON 协议） |
| 外置存储 | W25Q16 SPI Flash（用于 OTA 固件暂存） |
| 升级能力 | STM32 IAP Bootloader（断电安全 + CRC32 校验） |

这个项目最大的特点是**跨硬件、跨协议、跨平台**：STM32 端用 FreeRTOS 组织多任务，ESP32 端用 ESP-IDF 自研固件，两端用自定义 JSON 串口协议解耦。整个系统经历了从"AT 指令"到"自研协议 + MQTT 上云"再到"WiFi OTA"的完整演进。

---

## 3. 硬件图片

![alt text](docs/image/屏幕.jpg)
![alt text](docs/image/stm32f407.jpg)
![alt text](docs/image/esp32.jpg)


## 2. 软件架构

### 2.1 整体分层

```
┌─────────────────────────────────────────────┐
│ 应用层        业务逻辑：天气/温湿度/时间/OTA     │
├─────────────────────────────────────────────┤
│ 中间件层      FreeRTOS / 工作队列 / 软件定时器  │
├─────────────────────────────────────────────┤
│ 通信协议层    自定义JSON串口协议 / MQTT / HTTP  │
├─────────────────────────────────────────────┤
│ 驱动层        ST7789 / AHT20 / RTC / ESP32   │
├─────────────────────────────────────────────┤
│ 硬件层        STM32F407VET6 + 外设            │
└─────────────────────────────────────────────┘
```

### 2.2 FreeRTOS 多任务架构

| 任务 | 优先级 | 职责 | 说明 |
|------|--------|------|------|
| `main_init` | 9 | 系统初始化 | 开机后一次性执行，完成后自删 |
| `ui` | 8 | 屏幕绘制 | 通过消息队列接收 UI 请求，串行刷屏 |
| `work_func` | 5 | 工作队列 | 承接慢速阻塞任务（传感器/网络），避免阻塞实时任务 |
| `ota` | 4 | OTA 升级 | 低优先级，等待云端升级指令 |

另外有 5 路软件定时器分别驱动：时间刷新（1s）、温湿度采集（3s）、WiFi 监测（5s）、天气更新（1min）、网络校时（1h）。

### 2.3 STM32 ? ESP32 通信协议

采用自定义**单行 JSON 帧**协议，替代传统 AT 指令：

```
请求（STM32 → ESP32）：
{"cmd":"get_weather","params":{},"seq":1}

响应（ESP32 → STM32）：
{"cmd":"get_weather","result":"ok","data":{"city":"Shanghai","weather":"Cloudy","code":"4","temperature":"30"}}

事件（ESP32 → STM32，云端推送）：
{"event":"mqtt_message","data":{"topic":"device/weatherclock/command","payload":"led_on"}}
```

选择 JSON 文本帧的原因：
1. 自描述、易调试，可复用串口"按行解析"机制
2. 天气钟数据量小，JSON 的效率损失可忽略
3. 对比二进制帧，不易"错一位全乱"

底层传输机制：STM32 端 **DMA 发送 + 二值信号量等待响应 + 中断按行解析**；ESP32 端 **UART 中断接收 + 独立任务处理**。

---

## 3. 核心功能实现

### 3.1 屏幕驱动（ST7789）

- **SPI2 + DMA1_Stream4**：整帧像素数据由 DMA 搬运，CPU 不逐字节参与
- **二值信号量同步**：DMA 传输完成中断 `xSemaphoreGiveFromISR` 唤醒等待任务
- **工作队列 + UI 队列双层缓冲**：业务任务只发"绘制请求"，UI 任务串行执行，避免屏写入竞争

### 3.2 温湿度采集（AHT20）

- I2C2 通信，启动测量 → 等待 → 读取分步完成
- 每 3 秒采集一次，通过工作队列避免阻塞高优先级任务
- 采集结果同时：① 更新屏幕 ② 经 MQTT 上报云端

### 3.3 网络功能（ESP32）

- **WiFi 连接**：ESP32 固件内置 SSID/密码，开机自动连 + 断线自动重连
- **SNTP 校时**：WiFi 拿到 IP 后重启 SNTP，同步成功后才返回有效时间（避免 1970 错误时间）
- **天气获取**：ESP32 发起 HTTPS 请求，心知天气 API，带证书验证（TLS）
- **MQTT 上云**：
  - 上报主题：`device/weatherclock/temperature`、`device/weatherclock/humidity`
  - 命令主题：`device/weatherclock/command`
  - 支持双向：温度上报 + 云端命令下发

### 3.4 OTA 固件升级（三阶段演进）

```
阶段A：串口 IAP —— Bootloader 收固件 → 写内部Flash → 跳转
阶段B：断电安全 —— W25Q16 暂存 + CRC32 校验 + 中断环形缓冲
阶段C：WiFi OTA —— ESP32 下载固件 → UART 转发 → STM32 自更新
```

**完整 OTA 流程**：

```
① MQTTX 发命令 "ota:http://192.168.x.x:8000/stm32f407.bin"
② STM32 收到 → 解析 URL → 发给 ESP32
③ ESP32 HTTP 下载固件 → 流式写入 ota_cache 分区
④ STM32 软件复位 → 进 Bootloader
⑤ ESP32 检测到 "BOOTLOADER" → 发 U + 大小 + 固件 + CRC32
⑥ Bootloader 收固件 → W25Q16 暂存 → CRC 校验 → 搬内部Flash
⑦ 复位重启 → 跳转新 APP
```

**Flash 分区规划（512KB）**：

```
0x08000000 ┌─────────────┐
           │ Bootloader   │ 32KB
0x08008000 ├─────────────┤
           │ APP 应用     │ 480KB
0x0807FFFF └─────────────┘
```

---

## 4. 关键技术点

### 4.1 IAP 中断向量表重定位

APP 被放在 0x08008000 后，向量表必须跟着挪：

```c
SCB->VTOR = 0x08000000UL | 0x8000UL;  // main() 第一行，任何外设初始化之前
```

### 4.2 并发安全

项目踩过并修复了两个 FreeRTOS 并发经典坑：

| 坑 | 危害 | 修复 |
|----|------|------|
| 中断里调 printf | I/O 锁重入死锁，整个系统卡死 | 回调里只设标志，打印留给任务 |
| 多任务共享全局缓冲区未加锁 | 命令串扰、数据错乱 | 局部栈缓冲 + 互斥量 tx_mutex |

### 4.3 CRC32 校验

- 采用标准 CRC-32（IEEE 802.3），多项式 0xEDB88320
- **增量接口**：固件 294KB 塞不进 RAM，分块 `crc32_update` 边收边算
- STM32 端 C 语言实现与 Python 端 `zlib.crc32` 完全一致

### 4.4 串口高速接收

115200 波特率下约 87?s/字节，写 Flash 需要 1~3ms/页，**轮询接收会丢数据**。方案：
- RX 用**中断 + 环形缓冲区**，中断快速存字节，主循环从容取
- 消除 overrun，保证固件传输完整

---

## 5. 问题排查记录

整个开发过程中踩坑无数，挑最有代表性的记录：

| # | 问题 | 根因 | 解决 |
|---|------|------|------|
| 1 | LED 不亮 | `led_desc_t` 没初始化就解引用（野指针） | 用实体结构体再取地址 |
| 2 | 卡在 LSE | 板子没焊 32.768kHz 晶振 | 改用内部 LSI |
| 3 | ST7789 偏色 | 初始化序列第二个 gamma 写错 | 0xE0 → 0xE1 |
| 4 | AHT20 读 0xFF | GPIO 开漏 + 漏 I2C_Cmd | 推挽 + 补使能 |
| 5 | AT 乱码 | AT 命令在 UART1，USB 口是 UART0 | 接线到 GPIO6/7 |
| 6 | 固件超 1MB | MQTT/TLS 后固件变大 | 自定义分区表扩到 2M |
| 7 | 时间慢 8 小时 | SNTP 返回 UTC 没设时区 | `setenv("TZ","CST-8")` |
| 8 | 收不到 ESP32 响应 | 多任务共享 tx_buf 未加锁 | 局部缓冲 + 互斥量 |
| 9 | OTA 后 STM32 `AT init failed` | bootloader 热跳转，USART1 状态残留 | 升级完 `NVIC_SystemReset()` |
| 10 | URL 带换行 → JSON 帧截断 | MQTT payload 末尾带 \n | 解析时去 \r\n |

---

## 6. 项目演进历程

```
v1.0  FreeRTOS 多任务 + ST7789 点阵 UI + AHT20 温湿度
v2.0  ESP32 AT 指令联网：WiFi/SNTP/天气（JSON 解析）
v3.0  自研 JSON 协议替代 AT + ESP32 独立固件（ESP-IDF）
v4.0  MQTT 上云：温湿度上报 + 云端命令下发
v5.0  STM32 IAP 串口升级（Bootloader + 向量表重定位）
v6.0  IAP 断电安全（W25Q16 暂存 + CRC32 + 中断环形缓冲）
v7.0  WiFi OTA（ESP32 下载固件 + UART 转发 + STM32 自更新）
```

---

## 7. 环境与工具

| 项目 | 工具 |
|------|------|
| STM32 开发 | Keil MDK（AC5 编译器）+ ST-Link |
| ESP32 开发 | ESP-IDF v5.2.7 + VSCode 插件 (RISC-V) |
| 版本管理 | Git + GitHub（feature 分支开发） |
| 测试工具 | MQTTX、SSCOM、Python 脚本 |

---

## 8. 目录结构

```
app/              主程序（UI、WiFi、天气、业务定时器、OTA触发）
bootloader/       IAP 引导程序（收固件、写Flash、跳转 + W25Q16/CRC32）
driver/           各外设驱动（st7789/aht20/rtc/esp_at/...）
esp32_firmware/   ESP32 固件（ESP-IDF，网络代理 + MQTT + OTA分发）
firmware/         STM32 标准外设库 + CMSIS
mdk/              Keil APP 工程
third_lib/        FreeRTOS
tools/            Python 升级脚本等
```

---

## 9. 技术栈总结

- **RTOS**：FreeRTOS 多任务、优先级调度、消息队列、二值信号量/互斥量、软件定时器
- **通信**：UART DMA、中断 + 环形缓冲、自定义 JSON 帧协议、MQTT
- **嵌入式**：STM32 标准库、IAP/OTA、中断向量表重定位、CRC32、Flash 分区
- **网络**：ESP-IDF、WiFi、HTTPS/TLS、SNTP、MQTT、HTTP
- **工具**：Keil、ST-Link、ESP-IDF、Git、Python、VSCode

---

## 10. 后续规划

- [ ] LVGL 图形界面（替代当前点阵驱动）
- [ ] MQTT 接入阿里云 IoT（当前用公共 Broker）