/**
 * @file cos_calendar.h
 * @brief Calendar - native C app (two-week grid, festival lookup)
 *
 * 除 App 入口外，还导出一个面向系统其它模块（如表盘）的节日查询 API：
 * 惰性加载 /sdcard/calendar/festival.json 后，可按公历日期查询当天节日名称。
 */
#ifndef COS_CALENDAR_H
#define COS_CALENDAR_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdbool.h>
#include <stddef.h>

void cos_calendar_enter(void);

/**
 * @brief 按公历日期查询当天节日名称（惰性加载 festival.json）
 *
 * 首次调用会从 /sdcard/calendar/festival.json 加载节日表并缓存在模块内，
 * 之后每次查询只做纯计算（无 IO）。文件不存在 / 解析失败 / 无匹配时返回
 * 空字符串。
 *
 * @param year  公历年（1900..2100）
 * @param month 公历月（1..12）
 * @param day   公历日（1..31）
 * @param out   输出缓冲，多个节日以 " | " 连接
 * @param out_sz 输出缓冲大小（含结尾 '\0'）
 * @return true 表示该日期有节日（out 非空）；false 表示无节日或数据不可用
 */
bool cos_calendar_festival_name(int year, int month, int day, char *out, size_t out_sz);

#ifdef __cplusplus
}
#endif

#endif /* COS_CALENDAR_H */
