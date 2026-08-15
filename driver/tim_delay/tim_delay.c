/*
    tim_delay 用 __TIM6 定时器 + 中断 做一个精确到us的延时工具
    TIM是一个硬件外设
    为什么要有"独立运行的硬件秒表"？
    因为CPU 太忙了不能老帮你看时间。
*/

#include <stdint.h>
#include <string.h>
#include "stm32f4xx.h"
#include "tim_delay.h"

// 单位是us
static volatile uint64_t tim_tick_count;
static tim_periodic_callback_t periodic_callback;



void tim_delay_init(void)
{
    RCC_ClocksTypeDef RCC_ClocksStruct;
    RCC_GetClocksFreq(&RCC_ClocksStruct);       // 获取时钟频率
    // = 42 MHz ÷ 1000 ÷ 1000 × 2 = 84 MHz
    uint32_t apb1_tim_freq_mhz = RCC_ClocksStruct.PCLK1_Frequency / 1000 / 1000 * 2;     
    
    TIM_TimeBaseInitTypeDef TIM_TimeBaseStructure;
    TIM_TimeBaseStructInit(&TIM_TimeBaseStructure);
    TIM_TimeBaseStructure.TIM_Prescaler = apb1_tim_freq_mhz - 1;
    TIM_TimeBaseStructure.TIM_Period = 999;         // 数到 999 归零
    TIM_TimeBaseStructure.TIM_ClockDivision = TIM_CKD_DIV1;
    TIM_TimeBaseStructure.TIM_CounterMode = TIM_CounterMode_Up;
    TIM_TimeBaseInit(TIM6, &TIM_TimeBaseStructure);
    TIM_ITConfig(TIM6, TIM_IT_Update, ENABLE);  // 允许 TIM6 溢出时发中断
    TIM_Cmd(TIM6, ENABLE);                      // 启动秒表

    // 计数从 0 → 1 → 2 → ... → 999 → 溢出（触发一次中断）
    // 共 1000 个滴答 × 1μs = 1000μs = 1ms
    // 所以：TIM6 每 1ms 溢出一回，触发一次中断

    // 配置 TIM6 中断优先级
    NVIC_InitTypeDef NVIC_InitStructure;
    NVIC_InitStructure.NVIC_IRQChannel = TIM6_DAC_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 5;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority = 0;
    NVIC_InitStructure.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&NVIC_InitStructure);
}

uint64_t tim_now(void)
{
    uint64_t now, last_count;
    do {
        last_count = tim_tick_count;
        // 因为中断每 1ms 才跳一次，那两次中断之间的"零点几毫秒"就丢失了
        // 于是把 TIM6 计数器当前值（0~999μs）也加进去，__精度从 1ms 提升到 1μs__
        now = tim_tick_count + TIM_GetCounter(TIM6);    
    } while (last_count != tim_tick_count);
    return now;
}

uint64_t tim_get_us(void)
{
    return tim_now();
}

uint64_t cpu_get_ms(void)
{
    return tim_now() / 1000;
}

void tim_delay_us(uint32_t us)
{
    uint64_t now = tim_now();
    while (tim_now() - now < (uint64_t)us);
}

void tim_delay_ms(uint32_t ms)
{
    uint64_t now = tim_now();
    while (tim_now() - now < (uint64_t)ms * 1000);  // ms 转 us
}

void tim_register_periodic_callback(tim_periodic_callback_t callback)
{
    periodic_callback = callback;
}

void TIM6_DAC_IRQHandler(void)
{
    if (TIM_GetITStatus(TIM6, TIM_IT_Update) != RESET)  // 检查 TIM6 溢出中断标志
    {
        TIM_ClearITPendingBit(TIM6, TIM_IT_Update);     // 清除 TIM6 溢出中断标志
        tim_tick_count += 1000;                         // 每次溢出 1000 个滴答 = 1ms
        if (periodic_callback)
            periodic_callback();
    }
}
