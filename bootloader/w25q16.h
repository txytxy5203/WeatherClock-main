/**
 * W25Q16 SPI Flash 驱动（阶段B 用于固件暂存）
 *
 * 引脚：SPI1
 *   SCK  = PB3
 *   MISO = PB4
 *   MOSI = PB5
 *   CS   = PB0（软件控制）
 *
 * 关键知识点：W25Q16 是 16Mbit(2MB) SPI NOR Flash，
 * 写入前必须先擦除（把对应区域全置 0xFF），页大小 256 字节。
 */
#ifndef __W25Q16_H__
#define __W25Q16_H__

#include <stdint.h>

#define W25Q16_PAGE_SIZE    256u        // 页大小
#define W25Q16_SECTOR_SIZE  4096u       // 扇区（4KB）
#define W25Q16_TOTAL_SIZE   0x200000u   // 2MB

void     w25q16_init(void);
uint32_t w25q16_read_id(void);                     // 读 JEDEC ID（应为 0xEF4015）
void     w25q16_read(uint32_t addr, uint8_t *buf, uint32_t len);
void     w25q16_chip_erase(void);                  // 整片擦除
void     w25q16_write(uint32_t addr, const uint8_t *buf, uint32_t len);  // 自动处理跨页

#endif /* __W25Q16_H__ */
