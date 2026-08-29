#ifndef __ESP_AT_H__
#define __ESP_AT_H__

#include <stdbool.h>
#include <stdint.h>
#include "weather.h"

typedef struct
{
	char ssid[64];
	char bssid[18];
	int channel;
	int rssi;
	bool connected;
} esp_wifi_info_t;

typedef struct
{
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t weekday;
} esp_date_time_t;

bool esp_at_init(void);
bool esp_at_wifi_init(void);
bool esp_at_connect_wifi(const char *ssid, const char *pwd, const char *mac);
bool esp_at_get_wifi_info(esp_wifi_info_t *info);
bool wifi_is_connected(void);
bool esp_at_sntp_init(void);
bool esp_at_sntp_get_time(esp_date_time_t *date);
bool esp_at_get_weather(weather_info_t *weather);

// ===== 阶段2：MQTT 上云 =====

// 云端下发的 MQTT 消息（事件）
typedef struct
{
    char topic[64];    // 主题
    char payload[64];  // 消息内容
} esp_mqtt_event_t;

// MQTT 事件回调函数类型
typedef void (*esp_mqtt_event_cb_t)(esp_mqtt_event_t *event);

// 发布消息到云端主题
bool esp_at_mqtt_publish(const char *topic, const char *payload);

// 订阅云端主题（收到消息通过 callback 回调）
bool esp_at_mqtt_subscribe(const char *topic, esp_mqtt_event_cb_t callback);

// 请求 ESP32 下载固件并准备升级（下载完返回 true，之后 STM32 可软件复位进 Bootloader）
bool esp_at_ota_start(const char *url);

#endif /* __ESP_AT_H__ */
