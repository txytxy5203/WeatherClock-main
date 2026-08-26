/**
 * STM32F407 Bootloader（阶段A 最小实现）
 *
 * 功能：
 *  1. 上电等待 3 秒，收到字符 'U' 就进入升级模式
 *  2. 升级模式：收 4 字节固件大小 + 固件数据，写入 APP 区（0x08008000）
 *  3. 自动跳转到 APP 运行
 *
 * 设计说明：
 *  - 裸机实现（不用 FreeRTOS），串口用轮询（不用中断/DMA），最小化、更可靠
 *  - Bootloader 占用 0x08000000 ~ 0x08007FFF（32KB，即 sector 0/1）
 *  - APP 起始地址 0x08008000
 *  - 阶段A 用 USART2（PA2=TX / PA3=RX）——因为电脑 USB-TTL 已接在 USART2
 *  - 阶段C 再改成 USART1（PA9/PA10），让 ESP32 传固件
 */
#include <stdbool.h>
#include "stm32f4xx.h"

#define APP_ADDR          0x08008000UL                       // APP 起始地址
#define APP_MAX_SIZE      (0x0807FFFFUL - APP_ADDR + 1)      // APP 区最大容量（480KB）

/* ---------------- 串口2（轮询，115200 8N1） ---------------- */

static void usart2_init(void)
{
    GPIO_InitTypeDef  gpio;
    USART_InitTypeDef usart;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOA, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_USART2, ENABLE);   // USART2 在 APB1！

    GPIO_PinAFConfig(GPIOA, GPIO_PinSource2, GPIO_AF_USART2);  // PA2 = TX
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource3, GPIO_AF_USART2);  // PA3 = RX

    GPIO_StructInit(&gpio);
    gpio.GPIO_Mode  = GPIO_Mode_AF;
    gpio.GPIO_Pin   = GPIO_Pin_2 | GPIO_Pin_3;
    gpio.GPIO_Speed = GPIO_High_Speed;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_PuPd  = GPIO_PuPd_UP;
    GPIO_Init(GPIOA, &gpio);

    USART_StructInit(&usart);
    usart.USART_BaudRate            = 115200;
    usart.USART_WordLength          = USART_WordLength_8b;
    usart.USART_StopBits            = USART_StopBits_1;
    usart.USART_Parity              = USART_Parity_No;
    usart.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    usart.USART_Mode                = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(USART2, &usart);
    USART_Cmd(USART2, ENABLE);
}

static void usart_putc(char c)
{
    while (USART_GetFlagStatus(USART2, USART_FLAG_TXE) == RESET);
    USART_SendData(USART2, (uint8_t)c);
}

static void usart_puts(const char *s)
{
    while (*s) usart_putc(*s++);
}

static uint8_t usart_getc(void)
{
    while (USART_GetFlagStatus(USART2, USART_FLAG_RXNE) == RESET);
    return (uint8_t)USART_ReceiveData(USART2);
}

/* ---------------- 毫秒延时（SysTick 轮询，不用中断） ---------------- */

static void delay_ms(uint32_t ms)
{
    while (ms--)
    {
        SysTick->LOAD = (SystemCoreClock / 1000) - 1;
        SysTick->VAL  = 0;
        SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk | SysTick_CTRL_ENABLE_Msk;
        while ((SysTick->CTRL & SysTick_CTRL_COUNTFLAG_Msk) == 0);
    }
    SysTick->CTRL = 0;
}

/* 等待一个字符，带超时；超时返回 false */
static bool wait_char_timeout(char *c, uint32_t timeout_ms)
{
    for (uint32_t t = 0; t < timeout_ms; t++)
    {
        if (USART_GetFlagStatus(USART2, USART_FLAG_RXNE) != RESET)
        {
            *c = (char)USART_ReceiveData(USART2);
            return true;
        }
        delay_ms(1);
    }
    return false;
}

/* 收 4 字节小端 uint32（固件大小） */
static uint32_t recv_u32_le(void)
{
    uint8_t b[4];
    b[0] = usart_getc();
    b[1] = usart_getc();
    b[2] = usart_getc();
    b[3] = usart_getc();
    return ((uint32_t)b[0]) | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* 擦除 APP 区（sector 2~7）并写入固件 */
static void do_upgrade(void)
{
    uint32_t size, i;
    uint32_t addr = APP_ADDR;
    uint8_t  data;

    usart_puts("UPGRADE\r\n");

    size = recv_u32_le();
    if (size == 0 || size > APP_MAX_SIZE)
    {
        usart_puts("BAD SIZE\r\n");
        return;
    }

    usart_puts("ERASE...\r\n");

    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                    FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

    /* 注意：STM32F4 的扇区编号间隔为 8（Sector_2=0x10 ... Sector_7=0x38），
       普通开发板常见坑里最容易踩的一个就是这里用 sec++ 导致擦错扇区 */
    for (uint32_t sec = FLASH_Sector_2; sec <= FLASH_Sector_7; sec += 8)
    {
        if (FLASH_EraseSector(sec, VoltageRange_3) != FLASH_COMPLETE)
        {
            usart_puts("ERASE FAIL\r\n");
            FLASH_Lock();
            return;
        }
    }

    usart_puts("PROGRAM...\r\n");

    for (i = 0; i < size; i++)
    {
        FLASH_ClearFlag(FLASH_FLAG_EOP);
        data = usart_getc();
        if (FLASH_ProgramByte(addr++, data) != FLASH_COMPLETE)
        {
            usart_puts("PROGRAM FAIL\r\n");
            FLASH_Lock();
            return;
        }
    }

    FLASH_Lock();
    usart_puts("DONE\r\n");
}

/* 跳转到 APP */
static void jump_to_app(void)
{
    typedef void (*app_entry_t)(void);
    app_entry_t app_entry;
    uint32_t   app_stack;

    app_stack = *(volatile uint32_t *)APP_ADDR;

    /* 栈顶指针合法性检查：合法范围 0x20000000 ~ 0x2001FFFF（128KB SRAM） */
    if ((app_stack & 0xFFF00000) != 0x20000000)
    {
        usart_puts("NO APP\r\n");
        return;
    }

    /* 取 APP 的复位向量（向量表第二项） */
    app_entry = (app_entry_t)(*(volatile uint32_t *)(APP_ADDR + 4));

    __disable_irq();
    __set_MSP(app_stack);
    app_entry();
}

int main(void)
{
    char c;

    SystemInit();

    usart2_init();
    usart_puts("BOOTLOADER\r\n");
    usart_puts("SEND U TO UPGRADE\r\n");

    if (wait_char_timeout(&c, 3000))
    {
        if (c == 'U')
        {
            do_upgrade();
        }
    }

    jump_to_app();

    /* 跳转失败才会走到这里 */
    usart_puts("HALT\r\n");
    while (1);
}
