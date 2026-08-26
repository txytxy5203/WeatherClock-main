/**
 * CRC32 校验（增量更新接口，支持分块累加）
 *
 * 阶段B 的固件有几百 KB，无法一次性读入内存，
 * 所以 CRC 采用"增量更新"方式：分块喂数据，逐步累加。
 *
 * 用法：
 *   crc = CRC32_INIT;
 *   crc = crc32_update(crc, chunk1, len1);
 *   crc = crc32_update(crc, chunk2, len2);
 *   ...
 *   result = crc32_final(crc);
 *
 * 校验标准：CRC-32（IEEE 802.3），初始 0xFFFFFFFF，结果异或 0xFFFFFFFF。
 */
#ifndef __CRC32_H__
#define __CRC32_H__

#include <stdint.h>

#define CRC32_INIT  0xFFFFFFFFu

uint32_t crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len);
uint32_t crc32_final(uint32_t crc);

#endif /* __CRC32_H__ */
