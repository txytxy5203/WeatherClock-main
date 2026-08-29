#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_partition.h"
#include "mqtt_client.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "cJSON.h"

// ============ 配置 ============
#define UART_PORT       UART_NUM_1          // 用 UART1 与 STM32 通信
#define UART_TX_PIN     7                   // GPIO7（接 STM32 的 RX）
#define UART_RX_PIN     6                   // GPIO6（接 STM32 的 TX）
#define UART_BAUD       115200
#define RX_BUF_SIZE     1024

// 心知天气 API（city 在固件内部固定，STM32 只需发 get_weather）
#define WEATHER_API_KEY   "Ss_8ytiwxamlWJup0"
#define WEATHER_API_CITY  "shanghai"

// WiFi 凭据（直接固化在 ESP32 固件里，开机自动连 + 断线自动重连）
#define WIFI_SSID         "txy"
#define WIFI_PASS         "66666666"

// MQTT Broker（阶段2：先用公共测试 Broker，零注册；正式上云再换阿里云）
#define MQTT_BROKER_URI   "mqtt://broker.emqx.io:1883"
// MQTT 客户端 ID（尽量唯一，避免和别人的设备冲突）
#define MQTT_CLIENT_ID    "weatherclock_esp32c3"

static const char *TAG = "weather_agent";

// ============ MQTT（阶段2 新增） ============
static esp_mqtt_client_handle_t mqtt_client = NULL;
// STM32 通过 mqtt_subscribe 命令订阅的唯一主题（供 MQTT 回调转发事件）
static char mqtt_sub_topic[64] = "";

// ============ OTA（阶段C 新增） ============
#define OTA_PARTITION_LABEL  "ota_cache"
#define OTA_CHUNK_SIZE       256

static uint32_t ota_size  = 0;                    // 固件大小（字节）
static uint32_t ota_crc   = 0;                    // 固件 CRC32
static const esp_partition_t *ota_part = NULL;    // 暂存固件的分区

// ============ 串口收/发 ============

// 发送一帧 JSON（末尾自动补 \n）
static void send_frame(const char *json)
{
    uart_write_bytes(UART_PORT, json, strlen(json));
    uart_write_bytes(UART_PORT, "\n", 1);
}

// 发送一个成功的响应
static void send_ok(const char *cmd)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"cmd\":\"%s\",\"result\":\"ok\",\"data\":{}}", cmd);
    send_frame(buf);
}

// 发送一个失败的响应
static void send_err(const char *cmd, const char *err)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "{\"cmd\":\"%s\",\"result\":\"error\",\"err\":\"%s\",\"data\":{}}", cmd, err);
    send_frame(buf);
}

// ============ 命令处理 ============

// 1. connect_wifi（WiFi 已在固件内置并自动连接，此命令仅作兼容保留）
static void handle_connect_wifi(cJSON *params)
{
    cJSON *ssid = cJSON_GetObjectItem(params, "ssid");
    cJSON *pwd  = cJSON_GetObjectItem(params, "pwd");
    if (!ssid || !pwd)
    {
        send_err("connect_wifi", "bad params");
        return;
    }

    // 更新 WiFi 凭据（如果和内置不同），但不阻塞等待
    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, ssid->valuestring, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, pwd->valuestring, sizeof(wifi_config.sta.password) - 1);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);

    // 立即返回成功，不阻塞串口接收任务
    send_ok("connect_wifi");
}

// 2. get_wifi_info
static void handle_get_wifi_info(void)
{
    char buf[256];
    wifi_ap_record_t ap = { 0 };
    bool connected = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);

    char bssid[18] = "00:00:00:00:00:00";
    if (connected)
    {
        snprintf(bssid, sizeof(bssid), "%02x:%02x:%02x:%02x:%02x:%02x",
                 ap.bssid[0], ap.bssid[1], ap.bssid[2],
                 ap.bssid[3], ap.bssid[4], ap.bssid[5]);
    }

    snprintf(buf, sizeof(buf),
             "{\"cmd\":\"get_wifi_info\",\"result\":\"ok\",\"data\":{\"connected\":%s,\"ssid\":\"%s\",\"bssid\":\"%s\",\"channel\":%d,\"rssi\":%d}}",
             connected ? "true" : "false",
             connected ? (char *)ap.ssid : "",
             bssid,
             connected ? ap.primary : 0,
             connected ? ap.rssi : 0);
    send_frame(buf);
}

