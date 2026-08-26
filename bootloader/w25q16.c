/**
 * W25Q16 SPI Flash 驱动（阶段B）
 *
 * 采用 SPI1 + 软件 CS（PB0），裸机轮询方式（Bootloader 不用中断/DMA/FreeRTOS）。
 * W25Q16 关键操作：
 *   读数据   0x03
 *   页写     0x02（写入前页内已擦除的字节必须是 0xFF）
 *   读状态   0x05（bit0 = BUSY）
 *   写使能   0x06
 *   扇区擦除 0x20（4KB）
 *   整片擦除 0xC7
 *   读ID     0x9F
 */
#include "stm32f4xx.h"
#include "w25q16.h"

#define W25Q_CS_PIN   GPIO_Pin_0
#define W25Q_CS_PORT  GPIOB

#define CMD_WRITE_ENABLE  0x06
#define CMD_READ_STATUS   0x05
#define CMD_PAGE_PROGRAM  0x02
#define CMD_READ_DATA     0x03
#define CMD_SECTOR_ERASE  0x20
#define CMD_CHIP_ERASE    0xC7
#define CMD_READ_ID       0x9F

#define CS_LOW()   GPIO_ResetBits(W25Q_CS_PORT, W25Q_CS_PIN)
#define CS_HIGH()  GPIO_SetBits(W25Q_CS_PORT, W25Q_CS_PIN)

/* SPI1 读写一个字节（轮询） */
static uint8_t spi_rw_byte(uint8_t byte)
{
    while (SPI_I2S_GetFlagStatus(SPI1, SPI_I2S_FLAG_TXE) == RESET);
    SPI_I2S_SendData(SPI1, byte);
    while (SPI_I2S_GetFlagStatus(SPI1, SPI_I2S_FLAG_RXNE) == RESET);
    return (uint8_t)SPI_I2S_ReceiveData(SPI1);
}

void w25q16_init(void)
{
    GPIO_InitTypeDef  gpio;
    SPI_InitTypeDef   spi;

    /* SPI1 + GPIOB 时钟 */
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_SPI1, ENABLE);
    RCC_AHB1PeriphClockCmd(RCC_AHB1Periph_GPIOB, ENABLE);

    /* SCK=PB3, MISO=PB4, MOSI=PB5（复用推挽） */
    GPIO_PinAFConfig(GPIOB, GPIO_PinSource3, GPIO_AF_SPI1);
    GPIO_PinAFConfig(GPIOB, GPIO_PinSource4, GPIO_AF_SPI1);
    GPIO_PinAFConfig(GPIOB, GPIO_PinSource5, GPIO_AF_SPI1);

    GPIO_StructInit(&gpio);
    gpio.GPIO_Mode  = GPIO_Mode_AF;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_Speed = GPIO_High_Speed;
    gpio.GPIO_PuPd  = GPIO_PuPd_NOPULL;
    gpio.GPIO_Pin   = GPIO_Pin_3 | GPIO_Pin_4 | GPIO_Pin_5;
    GPIO_Init(GPIOB, &gpio);

    /* CS=PB0（普通推挽输出） */
    GPIO_StructInit(&gpio);
    gpio.GPIO_Mode  = GPIO_Mode_OUT;
    gpio.GPIO_OType = GPIO_OType_PP;
    gpio.GPIO_Speed = GPIO_High_Speed;
    gpio.GPIO_PuPd  = GPIO_PuPd_NOPULL;
    gpio.GPIO_Pin   = W25Q_CS_PIN;
    GPIO_Init(W25Q_CS_PORT, &gpio);
    CS_HIGH();

    /* SPI1：主模式，模式0/3 都支持 W25Q16，这里用模式0 */
    SPI_StructInit(&spi);
    spi.SPI_Direction         = SPI_Direction_2Lines_FullDuplex;
    spi.SPI_Mode              = SPI_Mode_Master;
    spi.SPI_DataSize          = SPI_DataSize_8b;
    spi.SPI_CPOL              = SPI_CPOL_Low;
    spi.SPI_CPHA              = SPI_CPHA_1Edge;
    spi.SPI_NSS               = SPI_NSS_Soft;
    spi.SPI_BaudRatePrescaler = SPI_BaudRatePrescaler_4;   // APB2(84M)/4 = 21MHz
    spi.SPI_FirstBit          = SPI_FirstBit_MSB;
    SPI_Init(SPI1, &spi);
    SPI_Cmd(SPI1, ENABLE);
}

static void w25q16_write_enable(void)
{
    CS_LOW();
    spi_rw_byte(CMD_WRITE_ENABLE);
    CS_HIGH();
}

static void w25q16_wait_busy(void)
{
    CS_LOW();
    spi_rw_byte(CMD_READ_STATUS);
    while (spi_rw_byte(0xFF) & 0x01);   // 等待 BUSY 位清零
    CS_HIGH();
}

uint32_t w25q16_read_id(void)
{
    uint32_t id;
    CS_LOW();
    spi_rw_byte(CMD_READ_ID);
    id  = (uint32_t)spi_rw_byte(0xFF) << 16;   // Manufacturer(0xEF)
    id |= (uint32_t)spi_rw_byte(0xFF) << 8;    // MemoryType(0x40)
    id |= (uint32_t)spi_rw_byte(0xFF);         // Capacity(0x15)
    CS_HIGH();
    return id;
}

void w25q16_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    CS_LOW();
    spi_rw_byte(CMD_READ_DATA);
    spi_rw_byte((addr >> 16) & 0xFF);
    spi_rw_byte((addr >> 8)  & 0xFF);
    spi_rw_byte( addr        & 0xFF);
    for (uint32_t i = 0; i < len; i++)
    {
        buf[i] = spi_rw_byte(0xFF);
    }
    CS_HIGH();
}

void w25q16_chip_erase(void)
{
    w25q16_write_enable();
    CS_LOW();
    spi_rw_byte(CMD_CHIP_ERASE);
    CS_HIGH();
    w25q16_wait_busy();      // 整片擦除较慢，必须等待
}

/* 写一页（内部用），前提：该页已擦除，且不跨页 */
static void w25q16_write_page(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    w25q16_write_enable();
    CS_LOW();
    spi_rw_byte(CMD_PAGE_PROGRAM);
    spi_rw_byte((addr >> 16) & 0xFF);
    spi_rw_byte((addr >> 8)  & 0xFF);
    spi_rw_byte( addr        & 0xFF);
    for (uint32_t i = 0; i < len; i++)
    {
        spi_rw_byte(buf[i]);
    }
    CS_HIGH();
    w25q16_wait_busy();
}

/* 对外写接口：自动拆分成不超过页大小的块 */
void w25q16_write(uint32_t addr, const uint8_t *buf, uint32_t len)
{
    uint32_t page_remain;   // 当前页内还能写多少
    uint32_t chunk;

    while (len > 0)
    {
        page_remain = W25Q16_PAGE_SIZE - (addr % W25Q16_PAGE_SIZE);
        chunk = (len < page_remain) ? len : page_remain;

        w25q16_write_page(addr, buf, chunk);

        addr += chunk;
        buf  += chunk;
        len  -= chunk;
    }
}
