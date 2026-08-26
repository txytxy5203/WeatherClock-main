/**
 * CRC32 实现（逐位计算法，多项式 0xEDB88320 反射形式）
 *
 * 采用增量接口：crc32_update 分块累加，crc32_final 最后取反。
 * 逐位算法代码短、不可能填错；Bootloader 里 CRC 只算一次，速度够用。
 */
#include "crc32.h"

uint32_t crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
    {
        crc ^= buf[i];
        for (int bit = 0; bit < 8; bit++)
        {
            if (crc & 1u)
                crc = (crc >> 1) ^ 0xEDB88320u;
            else
                crc >>= 1;
        }
    }
    return crc;
}

uint32_t crc32_final(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFu;
}
