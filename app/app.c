#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "stm32f4xx.h"
#include "FreeRTOS.h"
#include "task.h"
#include "timers.h"
#include "workqueue.h"
#include "rtc.h"
#include "aht20.h"
#include "esp_at.h"
#include "weather.h"
#include "page.h"
#include "app.h"

#define MILLISECONDS(x) (x)
#define SECONDS(x)      MILLISECONDS((x) * 1000)
#define MINUTES(x)      SECONDS((x) * 60)
#define HOURS(x)        MINUTES((x) * 60)
#define DAYS(x)          HOURS((x) * 24)

//更新周期表
#define TIME_SYNC_INTERVAL          HOURS(1)
#define WIFI_UPDATE_INTERVAL        SECONDS(5)
#define TIME_UPDATE_INTERVAL        SECONDS(1)
#define INNER_UPDATE_INTERVAL       SECONDS(3)
#define OUTDOOR_UPDATE_INTERVAL     MINUTES(1)

#define MLOOP_EVT_TIME_SYNC         (1 << 0)
#define MLOOP_EVT_WIFI_UPDATE       (1 << 1)
#define MLOOP_EVT_INNER_UPDATE      (1 << 2)
#define MLOOP_EVT_OUTDOOR_UPDATE    (1 << 3)
#define MLOOP_EVT_ALL               (MLOOP_EVT_TIME_SYNC | \
                                     MLOOP_EVT_WIFI_UPDATE | \
                                     MLOOP_EVT_INNER_UPDATE | \
                                     MLOOP_EVT_OUTDOOR_UPDATE)

// ===== 阶段C：OTA =====
static volatile bool ota_request = false;
static char ota_url[128];

static TimerHandle_t time_sync_timer;
static TimerHandle_t wifi_update_timer;
static TimerHandle_t time_update_timer;
static TimerHandle_t inner_update_timer;
static TimerHandle_t outdoor_update_timer;

// 更新RTC时钟
static void time_sync(void)
{
    uint32_t restart_sync_delay = TIME_SYNC_INTERVAL;
    rtc_date_time_t rtc_date = { 0 };

    esp_date_time_t esp_date = { 0 };
    if (!esp_at_sntp_get_time(&esp_date))
    {
        printf("[SNTP] get time failed\n");
        restart_sync_delay = SECONDS(1);
        goto err;
    }
    
    if (esp_date.year < 2000)
    {
        // esp_at_snap 数据的合理性
        printf("[SNTP] invalid date formate\n");
        restart_sync_delay = SECONDS(1);
        goto err;
    }
    
    printf("[SNTP] sync time: %04u-%02u-%02u %02u:%02u:%02u (%d)\n",
        esp_date.year, esp_date.month, esp_date.day,
        esp_date.hour, esp_date.minute, esp_date.second, esp_date.weekday);
    
    rtc_date.year = esp_date.year;
    rtc_date.month = esp_date.month;
    rtc_date.day = esp_date.day;
    rtc_date.hour = esp_date.hour;
    rtc_date.minute = esp_date.minute;
    rtc_date.second = esp_date.second;
    rtc_date.weekday = esp_date.weekday;
    rtc_set_time(&rtc_date);
    
err:
    xTimerChangePeriod(time_sync_timer, pdMS_TO_TICKS(restart_sync_delay), 0);
}

static void wifi_update(void)
{
    static esp_wifi_info_t last_info = { 0 };

    esp_wifi_info_t info = { 0 };
    if (!esp_at_get_wifi_info(&info))
    {
        printf("[AT] wifi info get failed\n");
        return;
    }
    
    if (memcmp(&info, &last_info, sizeof(esp_wifi_info_t)) == 0)
    {
        return;
    }
    
    if (last_info.connected == info.connected)
    {
        return;
    }
    
    if (info.connected)
    {
        printf("[WIFI] connected to %s\n", info.ssid);
        printf("[WIFI] SSID: %s, BSSID: %s, Channel: %d, RSSI: %d\n",
                info.ssid, info.bssid, info.channel, info.rssi);
        main_page_redraw_wifi_ssid(info.ssid);
    }
    else
    {
        printf("[WIFI] disconnected from %s\n", last_info.ssid);
        main_page_redraw_wifi_ssid("wifi lost");
    }
    
    memcpy(&last_info, &info, sizeof(esp_wifi_info_t));
}

