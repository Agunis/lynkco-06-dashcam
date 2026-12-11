#!/system/bin/sh
# 实验：开机 25 秒杀掉 bootanimation（真正的进程名），看 logo 层是否立刻消失
OUT=/data/local/tmp/navitest.txt
: > $OUT
sleep 25
P=$(pidof bootanimation)
echo "bootanimation pid=$P" >> $OUT
[ -n "$P" ] && kill -9 $P
sleep 3
screencap -p /data/local/tmp/k28.png 2>/dev/null
dumpsys SurfaceFlinger --list 2>/dev/null | grep -c BootAnimation >> $OUT
dumpsys window 2>/dev/null | grep mCurrentFocus >> $OUT
sleep 8
screencap -p /data/local/tmp/k36.png 2>/dev/null
