#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include "stm32f4xx.h"
#include "esp_at.h"


#define ESP_AT_DEBUG    0

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

// 应答枚举类型
typedef enum
{
    AT_ACK_NONE,        // 没有匹配到任何应答
    AT_ACK_OK,          // 匹配到 "OK\r\n"
    AT_ACK_ERROR,       // 匹配到 "ERROR\r\n"
    AT_ACK_BUSY,        // 匹配到 busy
    AT_ACK_READY,       // 匹配到 ready
} at_ack_t;

typedef struct
{
    at_ack_t ack;
    const char *string;
} at_ack_match_t;

// 匹配应答字符串和枚举值的数组  其实就是字典
// C里面还可以使用 switch—case 和 二维数组 代替字典
static const at_ack_match_t at_ack_matches[] = 
{
    {AT_ACK_OK, "OK\r\n"},
    {AT_ACK_ERROR, "ERROR\r\n"},
    {AT_ACK_BUSY, "busy p§?§?\r\n"},
    {AT_ACK_READY, "ready\r\n"},
};

static char *rxline;            // 指向 rxbuf 中当前行的指针
static char rxbuf[1024];        // 接收缓冲区
static uint32_t rxlen;          // 接收缓冲区中已接收的字节数
static at_ack_t rxack;          // 接收缓冲区中匹配到的应答类型
static SemaphoreHandle_t at_ack_sempahore;      // 用于等待ESP32模块应答的信号量

static bool esp_at_write_command(const char *command, uint32_t timeout);
static bool esp_at_wait_boot(uint32_t timeout);
static bool esp_at_wait_ready(uint32_t timeout);

// 初始化串口 GPIO 引脚  复用为USART1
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
    USART_DMACmd(USART1, USART_DMAReq_Tx, ENABLE);          // TX 走 DMA
    USART_ITConfig(USART1, USART_IT_RXNE, ENABLE);          // RX 走 中断
    USART_Cmd(USART1, ENABLE);
}