// 3. get_time
static void handle_get_time(void)
{
    time_t now = time(NULL);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);

    // 等 SNTP 同步成功（最多重试几秒，避免返回 1970 之类的无效时间）
    if (timeinfo.tm_year < (2026 - 1900))
    {
        send_err("get_time", "sntp not ready");
        return;
    }

    // weekday：0=周日..6=周六，转成 1=周一..7=周日
    int weekday = timeinfo.tm_wday == 0 ? 7 : timeinfo.tm_wday;

    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"cmd\":\"get_time\",\"result\":\"ok\",\"data\":{\"year\":%d,\"month\":%d,\"day\":%d,\"hour\":%d,\"minute\":%d,\"second\":%d,\"weekday\":%d}}",
             timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
             timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec, weekday);
    send_frame(buf);
}

// 4. get_weather：HTTP 请求心知天气，解析后回给 STM32
static void handle_get_weather(void)
{
    char url[256];
    snprintf(url, sizeof(url),
             "https://api.seniverse.com/v3/weather/now.json?key=%s&location=%s&language=en&unit=c",
             WEATHER_API_KEY, WEATHER_API_CITY);

    esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,   // 使用内置证书 bundle，可验证 HTTPS 证书
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client)
    {
        send_err("get_weather", "http init fail");
        return;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK)
    {
        esp_http_client_cleanup(client);
        send_err("get_weather", "http open fail");
        return;
    }

    int content_length = esp_http_client_fetch_headers(client);

    char *resp = malloc(content_length + 1);
    memset(resp, 0, content_length + 1);
    esp_http_client_read(client, resp, content_length);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    // 解析心知天气 JSON
    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root)
    {
        send_err("get_weather", "parse fail");
        return;
    }

    // 提取 results[0].now.text / code / temperature 和 location.name
    char city[32] = "shanghai";
    char weather_text[16] = "";
    char code[8] = "0";
    char temperature[8] = "0";

    cJSON *results = cJSON_GetObjectItem(root, "results");
    if (results && cJSON_GetArraySize(results) > 0)
    {
        cJSON *first = cJSON_GetArrayItem(results, 0);

        cJSON *location = cJSON_GetObjectItem(first, "location");
        cJSON *name = location ? cJSON_GetObjectItem(location, "name") : NULL;
        if (name) strncpy(city, name->valuestring, sizeof(city) - 1);

        cJSON *now = cJSON_GetObjectItem(first, "now");
        if (now)
        {
            cJSON *text = cJSON_GetObjectItem(now, "text");
            cJSON *code_item = cJSON_GetObjectItem(now, "code");
            cJSON *temp = cJSON_GetObjectItem(now, "temperature");
            if (text) strncpy(weather_text, text->valuestring, sizeof(weather_text) - 1);
            if (code_item) strncpy(code, code_item->valuestring, sizeof(code) - 1);
            if (temp) strncpy(temperature, temp->valuestring, sizeof(temperature) - 1);
        }
    }
    cJSON_Delete(root);

    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"cmd\":\"get_weather\",\"result\":\"ok\",\"data\":{\"city\":\"%s\",\"weather\":\"%s\",\"code\":\"%s\",\"temperature\":\"%s\"}}",
             city, weather_text, code, temperature);
    send_frame(buf);
}

// ---------- 5. MQTT（阶段2） ----------

// MQTT 事件回调：在连接成功 / 收到消息时被框架自动调用
static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                                int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id)
    {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        // 若 STM32 已订阅过主题，重连后要重新订阅
        if (mqtt_sub_topic[0] != '\0')
        {
            esp_mqtt_client_subscribe(mqtt_client, mqtt_sub_topic, 0);
        }
        break;

    case MQTT_EVENT_DATA:
        // 云端下发命令：以事件帧转发给 STM32
        ESP_LOGI(TAG, "MQTT data on %.*s: %.*s",
                 event->topic_len, event->topic,
                 event->data_len, event->data);

        {
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "{\"event\":\"mqtt_message\",\"data\":{\"topic\":\"%.*s\",\"payload\":\"%.*s\"}}",
                     event->topic_len, event->topic,
                     event->data_len, event->data);
            send_frame(buf);
        }
        break;

    default:
        break;
    }
}

// 初始化并启动 MQTT 客户端
static void mqtt_init(void)
{
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = MQTT_BROKER_URI,
        .credentials.client_id = MQTT_CLIENT_ID,
    };

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);
}

