# 天气时钟

基于 STM32F407 做的物联网天气时钟，一开始只是想点个屏，后来陆陆续续把温湿度、ESP32 联网、MQTT 上云、OTA 升级都加进来了，算是把一个"看天气的小东西"做成了一个比较完整的练手项目。

主控是 STM32F407VET6，跑 FreeRTOS。显示用 ST7789，室内温湿度用 AHT20，联网靠 ESP32-C3（自研 JSON 协议，不是 AT 指令），最后用 MQTT 把数据报上云。

---

## 硬件

- STM32F407VET6（512KB Flash）
- ST7789 240x320 彩屏（SPI2）
- AHT20 温湿度传感器（I2C2）
- ESP32-C3（USART1，跑自研固件）
- W25Q16（SPI1，给 OTA 暂存固件用）
- 按键、LED 若干

<!-- TODO: 这里补一张硬件接线图，我还没画 -->

---

## 软件结构

工程里分了 Bootloader 和 APP 两个 Keil 工程，另外 ESP32 固件是单独一个 ESP-IDF 工程。

```
app/              主程序（UI、WiFi、天气、业务定时器）
bootloader/       IAP 引导程序（收固件、写 Flash、跳转）
driver/           各个外设驱动
esp32_firmware/   ESP32 固件（ESP-IDF，网络代理 + MQTT）
firmware/         STM32 标准外设库 + CMSIS
tools/            upgrade.py 升级脚本
```

APP 这边用的 FreeRTOS，分了三个任务：启动任务（9）、UI 绘制任务（8）、工作队列（5），另外 5 个软件定时器分别管时间刷新、温湿度采集、WiFi 监测、天气更新、网络校时。

---

## 做完的功能

- 时间显示 + SNTP 网络校时（之前踩了时区的坑，现在时间是对的）
- 室内温湿度（AHT20，3 秒刷一次）
- 天气信息（心知天气 API，1 分钟拉一次）
- MQTT 上云：温湿度上报 + 云端命令下发（公共 Broker 验证过）
- STM32 IAP 升级：串口收固件 + 写 Flash + 跳转，支持断电安全（W25Q16 暂存 + CRC32 校验）

---

## 踩过的坑

写的时候断断续续踩了不少，挑几个印象深的记一下，免得以后忘了。

### 驱动相关

- **LED 不亮**：一开始 `led_desc_t led;` 就直接 `led->Port = ...`，后来才反应过来 led_desc_t 是指针类型，没初始化就解引用，等于往野指针写。改成实体结构体再取地址就没问题了。
- **卡死在 LSE**：`while(LSERDY)` 一直等不到，板子上根本没焊 32.768k 晶振，改成内部 LSI 时钟解决的。精度差一点，但靠 SNTP 周期校准也够用。
- **ST7789 偏色**：能亮能显示，就是颜色怪。查了半天是初始化序列里第二个 gamma 寄存器写成 0xE0 了，应该是 0xE1。
- **AHT20 读回来全 0xFF**：两个原因，GPIO 用了开漏（SPI/I2C 的 SCL、SDA 要用推挽），还漏了 `I2C_Cmd` 使能。
- **AHT20 初始化失败**：aht20_read 里等错事件了，接收方向应该等 `RECEIVER_MODE_SELECTED`，我写了 `TRANSMITTER_MODE_SELECTED`，超时不说，还没发 STOP，总线直接脏了。

### ESP32 通信（还在用 AT 指令那会）

- **发 AT 回乱码**：ESP32-C3 的 AT 命令在 UART1（GPIO6/GPIO7），USB 口是 UART0 只看日志，AT 发到 UART0 当然没反应。之前还跑去官方固件日志里确认过 tx:7 rx:6。
- **AT 回 ERROR**：USART1 和 USART2 混着用了，DMA 也用错流了。USART1_TX 该用 DMA2_Stream7，当时写了 DMA1_Stream6。
- **长命令失败**：短命令 OK，`AT+CWMODE=1` 这种长的就不行。原因是在发送之后才清零 rxlen，长命令的回显在发送过程中就进中断了，一清零把计数搞丢了。把清零挪到发送前。
- **printf 和 ESP32 抢串口**：调试信息和 AT 命令挤在 USART1 上，开 debug 的时候 printf 的内容会被当成 AT 发出去。后来把调试串口迁到 USART2，和 ESP32 的 USART1 分开。

