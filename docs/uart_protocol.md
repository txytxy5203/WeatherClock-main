# STM32 ? ESP32 自定义串口协议（JSON 帧）

> 本文档定义 STM32 与 ESP32 之间的串口通信协议，用于替代原来的 AT 指令。
> 设计目标：让 ESP32 成为"网络代理"，STM32 只发简单的结构化请求。

---

## 一、帧格式（怎么分包）

**每个帧 = 一行紧凑的 JSON 对象 + 换行符 `\n` 结尾。**

```
{"cmd":"get_weather","params":{"city":"shanghai"}}\n
```

为什么选"一行 JSON + \n"？

1. 复用现有 STM32 串口驱动的"按行解析"机制——`USART1_IRQHandler` 遇 `\n` 就视为一帧收完，几乎不用改硬件驱动层。
2. JSON 是自描述的文本格式，易读、易调试、易扩展字段，不会像二进制协议那样"数错一位全乱"。
3. 一帧一行，天然分隔，不用处理"粘包/拆包"。

**约束**：JSON 内部不能出现换行（必须是紧凑单行）。两端都用 `snprintf` 拼、`strstr`/解析器解析。

---

## 二、消息类型：请求-响应 vs 事件推送

协议里有两类消息，必须区分：

| 类型 | 方向 | 谁发起 | 例子 |
|------|------|--------|------|
| **请求** | STM32 → ESP32 | STM32 主动 | "我要天气" |
| **响应** | ESP32 → STM32 | 回答上面的请求 | "天气是阴,28度" |
| **事件** | ESP32 → STM32 | ESP32 主动推送 | "MQTT 收到云端命令" |

- 阶段 1（协议替代 AT）只有"请求-响应"。
- 阶段 2（MQTT 上云）新增"事件推送"，因为云端消息是 ESP32 主动收到的，STM32 没请求它。

---

## 三、通用字段

### 请求帧（STM32 → ESP32）

```json
{"cmd":"<命令名>","params":{...},"seq":<序号>}
```

| 字段 | 类型 | 必选 | 说明 |
|------|------|------|------|
| cmd | string | 是 | 命令名 |
| params | object | 是 | 命令参数（没有就传 `{}`）|
| seq | number | 否 | 序号，用于关联请求和响应（异步时有用）|

### 响应帧（ESP32 → STM32）

```json
{"cmd":"<命令名>","result":"ok","data":{...},"seq":<序号>}
```

| 字段 | 类型 | 必选 | 说明 |
|------|------|------|------|
| cmd | string | 是 | 回显命令名 |
| result | string | 是 | `"ok"` 或 `"error"` |
| err | string | 否 | 出错时的原因（仅 result=error 时有）|
| data | object | 是 | 返回数据（没有就 `{}`）|
| seq | number | 否 | 回显请求的 seq |

### 事件帧（ESP32 → STM32，主动推送，阶段2）

```json
{"event":"mqtt_message","data":{...}}
```

| 字段 | 类型 | 说明 |
|------|------|------|
| event | string | 事件名 |
| data | object | 事件数据 |

---

## 四、命令全集

### 阶段 1 命令（协议替代 AT）

#### 1. connect_wifi —— 连 WiFi

请求：
```json
{"cmd":"connect_wifi","params":{"ssid":"txy","pwd":"66666666"}}
```
响应（成功）：
```json
{"cmd":"connect_wifi","result":"ok","data":{}}
```
响应（失败）：
```json
{"cmd":"connect_wifi","result":"error","err":"wrong password","data":{}}
```

#### 2. get_wifi_info —— 查 WiFi 状态

请求：
```json
{"cmd":"get_wifi_info","params":{}}
```
响应：
```json
{"cmd":"get_wifi_info","result":"ok","data":{"connected":true,"ssid":"txy","bssid":"aa:bb:cc:dd:ee:ff","channel":6,"rssi":-48}}
```

#### 3. get_time —— SNTP 网络校时

请求：
```json
{"cmd":"get_time","params":{}}
```
响应：
```json
{"cmd":"get_time","result":"ok","data":{"year":2026,"month":8,"day":24,"hour":15,"minute":30,"second":0,"weekday":1}}
```
> weekday：1=周一 … 7=周日（和现有 RTC 的 rtc_date_time_t 对齐，STM32 直接填进 RTC）。

#### 4. get_weather —— 获取天气

请求：
```json
{"cmd":"get_weather","params":{"city":"shanghai"}}
```
响应：
```json
{"cmd":"get_weather","result":"ok","data":{"city":"上海","weather":"阴","code":"9","temperature":"28"}}
```
> data 里的字段和现有 `weather_info_t` 对齐，STM32 解析后直接填进结构体。

---

### 阶段 2 命令（MQTT 上云）

#### 5. mqtt_publish —— 发布消息

请求：
```json
{"cmd":"mqtt_publish","params":{"topic":"device/temperature","payload":"26.5"}}
```
响应：
```json
{"cmd":"mqtt_publish","result":"ok","data":{}}
```

#### 6. mqtt_subscribe —— 订阅主题

请求：
```json
{"cmd":"mqtt_subscribe","params":{"topic":"device/command"}}
```
响应：
```json
{"cmd":"mqtt_subscribe","result":"ok","data":{}}
```

#### 7. mqtt_message 事件（ESP32 主动推送给 STM32）

当订阅的主题收到云端消息时，ESP32 主动发：
```json
{"event":"mqtt_message","data":{"topic":"device/command","payload":"led_on"}}
```

---

## 五、STM32 端改造要点（复用现有 esp_at.c 骨架）

现有 AT 驱动里的机制全部保留，只换"内容"：

| 原 AT | 新协议 | 说明 |
|-------|--------|------|
| `esp_at_write_command("AT+...\r\n")` | `protocol_send("{\"cmd\":...}\n")` | 发送内容变成 JSON |
| `xSemaphoreTake` 等 `OK` | `xSemaphoreTake` 等响应帧 | 机制不变 |
| `USART1_IRQHandler` 按 `\n` 分行 | 按 `\n` 分帧 | 复用 |
| `match_internal_ack` 匹配 `"OK\r\n"` | `strstr` 判断 `"result":"ok"` | 匹配目标变了 |
| 解析 AT 返回（`parse_cwstate` 等）| 解析 JSON 帧 | 用 strstr 或 cJSON 提字段 |

---

## 六、ESP32 端职责（阶段1）

ESP32 固件主循环：

1. 初始化 WiFi
2. 监听串口，按 `\n` 收帧
3. 解析 `cmd` 字段，分派：
   - `connect_wifi` → 调 WiFi 连接
   - `get_wifi_info` → 查状态
   - `get_time` → SNTP 对时
   - `get_weather` → 发 HTTP 请求，取结果
4. 结果打包成响应 JSON，串口发回