#!/usr/bin/env python3
"""实车运行监控：每 5 秒读一次 daemon /status，记录并标出异常。

用法： python3 tools/monitor_run.py <设备IP:5555> [分钟]
输出： 每秒一行到 tools/run_<时间戳>.log，结束时打印汇总
"""
import json
import subprocess
import sys
import time
import urllib.request

dev = sys.argv[1] if len(sys.argv) > 1 else "192.168.1.100:5555"
minutes = float(sys.argv[2]) if len(sys.argv) > 2 else 10
local_port = 18846

def sh(cmd, timeout=15):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=timeout).stdout

sh(f"adb disconnect {dev}")
out = sh(f"adb connect {dev}")
print(out.strip())
time.sleep(2)
sh(f"adb -s {dev} forward --remove tcp:{local_port}")
sh(f"adb -s {dev} forward tcp:{local_port} tcp:8765")

def status():
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{local_port}/status", timeout=5) as r:
            txt = r.read().decode("utf-8", "ignore")
        return dict(l.split("=", 1) for l in txt.splitlines() if "=" in l)
    except Exception as e:
        return {"_err": str(e)}

log_path = f"tools/run_{time.strftime('%Y%m%d_%H%M%S')}.log"
issues = []
last_seg, last_seg_t, last_pid, last_v360 = None, time.time(), None, None
samples = 0
t_end = time.time() + minutes * 60
print(f"监控 {minutes} 分钟 -> {log_path}")
with open(log_path, "w", encoding="utf-8") as f:
    while time.time() < t_end:
        s = status()
        samples += 1
        line = " ".join(f"{k}={s.get(k)}" for k in
                        ("ver", "rec", "fps", "cam", "seg", "writefail", "selfheal", "v360"))
        f.write(line + "\n")
        f.flush()
        print(line)
        if "_err" in s:
            issues.append(f"{time.strftime('%H:%M:%S')} 读不到状态: {s['_err']}")
        else:
            try:
                if float(s.get("fps", 999)) < 10:
                    issues.append(f"{time.strftime('%H:%M:%S')} fps 掉到 {s.get('fps')}")
            except ValueError:
                pass
            if s.get("cam") not in (None, "ok"):
                issues.append(f"{time.strftime('%H:%M:%S')} 相机状态 {s.get('cam')}")
            if s.get("writefail") not in (None, "0"):
                issues.append(f"{time.strftime('%H:%M:%S')} writefail={s.get('writefail')}")
            seg = s.get("seg")
            if seg and seg != last_seg:
                last_seg, last_seg_t = seg, time.time()
            elif seg and time.time() - last_seg_t > 90:
                issues.append(f"{time.strftime('%H:%M:%S')} 分段 {seg} 超过 90 秒没换")
                last_seg_t = time.time()
            pid = sh(f"adb -s {dev} shell pidof dashcamd").strip()
            if pid and last_pid and pid != last_pid:
                issues.append(f"{time.strftime('%H:%M:%S')} dashcamd 重启过 {last_pid}->{pid}")
            if pid:
                last_pid = pid
            v = s.get("v360")
            if last_v360 is not None and v != last_v360:
                issues.append(f"{time.strftime('%H:%M:%S')} 厂商客户端 v360 {last_v360}->{v}")
            last_v360 = v
        time.sleep(5)

print("\n===== 汇总 =====")
print(f"样本 {samples} 个")
if issues:
    print(f"发现 {len(issues)} 个异常：")
    for i in issues[:40]:
        print("  -", i)
else:
    print("没有发现异常")
