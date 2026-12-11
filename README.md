# 领克 06 EMP 四路行车记录仪（DHU615G）

在**领克 06 EMP 的车机（ECARX se1000 / Android 11）**上做的四路行车记录仪 + 转向补盲 + 手机看录像。
车机原厂的 360 全景相机只有一路 4 路拼接的 `1280×3200` NV12 全景帧，本项目在这条数据链上"搭便车"：

- **四路录制**：把全景帧拆成前/左/后/右四路，各自 H.264 硬编、写 fMP4 分段到 U 盘；
- **转向补盲**：打转向灯时把对应侧画面做透视矫正后推到悬浮窗 / 投屏；
- **手机看**：车机开热点，手机 App 连上看实时预览、选段导出。

> **免责声明**：这不是任何车厂/供应商的官方项目。改车机有风险（可能变砖、影响质保），
> 只在你自己拥有、且愿意承担后果的车上使用。本项目不含任何厂商私有代码或密钥。


## 界面

| 车机上的四路预览 | 转向补盲（右侧透视矫正） | 悬浮窗状态 |
|---|---|---|
| ![](docs/screenshots/blind-home.jpg) | ![](docs/screenshots/blind-rectified-right.jpg) | ![](docs/screenshots/overlay-lens.jpg) |

## 结构

| 目录 | 内容 |
|---|---|
| `proxy/` | EVS 代理引擎（`evs_proxy_standalone`）：从厂商 EVS HAL 取流，分发给厂商 360、录制、预览、补盲 |
| `recorder/` | 录制守护进程（`dashcamd`）：拆帧、硬编、fMP4 落盘、HTTP 状态/控制、导出合成 |
| `player/` | 手机端 App（`com.dashcam.viewer`）：预览、回放、选段导出、补盲窗口、状态栏插件 |
| `protocols/` | 补盲帧头协议（JSON 单一来源 + C++/Java 生成物） |
| `hidl/` | 生成好的 EVS HIDL C++ 绑定头（`hidl-gen` 输出，AOSP Apache-2.0） |
| `calib/` | 补盲透视矫正（LUT 生成、畸变标定脚本） |
| `tools/` | 构建与诊断小工具（编码器探针、协议生成、监控脚本） |
| `docs/` | 设计文档与踩坑记录 |

数据流：

```
厂商 EVS HAL ──(单路 1280×3200 全景帧)──> proxy 引擎 ─┬─> 厂商 360 渲染（原样转发）
                                                     ├─> dashcamd ─> 四路 H.264 ─> fMP4 分段 / U 盘
                                                     ├─> 手机预览（@dashcam_preview）
                                                     └─> 补盲（透视矫正后 @dashcam_blind）
```

## 编译

需要 **Android NDK r28**（aarch64）+ **Android SDK build-tools 36**：

```bash
# 1) 从车上拉厂商 stub 库（需要 root adb，仅用于链接）
./scripts/pull-carlibs.sh

# 2) 引擎 + 守护进程
./proxy/standalone/build.sh      # -> proxy/standalone/build/evs_proxy_standalone
./recorder/build.sh              # -> recorder/build/dashcamd

# 3) 手机 App（缺 media3 / guava / 高德 SDK 的 jar，见 docs/BUILD.md）
cd player && ./build.sh
```

## 部署

两个二进制要装到 `/vendor/bin/`，并用 init 服务拉起（见 `docs/BUILD.md` 与 `release/` 说明）。
App 里的「一键启用」做的就是这件事（`player/src/.../Installer.java`）。

## 兼容性

只验证过 **领克 06 EMP / DHU615G / Android 11 (RQ3A.210905.001)**。
其它车型（极氪、其它 ECARX 车机）的 EVS HAL 接口、VHAL 属性 ID、OMX 组件名都可能不同，
代码里这些常量集中在 `recorder/dashcamd.cpp`、`proxy/src/` 和 `docs/`。

## 已知问题

- 导出（区间选段 → 导入手机）目前只认旧版 `.h264` 分段，fMP4 分段会报「找不到录像」（待修）；
- 车机"锁车后仍带电"时，四路录制会让整机无法进入深度休眠 —— 已加「停车录制」选项（默认关闭）。

## License

Apache-2.0，见 `LICENSE`；第三方组件见 `NOTICE`。