// 命令：mqtt_publish —— STM32 请求把数据发布到云端主题
static void handle_mqtt_publish(cJSON *params)
{
    cJSON *topic = cJSON_GetObjectItem(params, "topic");
    cJSON *payload = cJSON_GetObjectItem(params, "payload");
    if (!topic || !payload)
    {
        send_err("mqtt_publish", "bad params");
        return;
    }

    int msg_id = esp_mqtt_client_publish(mqtt_client, topic->valuestring,
                                         payload->valuestring, 0, 0, 0);
    if (msg_id >= 0)
        send_ok("mqtt_publish");
    else
        send_err("mqtt_publish", "publish fail");
}

// 命令：mqtt_subscribe —— STM32 请求订阅云端主题（收命令）
static void handle_mqtt_subscribe(cJSON *params)
{
    cJSON *topic = cJSON_GetObjectItem(params, "topic");
    if (!topic)
    {
        send_err("mqtt_subscribe", "bad params");
        return;
    }

    strncpy(mqtt_sub_topic, topic->valuestring, sizeof(mqtt_sub_topic) - 1);
    int msg_id = esp_mqtt_client_subscribe(mqtt_client, mqtt_sub_topic, 0);
    if (msg_id >= 0)
        send_ok("mqtt_subscribe");
    else
        send_err("mqtt_subscribe", "subscribe fail");
}

// ============ 阶段C：OTA ============

static TaskHandle_t uart_rx_task_handle = NULL;
static volatile bool ota_active = false;   // OTA 期间为 true，接收任务主动让出

// CRC32 增量（和 STM32 bootloader 完全一致的逐位算法）
static uint32_t ota_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
    {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++)
        {
            if (crc & 1u)
                crc = (crc >> 1) ^ 0xEDB88320u;
            else
                crc >>= 1;
        }
    }
    return crc;
}

// 逐字节匹配 token，超时返回 false
static bool wait_uart_token(const char *token, uint32_t timeout_ms)
{
    size_t tlen = strlen(token);
    size_t matched = 0;
    TickType_t start = xTaskGetTickCount();
    uint8_t c;

    while (1)
    {
        int r = uart_read_bytes(UART_PORT, &c, 1, pdMS_TO_TICKS(50));
        if (r == 1)
        {
            if (c == (uint8_t)token[matched])
            {
                matched++;
                if (matched == tlen)
                    return true;
            }
            else
            {
                matched = (c == (uint8_t)token[0]) ? 1 : 0;
            }
        }

        if ((xTaskGetTickCount() - start) > pdMS_TO_TICKS(timeout_ms))
            return false;
    }
}

// HTTP 流式下载固件到 ota_cache 分区，并算 CRC
static bool ota_download(const char *url)
{
    esp_http_client_config_t config = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client)
    {
        ESP_LOGE(TAG, "ota http init fail");
        return false;
    }

    if (esp_http_client_open(client, 0) != ESP_OK)
    {
        ESP_LOGE(TAG, "ota http open fail");
        esp_http_client_cleanup(client);
        return false;
    }

    int content_length = esp_http_client_fetch_headers(client);
    if (content_length <= 0)
    {
        ESP_LOGE(TAG, "ota bad content length");
        esp_http_client_cleanup(client);
        return false;
    }

    ota_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                        ESP_PARTITION_SUBTYPE_ANY,
                                        OTA_PARTITION_LABEL);
    if (!ota_part)
    {
        ESP_LOGE(TAG, "ota partition not found");
        esp_http_client_cleanup(client);
        return false;
    }

    if ((uint32_t)content_length > ota_part->size)
    {
        ESP_LOGE(TAG, "ota firmware too big for cache partition");
        esp_http_client_cleanup(client);
        return false;
    }

    esp_partition_erase_range(ota_part, 0, ota_part->size);

    static uint8_t buf[OTA_CHUNK_SIZE];
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t offset = 0;
    int total = 0;

    while (total < content_length)
    {
        int to_read = ((content_length - total) < OTA_CHUNK_SIZE)
                        ? (content_length - total) : OTA_CHUNK_SIZE;
        int r = esp_http_client_read(client, (char *)buf, to_read);
        if (r <= 0)
            break;

        esp_partition_write(ota_part, offset, buf, r);
        crc = ota_crc32_update(crc, buf, r);

        offset += r;
        total += r;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (total != content_length)
    {
        ESP_LOGE(TAG, "ota download incomplete: %d/%d", total, content_length);
        return false;
    }

    ota_size = (uint32_t)total;
    ota_crc = crc ^ 0xFFFFFFFFu;
    ESP_LOGI(TAG, "ota downloaded %u bytes, crc=0x%08x",
             (unsigned)ota_size, (unsigned)ota_crc);
    return true;
}

