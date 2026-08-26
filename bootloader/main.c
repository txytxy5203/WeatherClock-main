/**
 * STM32F407 Bootloader（阶段B：断电安全升级）
 *
 * 升级协议：
 *   ① 上电打印 BOOTLOADER，3 秒内发 'U'(0x55) 进入升级
 *   ② 发 4 字节固件大小（小端）
 *   ③ Bootloader 擦除外置 W25Q16，打印 "READY"
 *   ④ 发固件数据（连续流）
 *   ⑤ 发 4 字节 CRC32（固件数据的 CRC，小端）
 *   ⑥ 校验通过 → 从 W25Q16 搬进内部 Flash → "DONE" → 跳转 APP
 *
 * 阶段B 相比阶段A 的改进：
 *   1. 外置 W25Q16 暂存：传固件阶段断电不影响内部 Flash 旧 APP（断电安全）
 *   2. CRC32 校验：固件完整才搬进内部 Flash
 *   3. 串口 RX 改用"中断 + 环形缓冲区"：解决 115200 高速传输时，
 *      轮询接收 + 擦写 Flash 的等待导致数据溢出（overrun）丢失的问题
 *
 * 引脚：
 *   USART2：PA2(TX) / PA3(RX)   —— 与电脑 USB-TTL 通信
 *   W25Q16：SPI1（PB3/SCK, PB4/MISO, PB5/MOSI），CS=PB0
 */
#include <stdbool.h>
#include "stm32f4xx.h"
#include "w25q16.h"
#include "crc32.h"

#define APP_ADDR        0x08008000UL                       // APP 起始地址
#define APP_MAX_SIZE    (0x0807FFFFUL - APP_ADDR + 1)      // APP 区 480KB
#define CHUNK_SIZE      256u                               // 处理块大小（= W25Q16 页大小）
#define STAGING_ADDR    0UL                                // W25Q16 内暂存起始地址

/* ============ USART2 ============ */

static void usart2_init(void)
{
    GPIO_InitTypeDef  gpio;
    USART_InitTypeDef usart;
    NVIC_InitTypeDef  nvic;

    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOA, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_USART2, ENABLE);

    GPIO_PinAFConfig(GPIOA, GPIO_PinSource2, GPIO_AF_USART2);  // PA2=TX
    GPIO_PinAFConfig(GPIOA, GPIO_PinSource3, GPIO_AF_USART2);  // PA3=RX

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

    /* 接收中断：解决高速传输下的数据溢出（overrun） */
    USART_ITConfig(USART2, USART_IT_RXNE, ENABLE);
    nvic.NVIC_IRQChannel                   = USART2_IRQn;
    nvic.NVIC_IRQChannelPreemptionPriority = 0;
    nvic.NVIC_IRQChannelSubPriority        = 0;
    nvic.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&nvic);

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

/* ============ 毫秒延时（SysTick 轮询） ============ */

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

/* ============ 环形缓冲区（RX 中断写入，主循环读取） ============ */

#define RX_BUF_SIZE  2048u

static volatile uint8_t  rx_buf[RX_BUF_SIZE];
static volatile uint32_t rx_head = 0;   // 中断写入位置
static volatile uint32_t rx_tail = 0;   // 主循环读取位置

/* 接收中断：快速把字节存入环形缓冲区 */
void USART2_IRQHandler(void)
{
    if (USART_GetITStatus(USART2, USART_IT_RXNE) != RESET)
    {
        uint8_t    c    = (uint8_t)USART_ReceiveData(USART2);
        uint32_t   next = (rx_head + 1) % RX_BUF_SIZE;

        if (next != rx_tail)          // 缓冲区未满才写入（满了丢弃，避免覆盖）
        {
            rx_buf[rx_head] = c;
            rx_head = next;
        }
    }
}

static uint8_t ring_getc(void)
{
    while (rx_head == rx_tail);       // 阻塞等数据
    uint8_t c = rx_buf[rx_tail];
    rx_tail = (rx_tail + 1) % RX_BUF_SIZE;
    return c;
}

static bool ring_getc_timeout(uint8_t *c, uint32_t timeout_ms)
{
    for (uint32_t t = 0; t < timeout_ms; t++)
    {
        if (rx_head != rx_tail)
        {
            *c = rx_buf[rx_tail];
            rx_tail = (rx_tail + 1) % RX_BUF_SIZE;
            return true;
        }
        delay_ms(1);
    }
    return false;
}

/* ============ 辅助函数 ============ */

