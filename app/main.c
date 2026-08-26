#include "stm32f4xx.h"
#include "FreeRTOS.h"
#include "task.h"
#include "workqueue.h"
#include "app.h"
#include "ui.h"
#include "wifi.h"
#include "page.h"
#include "aht20.h"
#include <stdio.h>

extern void board_lowlevel_init(void);
extern void board_init(void);

/*
    驱动层 = "怎么操作硬件？"（换硬件就得改）
    应用层 = "产品要做什么？"（换了硬件它照样想干这件事）
    
    "我在跟谁打交道？"
        跟具体硬件芯片/外设交道 → 驱动层
        跟业务需求/使用场景交道 → 应用层
*/

static void main_init(void *param)
{
    // main_init里只会调用应用层的东西？
    board_init();
	
    ui_init();

    welcome_page_display();

    wifi_init();
    wifi_page_display();            // 显示连接WiFi时的等待界面
    wifi_wait_connect();

    main_page_display();
    app_init();

    vTaskDelete(NULL);      
}

int main(void)
{
    /* IAP：APP 被放在 0x08008000，必须先重定位中断向量表。
       注意：必须在任何外设/中断初始化之前设置，否则中断会跳到错误地址。 */
    SCB->VTOR = 0x08000000UL | 0x8000UL;   // FLASH_BASE | APP_OFFSET

    board_lowlevel_init();
    workqueue_init();

    // 创建主流程任务
    xTaskCreate(main_init, "init", 1024, NULL, 9, NULL);

    vTaskStartScheduler();      // 把 FreeRTOS 调度器启动

    while (1)
    {
        ; // code should not run here
    }
}