// OTA 转发任务：等 STM32 重启打印 BOOTLOADER → 发 U + 固件 + CRC
static void ota_send_task(void *arg)
{
    // 停止串口接收任务，独占 UART 给 OTA 流程用
    ota_active = true;
    ESP_LOGI(TAG, "ota waiting STM32 bootloader...");

    // 等 STM32 重启，打印 BOOTLOADER
    if (!wait_uart_token("BOOTLOADER", 30000))
    {
        ESP_LOGE(TAG, "ota no bootloader banner");
        ota_active = false;
        vTaskDelete(NULL);
        return;
    }

    // 发 U，等 UPGRADE
    uart_write_bytes(UART_PORT, "U", 1);
    if (!wait_uart_token("UPGRADE\r\n", 5000))
    {
        ESP_LOGE(TAG, "ota no UPGRADE");
        ota_active = false;
        vTaskDelete(NULL);
        return;
    }

    // 发固件大小（小端）
    uint8_t hdr[4];
    hdr[0] = ota_size & 0xFF;
    hdr[1] = (ota_size >> 8) & 0xFF;
    hdr[2] = (ota_size >> 16) & 0xFF;
    hdr[3] = (ota_size >> 24) & 0xFF;
    uart_write_bytes(UART_PORT, hdr, 4);

    // 等 READY（W25Q16 整片擦除，要等几秒）
    if (!wait_uart_token("READY\r\n", 30000))
    {
        ESP_LOGE(TAG, "ota no READY");
        ota_active = false;
        vTaskDelete(NULL);
        return;
    }

    // 从 ota_cache 分块读出，转发给 STM32
    static uint8_t fbuf[OTA_CHUNK_SIZE];
    uint32_t offset = 0;
    while (offset < ota_size)
    {
        uint32_t chunk = ((ota_size - offset) < OTA_CHUNK_SIZE)
                            ? (ota_size - offset) : OTA_CHUNK_SIZE;
        esp_partition_read(ota_part, offset, fbuf, chunk);
        uart_write_bytes(UART_PORT, fbuf, chunk);
        offset += chunk;
    }

    // 发 CRC
    uint8_t crcb[4];
    crcb[0] = ota_crc & 0xFF;
    crcb[1] = (ota_crc >> 8) & 0xFF;
    crcb[2] = (ota_crc >> 16) & 0xFF;
    crcb[3] = (ota_crc >> 24) & 0xFF;
    uart_write_bytes(UART_PORT, crcb, 4);

    // 等 DONE
    wait_uart_token("DONE\r\n", 30000);

    ESP_LOGI(TAG, "ota finished");
    ota_active = false;
    vTaskDelete(NULL);
}

// 命令：ota_start —— STM32 请求下载固件，下载完回 ok，STM32 收到 ok 后才复位
static void handle_ota_start(cJSON *params)
{
    cJSON *url = cJSON_GetObjectItem(params, "url");
    if (!url)
    {
        send_err("ota_start", "bad params");
        return;
    }

    // 同步下载固件（会阻塞几秒，但这时 STM32 在等回包，没关系）
    if (!ota_download(url->valuestring))
    {
        send_err("ota_start", "download fail");
        return;
    }

    // 下载完成，回 ok；STM32 收到后才会软件复位
    send_ok("ota_start");

    // 启动转发任务：等 STM32 复位打印 BOOTLOADER，然后发固件
    xTaskCreate(ota_send_task, "ota_send", 8192, NULL, 5, NULL);
}

