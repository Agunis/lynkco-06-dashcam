#!/usr/bin/env python3
"""开机全链路分析：把"从内核启动到桌面首帧"整段日志拉下来做成时间线。

用法： python3 tools/boot_analysis.py <车机IP:5555>
产物： tools/boot_<时间戳>/ 目录
        - logcat_all.txt   全 buffer
        - dmesg.txt        内核日志（需要 root）
        - report.txt       分析报告
"""
import os
import re
import subprocess
import sys
import time

dev = sys.argv[1] if len(sys.argv) > 1 else ""
if not dev:
    print("用法: python3 tools/boot_analysis.py <IP:5555>")
    sys.exit(1)

out = f"tools/boot_{time.strftime('%Y%m%d_%H%M%S')}"
os.makedirs(out, exist_ok=True)


def sh(cmd, timeout=180):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True,
                          errors="ignore", timeout=timeout).stdout


print(f"连接 {dev} ...")
sh(f"adb disconnect {dev}")
print(sh(f"adb connect {dev}").strip())
time.sleep(2)
if "device" not in sh("adb devices"):
    print("连不上，先确认车机热点和 IP")
    sys.exit(1)

print("拉 logcat（全 buffer）...")
lc = sh(f"adb -s {dev} shell 'logcat -d -b all -v threadtime 2>/dev/null'", timeout=300)
open(f"{out}/logcat_all.txt", "w", encoding="utf-8").write(lc)
print(f"  {len(lc)/1048576:.1f} MB")

print("拉 dmesg ...")
dm = sh(f"adb -s {dev} shell 'su 0 dmesg 2>/dev/null'", timeout=180)
open(f"{out}/dmesg.txt", "w", encoding="utf-8").write(dm)

rep = []
rep.append("===== 开机全链路分析 =====\n")

# 1) 内核启动点
kl = next((l for l in dm.splitlines() if "[    0." in l or "Booting Linux" in l), "")
rep.append(f"内核首行: {kl[:120]}\n")

# 2) boot_progress
prog = {}
for l in lc.splitlines():
    m = re.search(r"boot_progress_(\w+):\s*(\d+)", l)
    if m:
        prog[m.group(1)] = int(m.group(2)) / 1000.0
if prog:
    rep.append("\n-- Android 启动阶段（秒）--\n")
    for k in ("start", "preload_start", "preload_end", "system_run", "pms_ready",
              "ams_ready", "enable_screen"):
        if k in prog:
            rep.append(f"  {k:14s} {prog[k]:6.2f}\n")
    if "wm_boot_animation_done" in prog:
        rep.append(f"  {'bootanim_done':14s} {prog['wm_boot_animation_done']:6.2f}\n")

# 3) 首帧 / 桌面
disp = [l for l in lc.splitlines() if "Displayed com." in l][:6]
if disp:
    rep.append("\n-- 最先显示的界面 --\n")
    for l in disp:
        rep.append("  " + l.strip()[-110:] + "\n")

# 4) 窗口焦点变化（前 6 次）
focus = [l for l in lc.splitlines() if "mCurrentFocus" in l][:6]
if focus:
    rep.append("\n-- 焦点窗口 --\n")
    for l in focus:
        rep.append("  " + l.strip()[-110:] + "\n")

# 5) 启动风暴：enable_screen 之后 Start proc 的数量
if "enable_screen" in prog:
    t0 = prog["enable_screen"]
    starts = []
    for l in lc.splitlines():
        if "Start proc" in l:
            ts = re.search(r"(\d\d):(\d\d):(\d\d)\.(\d\d\d)", l)
            if not ts:
                continue
            sec = int(ts.group(1)) * 3600 + int(ts.group(2)) * 60 + int(ts.group(3))
            starts.append((sec, l))
    if starts:
        base = starts[0][0]
        # 粗略：统计开机后 60 秒内每 10 秒启动的进程数
        buckets = {}
        for sec, _ in starts:
            b = (sec - base) // 10
            if 0 <= b <= 6:
                buckets[b] = buckets.get(b, 0) + 1
        rep.append("\n-- 每 10 秒新起进程数（从首个 Start proc 起）--\n")
        for b in sorted(buckets):
            rep.append(f"  {b*10:3d}~{b*10+10:3d}s : {buckets[b]:3d} 个\n")
        rep.append(f"  合计 {len(starts)} 个进程\n")
        rep.append("  前 20 个:\n")
        for _, l in starts[:20]:
            m = re.search(r"Start proc \d+:([\w\.]+)", l)
            if m:
                rep.append(f"    {m.group(1)}\n")

# 6) 长时间操作 / ANR / 卡顿
slow = [l for l in lc.splitlines()
        if any(k in l for k in ("Slow operation", "Long monitor contention", "ANR in",
                                "Input dispatching timed out", "Watchdog"))]
rep.append(f"\n-- 卡顿/异常关键字：{len(slow)} 条 --\n")
for l in slow[:15]:
    rep.append("  " + l.strip()[-110:] + "\n")

# 7) dmesg 里的显示/背光/面板事件
dm_show = [l for l in dm.splitlines()
           if re.search(r"backlight|panel|dsi|display|logo|splash", l, re.I)][:12]
if dm_show:
    rep.append("\n-- 内核显示相关（背光/面板/logo）--\n")
    for l in dm_show:
        rep.append("  " + l.strip()[-120:] + "\n")

# 8) 我们自己的开机日志
ours = [l for l in lc.splitlines()
        if "dashcamd:" in l or "evs_proxy_standalone" in l or "DashCamBoot" in l
        or "DashCamCore" in l]
rep.append(f"\n-- 我们的组件（{len(ours)} 条，前 25）--\n")
for l in ours[:25]:
    rep.append("  " + l.strip()[-110:] + "\n")

report = "".join(rep)
open(f"{out}/report.txt", "w", encoding="utf-8").write(report)
print(report)
print(f"\n产物目录：{out}/")
