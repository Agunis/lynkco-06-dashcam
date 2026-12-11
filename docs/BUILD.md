# 编译与部署

## 环境

| 组件 | 版本 | 说明 |
|---|---|---|
| Android NDK | r28（28.2.13676358） | `aarch64-linux-android30-clang++` |
| Android SDK | build-tools 36 / platform 36 | App 编译与签名 |
| JDK | 17 | App 的 javac / d8 |
| Python | 3.10+ | `tools/gen-blind-proto.py`、`calib/` |

脚本默认从 `$HOME/toolchain/android-sdk` 找 SDK/NDK，可用环境变量覆盖：

```bash
export NDK=/path/to/ndk          # recorder/proxy 构建
export SDK=/path/to/android-sdk  # player 构建
```

## 1. 拉厂商 stub 库

录制进程和引擎链接 HIDL/VHAL 库，这些库在车机上，不在 SDK 里：

```bash
./scripts/pull-carlibs.sh   # 需要 root adb，产物在 ~/.carlibs
export CARLIBS=~/.carlibs
```

如果只是**检查能否编译**，`recorder/build.sh` 支持 `FSTUB=1` 用假 stub 链接（不能跑）。

## 2. 引擎（EVS 代理）

```bash
./proxy/standalone/build.sh
# -> proxy/standalone/build/evs_proxy_standalone
```

## 3. 录制守护进程

```bash
./recorder/build.sh
# -> recorder/build/dashcamd   （aarch64, PIE）
```

`DASHCAM_VER` 在 `recorder/build.sh` 里，只用于排障显示（`/status` 的 `ver=`）。

## 4. 手机 App

```bash
cd player
export DASHCAM_KS=~/my.keystore DASHCAM_KS_PASS=... DASHCAM_KEY_PASS=...
# 需要以下 jar 放在 player/libs/（仓库不分发）：
#   media3-common.jar media3-exoplayer.jar media3-extractor.jar guava.jar
#   amap3dmap-*.jar   （高德地图 SDK，仅地图相关的页面需要）
./build.sh
```

- 没有平台证书时用 `keys/platform.{pk8,x509.pem}`（AOSP 平台签名，能拿 `WRITE_SECURE_SETTINGS`、
  `TETHER_PRIVILEGED` 这类 signature 级权限）；否则退化成普通签名，个别系统开关会报缺权限。
- **仓库不带任何签名密钥**。

## 5. 部署到车机

```bash
adb root && adb remount
adb push proxy/standalone/build/evs_proxy_standalone /vendor/bin/
adb push recorder/build/dashcamd /vendor/bin/
# init 服务定义见 docs/BUILD.md 附带的 rc（evs-engine.rc / dashcamd.rc）
adb shell setprop ctl.restart vendor.dashcam-engine
adb shell setprop ctl.restart dashcamd
```

App 侧的「一键启用」等价于上面的操作 + 安装组件（`player/src/com/dashcam/viewer/Installer.java`）。

## 调试入口

- `curl 127.0.0.1:8765/status`：58 个字段的状态（见 `docs/status-contract.md`）
- `curl "127.0.0.1:8765/ctl?cmd=pause&k=<token>"`：控制命令（token 在 `/status` 里）
- `tools/codectell.cpp`：打印 `AMediaCodec` 实际拿到的是硬编还是软编
- `tools/monitor_run.py`：轮询 `/status` 记录曲线
