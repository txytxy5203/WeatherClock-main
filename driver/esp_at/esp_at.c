#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "stm32f4xx.h"
#include "esp_at.h"

#define ESP_AT_DEBUG    1

// 应答类型（新协议只需区分 OK / ERROR / NONE）
typedef enum
{
    ACK_NONE,
    ACK_OK,
    ACK_ERROR,
} at_ack_t;

// 接收相关全局变量
static char rxbuf[1024];        // 接收缓冲区（只用于接收）
static uint32_t rxlen;          // 已接收字节数
static at_ack_t rxack;          // 最近匹配到的应答类型
static SemaphoreHandle_t at_ack_sempahore;  // 收发同步信号量

// 发送互斥量：多任务并发发命令时，串行化"发送+等响应"整段
static SemaphoreHandle_t tx_mutex;

// MQTT 事件回调（阶段2：ES32 主动推送云命令时调用，在中断里触发）
static esp_mqtt_event_cb_t mqtt_event_cb = NULL;

static bool esp_at_write_command(const char *frame, uint32_t timeout);
static bool esp_at_wait_boot(uint32_t timeout);

// ================== 底层初始化（与协议无关，保持不变） ==================

static void esp_at_io_init(void)
{
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource9, GPIO_AF_USART1);
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource10, GPIO_AF_USART1);

    GPIO_InitTypeDef GPIO_InitStructure;
    GPIO_StructInit(&GPIO_InitStructure);
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_AF;
    GPIO_InitStructure.GPIO_Speed = GPIO_High_Speed;
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_9 | GPIO_Pin_10;
    GPIO_Init(GPIOA, &GPIO_InitStructure);
}

static void esp_at_usart_init(void)
{
    USART_InitTypeDef USART_InitStructure;
    USART_StructInit(&USART_InitStructure);

    USART_InitStructure.USART_BaudRate = 115200;
    USART_InitStructure.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    USART_InitStructure.USART_Mode = USART_Mode_Rx | USART_Mode_Tx;
    USART_InitStructure.USART_Parity = USART_Parity_No;
    USART_InitStructure.USART_StopBits = USART_StopBits_1;
    USART_InitStructure.USART_WordLength = USART_WordLength_8b;

    USART_Init(USART1, &USART_InitStructure);
    USART_DMACmd(USART1, USART_DMAReq_Tx, ENABLE);   // TX 走 DMA
    USART_ITConfig(USART1, USART_IT_RXNE, ENABLE);   // RX 走中断
    USART_Cmd(USART1, ENABLE);
}

static void esp_at_dma_init(void)
{
    DMA_InitTypeDef DMA_InitStruct;
    DMA_StructInit(&DMA_InitStruct);
    DMA_InitStruct.DMA_Channel = DMA_Channel_4;
    DMA_InitStruct.DMA_PeripheralBaseAddr = (uint32_t)&USART1->DR;
    DMA_InitStruct.DMA_DIR = DMA_DIR_MemoryToPeripheral;
    DMA_InitStruct.DMA_PeripheralInc = DMA_PeripheralInc_Disable;
    DMA_InitStruct.DMA_PeripheralDataSize = DMA_PeripheralDataSize_Byte;
    DMA_InitStruct.DMA_MemoryInc = DMA_MemoryInc_Enable;
    DMA_InitStruct.DMA_MemoryDataSize = DMA_MemoryDataSize_Byte;
    DMA_InitStruct.DMA_Mode = DMA_Mode_Normal;
    DMA_InitStruct.DMA_Priority = DMA_Priority_Medium;
    DMA_InitStruct.DMA_FIFOMode = DMA_FIFOMode_Enable;
    DMA_InitStruct.DMA_FIFOThreshold = DMA_FIFOThreshold_Full;
    DMA_InitStruct.DMA_MemoryBurst = DMA_MemoryBurst_INC8;
    DMA_InitStruct.DMA_PeripheralBurst = DMA_PeripheralBurst_Single;
    DMA_Init(DMA2_Stream7, &DMA_InitStruct);
}

