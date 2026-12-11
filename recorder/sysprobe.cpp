#include "sysprobe.h"

#include <dirent.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace sysprobe {

bool readProcTicks(const std::string& path, unsigned long long& ut, unsigned long long& st,
                   char* comm, size_t commLen) {
    FILE* f = fopen(path.c_str(), "r");
    if (f == nullptr) return false;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    char* rp = strchr(buf, '(');
    char* lp = strrchr(buf, ')');
    if (rp == nullptr || lp == nullptr || lp <= rp) return false;
    if (comm != nullptr && commLen > 0) {
        size_t L = (size_t)(lp - rp - 1);
        if (L >= commLen) L = commLen - 1;
        memcpy(comm, rp + 1, L);
        comm[L] = 0;
    }
    // ')' 之后：state（字母）ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
    const char* p = lp + 2;
    while (*p == ' ') p++;
    if (*p == 0) return false;
    p++;                                   // state
    while (*p == ' ') p++;
    for (int i = 0; i < 10; i++) {         // ppid … cmajflt
        char* end = nullptr;
        strtoull(p, &end, 10);
        if (end == nullptr || end == p) return false;
        p = end;
        while (*p == ' ') p++;
    }
    char* end = nullptr;
    ut = strtoull(p, &end, 10);
    if (end == nullptr || end == p) return false;
    p = end;
    while (*p == ' ') p++;
    st = strtoull(p, &end, 10);
    return end != nullptr && end != p;
}

bool readCpuTotals(unsigned long long& busy, unsigned long long& all) {
    FILE* f = fopen("/proc/stat", "r");
    if (f == nullptr) return false;
    unsigned long long v[8] = {0};
    const int got = fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                           &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    fclose(f);
    if (got < 4) return false;
    all = 0;
    for (int i = 0; i < 8; i++) all += v[i];
    // idle=v[3]，iowait=v[4]：这两个不算忙
    busy = all - v[3] - v[4];
    return true;
}

std::vector<ThreadTicks> readThreadTicks() {
    std::vector<ThreadTicks> out;
    DIR* d = opendir("/proc/self/task");
    if (d == nullptr) return out;
    struct dirent* de;
    while ((de = readdir(d)) != nullptr) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        const int tid = atoi(de->d_name);
        char path[96];
        char comm[32] = {0};
        unsigned long long ut = 0, st = 0;
        snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
        if (!readProcTicks(path, ut, st, comm, sizeof(comm))) continue;
        out.push_back({tid, comm, ut + st});
    }
    closedir(d);
    return out;
}

int screenOn() {
    static const char* kDirs[] = {"/sys/class/backlight", "/sys/class/leds/lcd-backlight"};
    for (const char* base : kDirs) {
        DIR* d = opendir(base);
        if (d == nullptr) continue;
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            if (e->d_name[0] == '.') continue;
            const std::string p = std::string(base) + "/" + e->d_name + "/brightness";
            FILE* f = fopen(p.c_str(), "r");
            if (f == nullptr) continue;
            int b = -1;
            const bool ok = fscanf(f, "%d", &b) == 1;
            fclose(f);
            if (ok && b >= 0) {
                closedir(d);
                return b > 0 ? 1 : 0;
            }
        }
        closedir(d);
    }
    return -1;
}

}  // namespace sysprobe
