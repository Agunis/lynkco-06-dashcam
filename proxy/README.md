# 代理 EVS HAL（B3）— 构建与部署

## 目录

```
include/Backend.h        后端抽象（HIDL 连厂商 HAL / V4L2 自采）
src/StreamHub.*          一帧多发 + bufferId 引用计数（不拷贝）
src/ProxyCamera.*        每客户端一个 IEvsCamera；共享一个后端相机
src/ProxyEnumerator.*    对外注册为 default 的 EVS HAL
src/ProxyDisplay.*       IEvsDisplay 透传（360 的渲染完全交给厂商实现）
src/HidlBackend.cpp      连改名后的厂商 HAL
src/V4l2Backend.cpp      备用自采（占位）
src/main.cpp             入口
vendor-rename/           LD_PRELOAD shim：把厂商 HAL 注册名从 default 改成 evs_vendor
build.sh                 编译（只出 .o，链接在车上做）
```

## 构建（Mac，离线可做）

```bash
cd proxy && ./build.sh                    # 产出 obj/*.o
cd proxy/vendor-rename && ./build.sh      # 产出 build/libevsrename.so
```

要点：
- 头文件全部随仓库携带：`hidl/gen`（hidl-gen 生成）、`hidl/incs`（AOSP libhidl/libutils 头）
- **ABI 必须用平台命名空间 `std::__1`**：构建时通过 `-I hidl/ndk-abi1`
  覆盖 NDK 的 `__config_site`（NDK 默认 `__ndk1` 会与车机系统库符号对不上）

## 车上部署顺序（B3-b）

```bash
# 0) 备份（不可省）
adb shell "su -c 'cp /vendor/bin/hw/android.hardware.automotive.evs@1.0-service /data/local/tmp/evs_hal.bak'"
adb shell "md5sum /vendor/bin/hw/android.hardware.automotive.evs@1.0-service"

# 1) 推文件
adb push obj/... /data/local/tmp/            # 待链接后生成 evs_proxy
adb push build/libevsrename.so /data/local/tmp/

# 2) 停厂商 HAL（init 会拉起，需先停服务）
adb shell "su -c 'setprop ctl.stop vendor.evs-hal-mock'"
adb shell "su -c 'for p in \$(pgrep -x android.hardware.automotive.evs@1.0-service); do kill -9 \$p; done'"

# 3) 以改名方式启动厂商 HAL（第一次带 EVS_RENAME_LOG=1 确认它原本注册的名字）
adb shell "su -c 'LD_PRELOAD=/data/local/tmp/libevsrename.so EVS_RENAME_LOG=1 \
  EVS_RENAME_TO=evs_vendor /vendor/bin/hw/android.hardware.automotive.evs@1.0-service &'"

# 4) 启动代理（注册为 default）
adb shell "su -c '/data/local/tmp/evs_proxy --backend=hidl --vendor-instance=evs_vendor &'"

# 5) 验证
adb shell "lshal | grep -i evs"        # 应看到两个实例：default(代理) + evs_vendor(厂商)
adb shell "setprop ctl.stop evsapp; setprop ctl.start evsapp"
adb logcat -d | grep -E "evs_proxy|evsrename|StreamHub"
```

预期日志：
```
evsrename: vendor HAL registers as 'default'      ← 确认原名
evsrename: renamed 'default' -> 'evs_vendor'
HidlBackend: connected to vendor HAL instance 'evs_vendor'
StreamHub: client added, total=1                  ← 360
StreamHub: client added, total=2                  ← 记录仪
```
此时挂 R 挡 360 应正常显示，同时记录仪仍在写文件。

## 回滚（任何异常立即执行）

```bash
adb shell "su -c 'pkill -f evs_proxy'"
adb shell "su -c 'setprop ctl.stop vendor.evs-hal-mock'"
# 恢复 init 服务（init 会按原 rc 重新拉起原厂 HAL）
adb shell "su -c 'setprop ctl.start vendor.evs-hal-mock'"
adb shell "su -c 'setprop ctl.stop evsapp; setprop ctl.start evsapp'"
```
原厂二进制未被修改，回滚只是"停掉代理、让 init 拉起原服务"。

## 已知风险 / 未决点

1. **厂商 HAL 的实际注册名未知**：`EVS_RENAME_LOG=1` 第一次跑就能看到。
2. **代理的 getCameraInfo 目前返回简化描述**：360 可能依赖 vendorFlags/分辨率，需要按实测补。
3. **看门狗未实现**：客户端若长时间不 `doneWithFrame`，后端 buffer 会耗尽（先靠日志观察）。
4. **单相机假设**：`avm/apa/rvc` 若是三条独立流，需要改成"每个 id 一个后端相机"。
5. **代理崩溃 = 360 黑屏**：先用脚本手动启动，稳定后再考虑 init 托管。
