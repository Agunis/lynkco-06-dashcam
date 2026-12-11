#!/usr/bin/env python3
"""抓开机期间 launcher 主线程卡在什么地方：重启后在黑屏窗口给 launcher 发 SIGQUIT，
解析 logcat 里的 "----- pid N at ..." 线程堆栈。

用法： python3 tools/boot_stall_capture.py <车机IP:5555>
"""
import os
import re
import subprocess
import sys
import time

dev = sys.argv[1] if len(sys.argv) > 1 else ""
if not dev:
    print("用法: python3 tools/boot_stall_capture.py <IP:5555>")
    sys.exit(1)

out = f"tools/stall_{time.strftime('%Y%m%d_%H%M%S')}"
os.makedirs(out, exist_ok=True)


def sh(cmd, timeout=120):
    try:
        return subprocess.run(cmd, shell=True, capture_output=True, text=True,
                              errors="ignore", timeout=timeout).stdout
    except subprocess.TimeoutExpired:
        return ""


print(f"重启 {dev} ...")
sh(f"adb -s {dev} reboot")
time.sleep(6)

# 等 adb 回来
for _ in range(40):
    sh(f"adb connect {dev}")
    if re.search(rf"{re.escape(dev)}\s+device", sh("adb devices")):
        break
    time.sleep(2)
print("adb 已连接，开始抓栈")

deadline = time.time() + 90
shots = 0
while time.time() < deadline:
    pid = sh(f"adb -s {dev} shell 'pidof com.flyme.auto.launcher'").strip()
    if pid:
        sh(f"adb -s {dev} shell 'su 0 kill -3 {pid}'")
        shots += 1
        print(f"  +{int(time.time() - (deadline - 90))}s kill -3 {pid}")
        if shots >= 4:
            break
    time.sleep(5)

time.sleep(5)
lc = sh(f"adb -s {dev} shell 'logcat -d -v threadtime 2>/dev/null'", timeout=300)
open(f"{out}/logcat.txt", "w", encoding="utf-8").write(lc)

# 抽 launcher 的 trace 块
blocks = re.split(r"----- pid (\d+) at .*? -----", lc)
report = []
for i in range(1, len(blocks), 2):
    pid = blocks[i]
    body = blocks[i + 1] if i + 1 < len(blocks) else ""
    if "com.flyme.auto.launcher" not in body[:400]:
        continue
    m = re.search(r'"main" prio=\d+ tid=(\d+).*?\n(.*?)(?=\n\n)', body, re.S)
    if not m:
        continue
    report.append(f"===== launcher pid {pid} main thread =====\n{m.group(2)}\n")

text = "\n".join(report) if report else "没抓到 launcher 的 main 栈（可能已经画完第一帧）"
open(f"{out}/main_stacks.txt", "w", encoding="utf-8").write(text)
print(text[:4000])
print(f"\n产物：{out}/")