static uint32_t recv_u32_le(void)
{
    uint8_t b[4];
    b[0] = ring_getc();
    b[1] = ring_getc();
    b[2] = ring_getc();
    b[3] = ring_getc();
    return ((uint32_t)b[0]) | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

/* 擦除内部 Flash 的 APP 区（sector 2~7） */
static void erase_internal_app(void)
{
    FLASH_Unlock();
    FLASH_ClearFlag(FLASH_FLAG_EOP | FLASH_FLAG_OPERR | FLASH_FLAG_WRPERR |
                    FLASH_FLAG_PGAERR | FLASH_FLAG_PGPERR | FLASH_FLAG_PGSERR);

    /* STM32F4 扇区编号间隔 8（Sector_2=0x10 ... Sector_7=0x38） */
    for (uint32_t sec = FLASH_Sector_2; sec <= FLASH_Sector_7; sec += 8)
    {
        FLASH_EraseSector(sec, VoltageRange_3);
    }
}

/* 把 W25Q16 里的固件搬进内部 Flash */
static void program_internal_from_staging(uint32_t size)
{
    static uint8_t buf[CHUNK_SIZE];
    uint32_t remaining = size;
    uint32_t offset    = 0;        // W25Q16 读取偏移
    uint32_t app_addr  = APP_ADDR; // 内部 Flash 写入地址

    erase_internal_app();

    while (remaining > 0)
    {
        uint32_t chunk = (remaining < CHUNK_SIZE) ? remaining : CHUNK_SIZE;

        w25q16_read(offset, buf, chunk);

        for (uint32_t i = 0; i < chunk; i++)
        {
            FLASH_ClearFlag(FLASH_FLAG_EOP);
            if (FLASH_ProgramByte(app_addr++, buf[i]) != FLASH_COMPLETE)
            {
                usart_puts("PROG INT FAIL\r\n");
                FLASH_Lock();
                return;
            }
        }

        offset    += chunk;
        remaining -= chunk;
    }

    FLASH_Lock();
}

/* ============ 升级主流程 ============ */

static void do_upgrade(void)
{
    static uint8_t buf[CHUNK_SIZE];
    uint32_t size, remaining, chunk, offset, i;
    uint32_t crc, expected_crc;

    usart_puts("UPGRADE\r\n");

    /* ① 收固件大小 */
    size = recv_u32_le();
    if (size == 0 || size > APP_MAX_SIZE)
    {
        usart_puts("BAD SIZE\r\n");
        return;
    }

    /* ② 初始化并擦除外置 W25Q16（写前必须先擦除） */
    w25q16_init();
    w25q16_chip_erase();
    usart_puts("READY\r\n");   // 通知主机：可以开始发固件了

    /* ③ 分块收固件：写 W25Q16 同时增量算 CRC */
    crc       = CRC32_INIT;
    remaining = size;
    offset    = STAGING_ADDR;
    while (remaining > 0)
    {
        chunk = (remaining < CHUNK_SIZE) ? remaining : CHUNK_SIZE;

        for (i = 0; i < chunk; i++)
            buf[i] = ring_getc();          // 从中断环形缓冲区取

        w25q16_write(offset, buf, chunk);  // 写到外置 Flash
        crc = crc32_update(crc, buf, chunk);

        offset    += chunk;
        remaining -= chunk;
    }

    /* ④ 收预期 CRC 并校验 */
    expected_crc = recv_u32_le();
    if (crc32_final(crc) != expected_crc)
    {
        usart_puts("CRC FAIL\r\n");
        return;                             // 校验失败，内部 Flash 旧 APP 不受影响
    }
    usart_puts("CRC OK\r\n");

    /* ⑤ 校验通过，才搬进内部 Flash */
    usart_puts("PROG INT...\r\n");
    program_internal_from_staging(size);

    usart_puts("DONE\r\n");
}

/* ============ 跳转 APP ============ */

static void jump_to_app(void)
{
    typedef void (*app_entry_t)(void);
    app_entry_t app_entry;
    uint32_t   app_stack;

    app_stack = *(volatile uint32_t *)APP_ADDR;

    if ((app_stack & 0xFFF00000) != 0x20000000)
    {
        usart_puts("NO APP\r\n");
        return;
    }

    app_entry = (app_entry_t)(*(volatile uint32_t *)(APP_ADDR + 4));

    __disable_irq();
    __set_MSP(app_stack);
    app_entry();
}

int main(void)
{
    uint8_t c;

    SystemInit();
    usart2_init();

    usart_puts("BOOTLOADER\r\n");
    usart_puts("SEND U TO UPGRADE\r\n");

    if (ring_getc_timeout(&c, 3000))
    {
        if (c == 'U')
            do_upgrade();
    }

    jump_to_app();

    usart_puts("HALT\r\n");
    while (1);
}
