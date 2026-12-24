// Included before everything else when QuickJS is compiled for the Wii.
#pragma once
#define __DJGPP 1 // a system without threads, for QuickJS
#include <sys/time.h>
#include <time.h>
int hi_gettimeofday(struct timeval *t, void *zone);
struct tm *hi_localtime_r(const time_t *t, struct tm *o);
#define gettimeofday hi_gettimeofday
#define localtime_r hi_localtime_r
