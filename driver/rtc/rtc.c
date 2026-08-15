/*
    RTC（Real-Time Clock，实时时钟）  不是stm32的自带的
*/
#include <string.h>
#include "stm32f4xx.h"
#include "rtc.h"

void rtc_init(void)
{
    RTC_InitTypeDef RTC_InitStruct;
    RTC_StructInit(&RTC_InitStruct);
    RTC_Init(&RTC_InitStruct);
    
    RCC_RTCCLKCmd(ENABLE);      // 使能 RTC 时钟
    RTC_WaitForSynchro();       // 等 RTC 和 APB 总线同步，防止读到乱值
}

// 设置 RTC 时间   把时间写进 RTC
static void _rtc_set_time_once(const rtc_date_time_t *date_time)
{
    RTC_DateTypeDef date;
    RTC_TimeTypeDef time;
    
    RTC_DateStructInit(&date);
    RTC_TimeStructInit(&time);
    
    date.RTC_Year = date_time->year - 2000;
    date.RTC_Month = date_time->month;
    date.RTC_Date = date_time->day;
    date.RTC_WeekDay = date_time->weekday;
    time.RTC_Hours = date_time->hour;
    time.RTC_Minutes = date_time->minute;
    time.RTC_Seconds = date_time->second;
    
    RTC_SetDate(RTC_Format_BIN, &date);
    RTC_SetTime(RTC_Format_BIN, &time);
    
}

// 获取 RTC 时间    把 RTC 里的时间读出来
static void _rtc_get_time_once(rtc_date_time_t *date_time)
{
    RTC_DateTypeDef date;
    RTC_TimeTypeDef time;
    
    RTC_DateStructInit(&date);
    RTC_TimeStructInit(&time);
    
    RTC_GetDate(RTC_Format_BIN, &date);
    RTC_GetTime(RTC_Format_BIN, &time);
    
    date_time->year = 2000 + date.RTC_Year;
    date_time->month = date.RTC_Month;
    date_time->day = date.RTC_Date;
    date_time->weekday = date.RTC_WeekDay;
    date_time->hour = time.RTC_Hours;
    date_time->minute = time.RTC_Minutes;
    date_time->second = time.RTC_Seconds;
}

// get 和 set RTC 时间的函数，保证时间设置和读取的原子性
void rtc_set_time(const rtc_date_time_t *date_time)
{
    // 为什么写了一遍还读回来检查？RTC 有个规则：
    // 写寄存器时，如果正好跨越了秒边界，可能写入失败或错乱
    // 所以"写完 → 读回 → 对比 → 不对就重来"——保证写准了。

    rtc_date_time_t rtime;
    do {
        _rtc_set_time_once(date_time);
        _rtc_get_time_once(&rtime);             // 写完后立刻读回来
    } while (date_time->second != rtime.second);
}

void rtc_get_time(rtc_date_time_t *date_time)
{
    rtc_date_time_t time1, time2;
    do {
        _rtc_get_time_once(&time1);
        _rtc_get_time_once(&time2);             // 连续读两次
    } while (memcmp(&time1, &time2, sizeof(rtc_date_time_t)) != 0);     // 两次一致才返回
    
    memcpy(date_time, &time1, sizeof(rtc_date_time_t));
}