static void esp_at_int_init(void)
{
    NVIC_InitTypeDef NVIC_InitStructure;
    NVIC_InitStructure.NVIC_IRQChannel = USART1_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 5;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority = 0;
    NVIC_InitStructure.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&NVIC_InitStructure);
    NVIC_SetPriority(USART1_IRQn, 5);
}

static void esp_at_lowlevel_init(void)
{
    esp_at_usart_init();
    esp_at_dma_init();
    esp_at_int_init();
    esp_at_io_init();
}

// ================== 发送（不变） ==================

static void esp_at_usart_write(const char *data)
{
    uint32_t len = strlen(data);

    DMA2_Stream7->M0AR = (uint32_t)data;
    DMA2_Stream7->NDTR = len;

    DMA_ClearFlag(DMA2_Stream7, DMA_FLAG_TCIF7);
    DMA_Cmd(DMA2_Stream7, ENABLE);

    // 等待 DMA 传输完成，确保命令完整发出、且 DMA 流释放
    // （否则下一次发送时 DMA 可能还在忙，导致命令发不出去）
    while (DMA_GetFlagStatus(DMA2_Stream7, DMA_FLAG_TCIF7) == RESET);
    while (USART_GetFlagStatus(USART1, USART_FLAG_TC) == RESET);
    USART_ClearFlag(USART1, USART_FLAG_TC);
}

// ================== 匹配与接收 ==================

// 匹配 JSON 帧里的 "result":"ok" 或 "result":"error"
static at_ack_t match_response(const char *str)
{
    if (strstr(str, "\"result\":\"ok\""))
        return ACK_OK;
    if (strstr(str, "\"result\":\"error\""))
        return ACK_ERROR;
    return ACK_NONE;
}

static at_ack_t esp_at_usart_wait_receive(uint32_t timeout)
{
    bool acked = xSemaphoreTake(at_ack_sempahore, pdMS_TO_TICKS(timeout)) == pdPASS;
    return acked ? rxack : ACK_NONE;
}

// 核心：发送一帧 JSON 命令，等待并返回是否 ok
// 用互斥量保护"发送+等响应"整段，因为多任务会并发调用、共享 UART TX 和响应状态
static bool esp_at_write_command(const char *frame, uint32_t timeout)
{
    bool result;
    at_ack_t ack;

    xSemaphoreTake(tx_mutex, portMAX_DELAY);

#if ESP_AT_DEBUG
    printf("[PROTO] Send: %s\n", frame);
#endif

    // 必须在发送前清零，避免长帧发送期间进入的接收数据被错误丢弃
    rxlen = 0;
    rxack = ACK_NONE;

    esp_at_usart_write(frame);
    ack = esp_at_usart_wait_receive(timeout);
    result = (ack == ACK_OK);

#if ESP_AT_DEBUG
    printf("[PROTO] Resp: %s\n", rxbuf);
#endif

    xSemaphoreGive(tx_mutex);
    return result;
}

static const char *esp_at_get_response(void)
{
    return rxbuf;
}

// 开机握手：反复发 get_wifi_info 直到 ESP32 应答 ok
static bool esp_at_wait_boot(uint32_t timeout)
{
    for (int t = 0; t < timeout; t += 100)
    {
        if (esp_at_write_command("{\"cmd\":\"get_wifi_info\",\"params\":{}}\n", 100))
            return true;
    }
    return false;
}

// ================== 对外接口 ==================

bool esp_at_init(void)
{
    at_ack_sempahore = xSemaphoreCreateBinary();
    configASSERT(at_ack_sempahore);

    tx_mutex = xSemaphoreCreateMutex();
    configASSERT(tx_mutex);

    esp_at_lowlevel_init();

    if (!esp_at_wait_boot(3000))
        return false;

    return true;
}

bool esp_at_wifi_init(void)
{
    // 新架构：ESP32 固件启动时自动进入 station 模式，此函数保留以兼容上层接口
    return true;
}

