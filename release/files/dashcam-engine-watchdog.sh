#!/system/bin/sh
# 引擎看门狗：引擎没起来/挂了 -> 回退到厂商 HAL（保证 360 永远有画面）
while true; do
    sleep 5
    if [ -z "$(pidof evs_proxy_standalone)" ]; then
        log -t dashcamwd "engine not running, fallback to vendor HAL"
        setprop ctl.stop vendor.dashcam-engine
        setprop ctl.start vendor.evs-hal-mock
        exit 0
    fi
done
