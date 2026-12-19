// BrainixKernel — rtc.h
#ifndef BRAINIX_RTC_H
#define BRAINIX_RTC_H

#include <stdint.h>

// Seconds since the Unix epoch from the PL031 data register.
uint64_t rtc_epoch_seconds(void);

// Заполняет дату и время (Unix epoch + сдвиг в часах).
void rtc_get(int tz_offset_hours,
             int *y, int *mo, int *d,
             int *h, int *mi, int *s);

// Форматирует "HH:MM" (UTC+3).
void rtc_format_hm_utc3(char *buf, int max);

// Форматирует "DD/MM HH:MM" (UTC+3).
void rtc_format_full_utc3(char *buf, int max);

// Форматирует "HH:MM — Wed, Dec 16, 2026" (UTC+3) для верхней панели.
void rtc_format_bar_utc3(char *buf, int max);

#endif