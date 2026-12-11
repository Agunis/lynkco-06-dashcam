---
name: 问题反馈
about: 录制/预览/补盲异常、卡顿、崩溃
labels: bug
---

**车型 / 车机版本**
- 车型：<!-- 领克 06 EMP / 其它 -->
- 车机：<!-- DHU615G / Android 11 -->
- 我们的版本：<!-- App 设置页或 /status 的 versionName；daemon 是 ver= -->

**现象**
<!-- 一句话说清楚：比如"录 40 分钟后 App 提示失败，但画面还在录" -->

**车上状态**（能跑 adb 的话，这几条最有用）

```
adb shell curl -s 127.0.0.1:8765/status | grep -E "^(ver|rec|fps|cam|enc|syscpu|diskfree)="
adb shell dumpsys power | grep -E "mWakefulness=|mLastSleepTime="
adb shell tail -30 /data/local/tmp/dashcamd.log
```

**最近做了什么改动**（改过设置、换过 U 盘、重启过车机…）