static void time_update(void)
{
    static rtc_date_time_t last_date = { 0 };
    
    rtc_date_time_t date;
    rtc_get_time(&date);
    
    if (date.year < 2020)
    {
        return;
    }

    // 没变化就跳过   避免无意义地刷屏消耗资源
    if (memcmp(&date, &last_date, sizeof(rtc_date_time_t)) == 0)   
        return;
    
    memcpy(&last_date, &date, sizeof(rtc_date_time_t));
    main_page_redraw_time(&date);
    main_page_redraw_date(&date);
}

static void inner_update(void)
{
    static float last_temperature, last_humidity;
    
    if (!aht20_start_measurement())
    {
        printf("[AHT20] start measurement failed\n");
        return;
    }
    
    if (!aht20_wait_for_measurement())
    {
        printf("[AHT20] wait for measurement failed\n");
        return;
    }
    
    float temperature = 0.0f, humidity = 0.0f;
    
    if (!aht20_read_measurement(&temperature, &humidity))
    {
        printf("[AHT20] read measurement failed\n");
        return;
    }
    
    // 阶段2：温湿度上报云端（每次读数都发布，手机实时可见，也相当于心跳）
    {
        char payload[16];
        snprintf(payload, sizeof(payload), "%.1f", temperature);
        esp_at_mqtt_publish("device/weatherclock/temperature", payload);
        snprintf(payload, sizeof(payload), "%.1f", humidity);
        esp_at_mqtt_publish("device/weatherclock/humidity", payload);
    }

    if (temperature == last_temperature && humidity == last_humidity)
    {
        return;
    }
    
    last_temperature = temperature;
    last_humidity = humidity;
    
    printf("[AHT20] Temperature: %.1f, Humidity: %.1f\n", temperature, humidity);
    main_page_redraw_inner_temperature(temperature);
    main_page_redraw_inner_humidity(humidity);
}

static void outdoor_update(void)
{
    static weather_info_t last_weather = { 0 };
    
    weather_info_t weather = { 0 };
    // 天气的 HTTP 请求和 JSON 解析已下沉到 ESP32 固件
    // STM32 只发结构化请求 get_weather，ESP32 返回解析好的天气数据
    if (!esp_at_get_weather(&weather))
    {
        printf("[WEATHER] get weather failed\n");
        return;
    }
    
    if (memcmp(&last_weather, &weather, sizeof(weather_info_t)) == 0)
    {
        return;
    }
    
    memcpy(&last_weather, &weather, sizeof(weather_info_t));
    printf("[WEATHER] %s, %s, %.1f\n", weather.city, weather.weather, weather.temperature);
    
    main_page_redraw_outdoor_temperature(weather.temperature);
    main_page_redraw_outdoor_weather_icon(weather.weather_code);
}

// ===== 阶段2：MQTT 云端命令回调 =====
// 重要：此回调运行在 USART1 接收中断上下文里，绝不能调 printf！
//       printf 底层 fputc 是轮询阻塞发送；且在中断里调 printf 可能触发
//       newlib 的 I/O 锁重入死锁，把整个系统卡死。
//       所以这里只做最轻量的操作：判断命令 + 设置标志，打印一律留给任务做。
static void on_mqtt_event(esp_mqtt_event_t *event)
{
    if (strncmp(event->payload, "ota:", 4) == 0)
    {
        // 云端下发 OTA 命令，payload 格式 "ota:http://..."
        strncpy(ota_url, event->payload + 4, sizeof(ota_url) - 1);
        ota_url[sizeof(ota_url) - 1] = '\0';

        // 去掉末尾可能带的 \r \n：某些 MQTT 客户端/主题会附上换行，
        // 若不剥掉，URL 里就混进换行，拼出的 JSON 帧会被切成两半
        size_t l = strlen(ota_url);
        while (l > 0 && (ota_url[l - 1] == '\n' || ota_url[l - 1] == '\r'))
            ota_url[--l] = '\0';

        ota_request = true;
    }
}