bool esp_at_connect_wifi(const char *ssid, const char *pwd, const char *mac)
{
    char frame[192];
    (void)mac;
    if (ssid == NULL || pwd == NULL)
        return false;

    snprintf(frame, sizeof(frame),
             "{\"cmd\":\"connect_wifi\",\"params\":{\"ssid\":\"%s\",\"pwd\":\"%s\"}}\n",
             ssid, pwd);

    return esp_at_write_command(frame, 5000);
}

// 解析 get_wifi_info 的响应
static bool parse_wifi_info_response(const char *response, esp_wifi_info_t *info)
{
    // {"cmd":"get_wifi_info","result":"ok","data":{"connected":true,"ssid":"txy",...}}
    const char *p;

    info->connected = (strstr(response, "\"connected\":true") != NULL);

    p = strstr(response, "\"ssid\":\"");
    if (p) { p += strlen("\"ssid\":\""); sscanf(p, "%63[^\"]", info->ssid); }

    p = strstr(response, "\"bssid\":\"");
    if (p) { p += strlen("\"bssid\":\""); sscanf(p, "%17[^\"]", info->bssid); }

    p = strstr(response, "\"channel\":");
    if (p) { p += strlen("\"channel\":"); info->channel = atoi(p); }

    p = strstr(response, "\"rssi\":");
    if (p) { p += strlen("\"rssi\":"); info->rssi = atoi(p); }

    return true;
}

bool esp_at_get_wifi_info(esp_wifi_info_t *info)
{
    if (!esp_at_write_command("{\"cmd\":\"get_wifi_info\",\"params\":{}}\n", 2000))
        return false;

    return parse_wifi_info_response(esp_at_get_response(), info);
}

bool wifi_is_connected(void)
{
    esp_wifi_info_t info;
    if (esp_at_get_wifi_info(&info))
        return info.connected;
    return false;
}

bool esp_at_sntp_init(void)
{
    // 新架构：ESP32 固件自动配置 SNTP，此函数保留以兼容上层接口
    return true;
}

// 解析 get_time 的响应
static bool parse_time_response(const char *response, esp_date_time_t *date)
{
    // {"cmd":"get_time","result":"ok","data":{"year":2026,...,"weekday":1}}
    const char *p;

    p = strstr(response, "\"year\":");    if (p) { p += strlen("\"year\":");    sscanf(p, "%hu",  &date->year); }
    p = strstr(response, "\"month\":");   if (p) { p += strlen("\"month\":");   sscanf(p, "%hhu", &date->month); }
    p = strstr(response, "\"day\":");     if (p) { p += strlen("\"day\":");     sscanf(p, "%hhu", &date->day); }
    p = strstr(response, "\"hour\":");    if (p) { p += strlen("\"hour\":");    sscanf(p, "%hhu", &date->hour); }
    p = strstr(response, "\"minute\":");  if (p) { p += strlen("\"minute\":");  sscanf(p, "%hhu", &date->minute); }
    p = strstr(response, "\"second\":");  if (p) { p += strlen("\"second\":");  sscanf(p, "%hhu", &date->second); }
    p = strstr(response, "\"weekday\":"); if (p) { p += strlen("\"weekday\":"); sscanf(p, "%hhu", &date->weekday); }

    return true;
}

bool esp_at_sntp_get_time(esp_date_time_t *date)
{
    if (!esp_at_write_command("{\"cmd\":\"get_time\",\"params\":{}}\n", 2000))
        return false;

    return parse_time_response(esp_at_get_response(), date);
}

// 解析 get_weather 的响应
static bool parse_weather_response(const char *response, weather_info_t *weather)
{
    // {"cmd":"get_weather","result":"ok","data":{"city":"Shanghai","weather":"Cloudy","code":"4","temperature":"32"}}
    const char *p;

    p = strstr(response, "\"city\":\"");        if (p) { p += strlen("\"city\":\"");          sscanf(p, "%31[^\"]", weather->city); }
    p = strstr(response, "\"weather\":\"");     if (p) { p += strlen("\"weather\":\"");       sscanf(p, "%15[^\"]", weather->weather); }
    p = strstr(response, "\"code\":\"");        if (p) { p += strlen("\"code\":\"");          weather->weather_code = atoi(p); }
    p = strstr(response, "\"temperature\":\""); if (p) { p += strlen("\"temperature\":\"");   weather->temperature = atof(p); }

    return true;
}

