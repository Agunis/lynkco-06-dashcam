// sysprobe.h — 读系统事实（/proc、/sys）的唯一入口
//
// 为什么：这些读取以前散在 dashcamd.cpp 各处 fopen（`/proc/self/stat`、`/proc/stat`、
// `/proc/self/task/*`、`/sys/class/backlight/*`），导致"CPU 统计""屏幕状态"这类纯逻辑
// 在宿主机上没法测（没有 /proc/<车机的>/… 也没法造）。收到这里之后，模块只负责**读**，
// 判定逻辑留在调用方；测试可以给这个模块塞一个假实现。
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace sysprobe {

// /proc/<pid>/stat 的 utime+stime（单位：tick）。comm 传 nullptr 表示不关心进程名。
// 注意 state 字段是字母，解析时不能当数字跳过（历史 bug：遥测全 0）。
bool readProcTicks(const std::string& path, unsigned long long& ut, unsigned long long& st,
                   char* comm, size_t commLen);

// /proc/stat 第一行的累计值：busy = 全部 - idle - iowait；all = 全部字段之和
bool readCpuTotals(unsigned long long& busy, unsigned long long& all);

// 本进程每个线程的累计 tick（tid、comm、ticks）
struct ThreadTicks {
    int tid;
    std::string name;
    unsigned long long ticks;
};
std::vector<ThreadTicks> readThreadTicks();

// 真实屏幕状态：1 亮 / 0 灭 / -1 读不到（不依赖 App 是否活着）
int screenOn();

}  // namespace sysprobe