### JSON 解析

- **strstr 找不到字段**：心知天气返回的 JSON 冒号后面带空格，我没带空格去搜，找不到。加上接收缓冲没补 \0，strstr 会一直读到垃圾数据。两个都修了。

### 自研协议 + ESP-IDF 阶段

- **ESP-IDF 装环境**：一开始把"工具目录"和"源码目录"搞混了，报 idf.py 找不到。两个目录要并列，别嵌套。
- **组件名变来变去**：SNTP 在 v5.2 里归到 lwip 了；MQTT 组件在 v5.2 里叫 `mqtt`，头文件叫 `mqtt_client.h`，不是网上老教程写的 `esp_mqtt`。这俩我都是直接翻 SDK 目录确认的。
- **固件超 1MB**：加了 MQTT/TLS 之后固件涨到 1MB 多点，默认 factory 分区放不下，自定义 partitions.csv 把 factory 扩到 2M。后来发现还要把 flash size 从默认 2MB 改成 4MB。
- **中文注释坑**：sdkconfig 和 Python 脚本里写中文注释，被存成 GBK，工具按 UTF-8 读就崩。以后配置文件、脚本一律只用英文注释。
- **时间慢 8 小时**：SNTP 返回的是 UTC，没设时区，`setenv("TZ","CST-8")` 解决。
- **ESP32 收不到命令**：STM32 的 `esp_at_usart_write` 少了 DMA 发送等待，DMA 还忙着，下一条命令发不出去。补上等 TCIF7 和 USART TC。
- **WiFi 掉线不管了**：固件只启动 STA 不重连，跑久了联网全废。注册 WIFI_EVENT 断线重连，WiFi 凭据直接写死在固件里。
- **命令处理阻塞**：handle_connect_wifi 里等连接 + 延时把串口接收任务卡住了，STM32 后续命令全超时。必须非阻塞。
- **SNTP 重启时机**：改非阻塞的时候顺手把 esp_sntp_restart 删了，结果时间同步失败，HTTPS 证书校验又依赖时间，天气也跟着挂。在拿到 IP 的时候重启 SNTP 就好了。

### IAP / OTA 阶段

- **AC6 编译报 vfpcc**：新建 Keil 工程默认 AC6，老标准库是 AC5 写的，得把编译器切回 V5。
- **擦 Flash 卡死**：STM32F4 的 Flash 扇区编号是间隔 8 的（Sector_2=0x10 ... Sector_7=0x38），我用 `sec++` 循环，擦到 17/18 这种非法扇区号，把 Bootloader 自己都有可能擦掉。改成 `sec += 8`。
- **ISP 和 IAP 搞混**：原理图上 PA9/PA10 标的是 ISP 下载口，那是芯片 ROM 里固化的引导程序，固定 USART1。自己写的 Bootloader 是 IAP，串口随便挑。阶段 A/B 我用的 USART2，因为电脑 USB-TTL 一直接在那，不用去动 ESP32 的线。
- **固件太大不能一次性算 CRC**：294KB 的固件，RAM 才 128+64KB，得用增量 CRC，边收边算。
- **高速传输丢字节**：115200 满速发固件，轮询收 + 写 Flash 的等待会导致 overrun 丢字节。RX 改成中断 + 环形缓冲。

---

## 还没做完 / 待补

- [ ] WiFi OTA（阶段 C）：现在还是电脑串口发固件，想改成 ESP32 通过 WiFi 下载
- [ ] LVGL 换屏（现在是自己写的点阵驱动）
- [ ] MQTT 接阿里云 IoT（现在用的公共 Broker，阿里云个人用户开通好像受限了，没搞成）
- [ ] cJSON + 配置存储（现在配置是写死的）

<!-- TODO: 上面的内容我还没写，等做完再更新 -->

---

## 怎么跑

APP 工程在 `mdk/stm32f407.uvprojx`，Bootloader 在 `bootloader/bootloader.uvprojx`，ESP32 固件在 `esp32_firmware/`（需要装 ESP-IDF）。

升级 APP 的话，先编译出 `mdk/Objects/stm32f407.bin`，然后：

```
python tools/upgrade.py
```

脚本里改好自己的串口号。具体协议见代码注释。