// ===== 阶段C：OTA 任务（低优先级，阻塞等待 OTA 请求） =====
static void ota_task(void *param)
{
    (void)param;
    printf("[OTA] task running\n");   // 诊断：确认任务被创建且开始调度
    while (1)
    {
        while (!ota_request)
            vTaskDelay(pdMS_TO_TICKS(100));

        ota_request = false;
        printf("[OTA] start: %s\n", ota_url);

        if (esp_at_ota_start(ota_url))
        {
            printf("[OTA] downloaded, resetting...\n");
            vTaskDelay(pdMS_TO_TICKS(200));
            NVIC_SystemReset();
        }
        else
        {
            printf("[OTA] download failed\n");
        }
    }
}

// 一个"无参函数指针"类型
typedef void (*app_job_t)(void);

static void app_work(void *param)
{
    app_job_t job = (app_job_t)param;
    job();
}

// 慢任务  走工作队列 有阻塞
static void work_timer_cb(TimerHandle_t timer)
{   
    app_job_t job = (app_job_t)pvTimerGetTimerID(timer);
    workqueue_run(app_work, job);
}
// 快任务    直接执行    无阻塞
static void app_timer_cb(TimerHandle_t timer)
{
    // pvTimerGetTimerID(timer) 取出创建时传入的 time_update 函数指针
    // 再封装成 app_job_t 类型传给 app_work
    app_job_t job = (app_job_t)pvTimerGetTimerID(timer);
    job();
}

void app_init(void)
{
    // 创建5个更新的定时器
    
    // pdTRUE 自动重载 = 周期性触发
    // pdFALSE 一次性的
    time_update_timer = xTimerCreate("time update", pdMS_TO_TICKS(TIME_UPDATE_INTERVAL), pdTRUE, time_update, app_timer_cb);
    time_sync_timer = xTimerCreate("time sync", pdMS_TO_TICKS(200), pdFALSE, time_sync, work_timer_cb);
    wifi_update_timer = xTimerCreate("wifi update", pdMS_TO_TICKS(WIFI_UPDATE_INTERVAL), pdTRUE, wifi_update, work_timer_cb);
    inner_update_timer = xTimerCreate("inner upadte", pdMS_TO_TICKS(INNER_UPDATE_INTERVAL), pdTRUE, inner_update, work_timer_cb);
    outdoor_update_timer = xTimerCreate("outdoor update", pdMS_TO_TICKS(OUTDOOR_UPDATE_INTERVAL), pdTRUE, outdoor_update, work_timer_cb);

    // 先立即执行一次 也就是说不等第一个周期
    workqueue_run(app_work, time_sync);
    workqueue_run(app_work, wifi_update);
    workqueue_run(app_work, inner_update);
    workqueue_run(app_work, outdoor_update);

    // 阶段2：订阅云端命令主题（下发的命令通过 on_mqtt_event 回调处理）
    esp_at_mqtt_subscribe("device/weatherclock/command", on_mqtt_event);

    // 阶段C：创建 OTA 任务（低优先级，负责下载固件 + 软件复位）
    xTaskCreate(ota_task, "ota", 1024, NULL, 4, NULL);
    
    // 启动所有定时器
    xTimerStart(time_update_timer, 0);
    xTimerStart(time_sync_timer, 0);
    xTimerStart(wifi_update_timer, 0);
    xTimerStart(inner_update_timer, 0);
    xTimerStart(outdoor_update_timer, 0);
}