bool esp_at_get_weather(weather_info_t *weather)
{
    // 城市由 ESP32 固件内部配置管理，STM32 只发"给我天气"
    if (!esp_at_write_command("{\"cmd\":\"get_weather\",\"params\":{}}\n", 5000))
        return false;

    return parse_weather_response(esp_at_get_response(), weather);
}

// ================== 阶段2：MQTT ==================

// 发布消息到云端主题
bool esp_at_mqtt_publish(const char *topic, const char *payload)
{
    char frame[192];
    if (topic == NULL || payload == NULL)
        return false;

    snprintf(frame, sizeof(frame),
             "{\"cmd\":\"mqtt_publish\",\"params\":{\"topic\":\"%s\",\"payload\":\"%s\"}}\n",
             topic, payload);

    return esp_at_write_command(frame, 2000);
}

// 订阅云端主题，注册事件回调
bool esp_at_mqtt_subscribe(const char *topic, esp_mqtt_event_cb_t callback)
{
    char frame[128];
    if (topic == NULL)
        return false;

    mqtt_event_cb = callback;   // 注册回调（收到云端消息时在中断里调用）

    snprintf(frame, sizeof(frame),
             "{\"cmd\":\"mqtt_subscribe\",\"params\":{\"topic\":\"%s\"}}\n",
             topic);

    return esp_at_write_command(frame, 2000);
}

// 请求 ESP32 下载固件并准备升级（下载完返回 true；下载可能耗时几秒，timeout 给足）
bool esp_at_ota_start(const char *url)
{
    char frame[256];
    if (url == NULL)
        return false;

    snprintf(frame, sizeof(frame),
             "{\"cmd\":\"ota_start\",\"params\":{\"url\":\"%s\"}}\n",
             url);

    return esp_at_write_command(frame, 30000);
}

// 解析事件帧：{"event":"mqtt_message","data":{"topic":"...","payload":"..."}}
static void handle_mqtt_event(const char *response)
{
    if (mqtt_event_cb == NULL)
        return;

    esp_mqtt_event_t event;
    memset(&event, 0, sizeof(event));

    const char *p;

    p = strstr(response, "\"topic\":\"");
    if (p) { p += strlen("\"topic\":\""); sscanf(p, "%63[^\"]", event.topic); }

    p = strstr(response, "\"payload\":\"");
    if (p) { p += strlen("\"payload\":\""); sscanf(p, "%63[^\"]", event.payload); }

    mqtt_event_cb(&event);   // 调用用户在应用层注册的回调
}

// ================== 串口接收中断 ==================

void USART1_IRQHandler(void)
{
    if (USART_GetITStatus(USART1, USART_IT_RXNE) == SET)
    {
        if (rxlen < sizeof(rxbuf) - 1)
        {
            rxbuf[rxlen++] = USART_ReceiveData(USART1);
            if (rxbuf[rxlen - 1] == '\n')        // 收满一帧（一行 JSON）
            {
                rxbuf[rxlen] = '\0';

                // 优先判断是否是 ESP32 主动推送的事件帧（event 字段）
                if (strstr(rxbuf, "\"event\":\"mqtt_message\""))
                {
                    // 云端下发的 MQTT 消息：调用注册的回调（事件帧没有 result，不触发信号量）
                    handle_mqtt_event(rxbuf);
                }
                else
                {
                    // 普通命令响应：匹配 result，唤醒等待的命令发送者
                    at_ack_t ack = match_response(rxbuf);
                    if (ack != ACK_NONE)
                    {
                        rxack = ack;
                        BaseType_t pxHigherPriorityTaskWoken;
                        xSemaphoreGiveFromISR(at_ack_sempahore, &pxHigherPriorityTaskWoken);
                        portYIELD_FROM_ISR(pxHigherPriorityTaskWoken);
                    }
                }
            }
        }

        USART_ClearITPendingBit(USART1, USART_IT_RXNE);
    }
}