// 解析一帧 JSON，分派到对应命令
static void process_frame(const char *frame)
{
    cJSON *root = cJSON_Parse(frame);
    if (!root)
    {
        send_err("unknown", "bad json");
        return;
    }

    cJSON *cmd = cJSON_GetObjectItem(root, "cmd");
    cJSON *params = cJSON_GetObjectItem(root, "params");

    if (!cmd)
    {
        cJSON_Delete(root);
        send_err("unknown", "no cmd");
        return;
    }

    ESP_LOGI(TAG, "recv cmd: %s", cmd->valuestring);

    if (strcmp(cmd->valuestring, "connect_wifi") == 0)
    {
        if (params) handle_connect_wifi(params);
        else send_err("connect_wifi", "bad params");
    }
    else if (strcmp(cmd->valuestring, "get_wifi_info") == 0)
    {
        handle_get_wifi_info();
    }
    else if (strcmp(cmd->valuestring, "get_time") == 0)
    {
        handle_get_time();
    }
    else if (strcmp(cmd->valuestring, "get_weather") == 0)
    {
        handle_get_weather();
    }
    else if (strcmp(cmd->valuestring, "mqtt_publish") == 0)
    {
        if (params) handle_mqtt_publish(params);
        else send_err("mqtt_publish", "bad params");
    }
    else if (strcmp(cmd->valuestring, "mqtt_subscribe") == 0)
    {
        if (params) handle_mqtt_subscribe(params);
        else send_err("mqtt_subscribe", "bad params");
    }
    else if (strcmp(cmd->valuestring, "ota_start") == 0)
    {
        if (params) handle_ota_start(params);
        else send_err("ota_start", "bad params");
    }
    else
    {
        send_err(cmd->valuestring, "unknown cmd");
    }

    cJSON_Delete(root);
}

// 串口接收任务：逐字节读，遇 \n 收满一帧
static void uart_rx_task(void *arg)
{
    static char rx_buf[RX_BUF_SIZE];
    static int rx_len = 0;
    static bool was_ota = false;
    uint8_t c;

    while (1)
    {
        // OTA 期间不读串口，避免和 ota_send_task 抢字节
        if (ota_active)
        {
            was_ota = true;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        // OTA 刚结束：清掉残留的半截字节，重新开始接收
        if (was_ota)
        {
            was_ota = false;
            rx_len = 0;
        }

        int len = uart_read_bytes(UART_PORT, &c, 1, pdMS_TO_TICKS(100));
        if (len > 0)
        {
            if (c == '\n')
            {
                rx_buf[rx_len] = '\0';
                if (rx_len > 0)
                    process_frame(rx_buf);
                rx_len = 0;
            }
            else if (rx_len < RX_BUF_SIZE - 1)
            {
                rx_buf[rx_len++] = c;
            }
        }
    }
}

// 初始化串口
static void uart_init(void)
{
    uart_config_t uart_config = {
        .baud_rate = UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(UART_PORT, RX_BUF_SIZE * 2, 0, 0, NULL, 0);
    uart_param_config(UART_PORT, &uart_config);
    uart_set_pin(UART_PORT, UART_TX_PIN, UART_RX_PIN, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

// WiFi 事件处理：连接、断线重连
static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START)
    {
        ESP_LOGI(TAG, "wifi connecting to %s", WIFI_SSID);
        esp_wifi_connect();
    }
    else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
    {
        ESP_LOGI(TAG, "wifi disconnected, retry...");
        esp_wifi_connect();   // 断线自动重连
    }
    else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "got ip:" IPSTR, IP2STR(&event->ip_info.ip));

        // 拿到 IP 后重启 SNTP，确保时间能同步（否则 SNTP 要默认等很久才重试）
        esp_sntp_restart();
    }
}

// 初始化 WiFi：自动连接 + 断线重连
static void wifi_init(void)
{
    esp_netif_init();
    esp_event_loop_create_default();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_wifi_init(&cfg);

    // 注册 WiFi/IP 事件
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL);

    // 配置 WiFi 凭据
    wifi_config_t wifi_config = { 0 };
    strncpy((char *)wifi_config.sta.ssid, WIFI_SSID, sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, WIFI_PASS, sizeof(wifi_config.sta.password) - 1);
    esp_wifi_set_config(WIFI_IF_STA, &wifi_config);

    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_start();   // 启动后 WIFI_EVENT_STA_START 事件会触发，自动 connect
}

// 初始化 SNTP（网络校时）
static void init_sntp(void)
{
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "ntp.ntsc.ac.cn");
    esp_sntp_init();
}

void app_main(void)
{
    // 设置时区为北京时间（UTC+8），否则 SNTP 同步到的是 UTC 时间，比北京慢 8 小时
    setenv("TZ", "CST-8", 1);
    tzset();

    nvs_flash_init();
    wifi_init();
    init_sntp();
    uart_init();
    mqtt_init();

    ESP_LOGI(TAG, "firmware started");

    xTaskCreate(uart_rx_task, "uart_rx", 4096, NULL, 5, &uart_rx_task_handle);
}
