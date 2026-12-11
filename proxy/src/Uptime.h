// 开机至今的秒数（CLOCK_BOOTTIME），日志里带 [t=..s] 方便排启动期的时序问题
#pragma once
#include <cstdint>
#include <ctime>

static inline int64_t bootSec() {
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return (int64_t)ts.tv_sec;
}

// 代理进程启动至今的秒数（第一次调用时记起点）
static inline int64_t proxyUptimeSec() {
    static int64_t start = bootSec();
    return bootSec() - start;
}