static void esp_at_dma_init(void)
{
    // 为什么用 DMA？CPU 设好"搬哪、搬多少"后，DMA 硬件自动把字符串一个字符一个字符地写进串口寄存器
    // CPU 全程不参与 效率高。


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

// 初始化配置串口、DMA、GPIO、NVIC
static void esp_at_lowlevel_init(void)
{
    // 四个初始化一次打包
    esp_at_usart_init();
    esp_at_dma_init();
    esp_at_int_init();
    esp_at_io_init();
}

bool esp_at_init(void)
{
    at_ack_sempahore = xSemaphoreCreateBinary();
    configASSERT(at_ack_sempahore);
    
    esp_at_lowlevel_init();
    
    if (!esp_at_wait_boot(3000))      // 反复发送 "AT\r\n" 等待 ESP32/ESP8266 模块启动  回答OK
        return false;
    if (!esp_at_write_command("AT+RESTORE\r\n", 2000))      // 恢复出厂
        return false;
    if (!esp_at_wait_ready(5000))                           // 等重启后输出 "ready"
        return false;
    
    return true;
}

// DMA 发出命令
static void esp_at_usart_write(const char *data)
{
	uint32_t len = strlen(data);
    
    DMA2_Stream7->M0AR = (uint32_t)data;            // 把命令字符串地址告诉 DMA
    DMA2_Stream7->NDTR = len;                       // 把命令字符串长度告诉 DMA

    DMA_ClearFlag(DMA2_Stream7, DMA_FLAG_TCIF7);     
    DMA_Cmd(DMA2_Stream7, ENABLE);                  // 启动DMA传输

}

static at_ack_t match_internal_ack(const char *str)
{
    for (uint32_t i = 0; i < ARRAY_SIZE(at_ack_matches); i++)
    {
        if (strcmp(str, at_ack_matches[i].string) == 0)
            return at_ack_matches[i].ack;
    }
    
    return AT_ACK_NONE;
}

// 核心函数 2  wait_receive
static at_ack_t esp_at_usart_wait_receive(uint32_t timeout)
{
	rxlen = 0;
    rxline = rxbuf;
    bool acked = xSemaphoreTake(at_ack_sempahore, pdMS_TO_TICKS(timeout)) == pdPASS;
    return acked ? rxack : AT_ACK_NONE;
}

static bool esp_at_wait_ready(uint32_t timeout)
{
    rxack = AT_ACK_NONE;
    return esp_at_usart_wait_receive(timeout) == AT_ACK_READY;
}

// 核心函数 1  write_command
static bool esp_at_write_command(const char *command, uint32_t timeout)
{
    /*
    任务 main_init 执行：
    esp_at_write_command("AT+CWMODE=1")
        │
        ├── esp_at_usart_write()      ← 发出命令（DMA 搬走）
        │
        ├── esp_at_usart_wait_receive()
        │       │
        │       └── xSemaphoreTake(信号量, 2000ms)
        │               │
        │   ┌───────────┴───────────┐
        │   │                       │
        │ 条件未满足               条件满足（ESP32 回来了）
        │（ESP32 还没回复）         │
        │       │                  │
        │  任务"睡着"了 ←──────── 中断里 xSemaphoreGiveFromISR()
        │  CPU 让给 UI任务/工作队列   把信号量"点亮"并唤醒它
        │       │                  │
        │  等待中...             任务被叫醒，xSemaphoreTake 返回
        │                           │
        │                      拿到 rxack = AT_ACK_OK
        └───────────────────────────┘
    return (rxack == AT_ACK_OK)  → true
    */

#if ESP_AT_DEBUG
    printf("[DEBUG] Send: %s\n", command);
#endif

    esp_at_usart_write(command);                        // 通过DMA发送AT命令
    at_ack_t ack = esp_at_usart_wait_receive(timeout);  // 等待接收响应    

#if ESP_AT_DEBUG
    printf("[DEBUG] Response:\n%s\n", rxbuf);
#endif

    return ack == AT_ACK_OK;
}

static const char *esp_at_get_response(void)
{
    return rxbuf;
}

static bool esp_at_wait_boot(uint32_t timeout)
{
    for (int t = 0; t < timeout; t += 100)
    {
        if (esp_at_write_command("AT\r\n", 100))
            return true;
    }
    
    return false;
}

bool esp_at_wifi_init(void)
{
    return esp_at_write_command("AT+CWMODE=1\r\n", 2000);
}

bool esp_at_connect_wifi(const char *ssid, const char *pwd, const char *mac)
{
    // 这里只管发命令，不管连接成功与否，连接成功与否由 esp_at_get_wifi_info() 来判断
    if (ssid == NULL || pwd == NULL)
        return false;
    
    char *cmd = rxbuf;
    int len = snprintf(cmd, sizeof(rxbuf), "AT+CWJAP=\"%s\",\"%s\"\r\n", ssid, pwd);
    if (mac)
        snprintf(cmd + len, sizeof(rxbuf) - len, ",\"%s\"", mac);
    
    return esp_at_write_command(cmd, 5000);
}

static bool parse_cwstate_response(const char *response, esp_wifi_info_t *info)
{
//    AT+CWSTATE?
//    +CWSTATE:2,"Xiaomi Mi MIX 3_5577"

//    OK
	response = strstr(response, "+CWSTATE:");       // 在response中找 "+CWSTATE："
	if (response == NULL)
		return false;
	
	int wifi_state;
    // sscanf 匹配两个变量 
	if (sscanf(response, "+CWSTATE:%d,\"%63[^\"]", &wifi_state, info->ssid) != 2)
		return false;
	
    /*
    wifi_state	 含义	  connected
        0	    未初始化	false
        1	    未连接	    false
        2	    已连接	    true
    */
	info->connected = (wifi_state == 2);
	
	return true;
}

static bool parse_cwjap_response(const char *response, esp_wifi_info_t *info)
{
//    AT+CWJAP?
//    +CWJAP:"Xiaomi Mi MIX 3_5577","da:b5:3a:e3:2f:60",9,-48,0,1,3,0,1

//    OK
	response = strstr(response, "+CWJAP:");
	if (response == NULL)
		return false;
	
	if (sscanf(response, "+CWJAP:\"%63[^\"]\",\"%17[^\"]\",%d,%d", info->ssid, info->bssid, &info->channel, &info->rssi) != 4)
		return false;
	
	return true;
}

bool esp_at_get_wifi_info(esp_wifi_info_t *info) 
{
    // 查询wifi状态
    if (!esp_at_write_command("AT+CWSTATE?\r\n", 2000))
        return false;
    
    // get_response 得到esp_at 的回答
    if (!parse_cwstate_response(esp_at_get_response(), info))
        return false;
    
    // 如果已连接 再查详细信息
    if (info->connected == true)
    {
        if (!esp_at_write_command("AT+CWJAP?\r\n", 2000))
            return false;
        
        if (!parse_cwjap_response(esp_at_get_response(), info))
            return false;
    }
    return true;
}

bool wifi_is_connected(void)
{
    esp_wifi_info_t info;
    if (esp_at_get_wifi_info(&info))
    {
        return info.connected;
    }
    return false;
}

bool esp_at_sntp_init(void)
{
    if (!esp_at_write_command("AT+CIPSNTPCFG=1,8\r\n", 2000))
        return false;
    
    return true;
}

static uint8_t month_str_to_num(const char *month_str)
{
	const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", 
		"Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
	for (uint8_t i = 0; i < 12; i++)
	{
		if (strcmp(month_str, months[i]) == 0)
		{
			return i + 1;
		}
	}
	return 0;
}


static uint8_t weekday_str_to_num(const char *weekday_str)
{
	const char *weekdays[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
	for (uint8_t i = 0; i < 7; i++) {
		if (strcmp(weekday_str, weekdays[i]) == 0)
		{
			return i + 1;
		}
	}
	return 0;
}

static bool parse_cipsntptime_response(const char *response, esp_date_time_t *date)
{
//	AT+CIPSNTPTIME?
//	+CIPSNTPTIME:Sun Jul 27 14:07:19 2025
//	OK
	char weekday_str[8];
	char month_str[4];
	response = strstr(response, "+CIPSNTPTIME:");
	if (sscanf(response, "+CIPSNTPTIME:%3s %3s %hhu %hhu:%hhu:%hhu %hu", 
			   weekday_str, month_str, 
			   &date->day, &date->hour, &date->minute, &date->second, &date->year) != 7)
		return false;
	
	date->weekday = weekday_str_to_num(weekday_str);
	date->month = month_str_to_num(month_str);
	
	return true;
}

bool esp_at_sntp_get_time(esp_date_time_t *date)
{
    if (!esp_at_write_command("AT+CIPSNTPTIME?\r\n", 2000))
        return false;
    
    if (!parse_cipsntptime_response(esp_at_get_response(), date))
        return false;
    
    return true;
}

const char *esp_at_http_get(const char *url)
{
//    AT+HTTPCLIENT=2,1,"https://api.seniverse.com/v3/weather/now.json?key=SfRic8Wmp-Qh3OeFk&location=WTEMH46Z5N09&language=en&unit=c",,,2
//    +HTTPCLIENT:261,{"results":[{"location":{"id":"WTEMH46Z5N09","name":"Hefei","country":"CN","path":"Hefei,Hefei,Anhui,China","timezone":"Asia/Shanghai","timezone_offset":"+08:00"},"now":{"text":"Cloudy","code":"4","temperature":"32"},"last_update":"2025-07-26T16:30:00+08:00"}]}

//    OK
    char *txbuf = rxbuf;
    snprintf(txbuf, sizeof(rxbuf), "AT+HTTPCLIENT=2,1,\"%s\",,,2\r\n", url);
    bool ret = esp_at_write_command(txbuf, 5000);
    return ret ? esp_at_get_response() : NULL;
}

void USART1_IRQHandler(void)
{    
    if (USART_GetITStatus(USART1, USART_IT_RXNE) == SET)
    {
        if (rxlen < sizeof(rxbuf) - 1)
        {
            rxbuf[rxlen++] = USART_ReceiveData(USART1);
            if (rxbuf[rxlen - 1] == '\n')
            {
                rxbuf[rxlen] = '\0';
                at_ack_t ack = match_internal_ack(rxline);      // 匹配 "OK\r\n" 等
                if (ack != AT_ACK_NONE)
                {
                    rxack = ack;
                    BaseType_t pxHigherPriorityTaskWoken;
                    // 点亮（中断里，带特殊的FromISR后缀）
                    xSemaphoreGiveFromISR(at_ack_sempahore, &pxHigherPriorityTaskWoken);
                    portYIELD_FROM_ISR(pxHigherPriorityTaskWoken);
                }
                rxline = rxbuf + rxlen;
            }
        }

        USART_ClearITPendingBit(USART1, USART_IT_RXNE);
    }
}
