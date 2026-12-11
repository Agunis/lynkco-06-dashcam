# 补盲畸变矫正 — 标定数据与重投影工具

> 2026-11-17。目标：把 1280×800 鱼眼帧重投影成"后视镜观感"的针孔视图，
> 用在转向补盲窗（`dashcamd` 的 `dashcam_blind` socket）。

## 1. 原厂标定在哪

车机上现成有整套 AVM 标定，**不需要自己标**：

```
/persist/calibration/navi/evs/evsrenderengine/avm/cal/
├── SViewCamLens.txt          四路鱼眼内参（Kannala-Brandt）
├── SViewTune_calib.camera    四路外参 / 虚拟相机位姿
├── avm.conf                  {"car_color":6}
├── data/calibrate_point.txt  标定点（本车只有 1 字节，空）
└── Shader*.shaderCache       Mali 编译好的 shader 缓存（二进制，非 GLSL）
```

`luts/` 和 `debug/` 是空的——LUT 由 `evsrenderengine` 运行时现算，没有落盘。

导出：`adb pull /persist/calibration/navi/evs/evsrenderengine/avm/cal calib/vendor/cal`

## 2. 内参（已验证）

`SViewCamLens.txt` 是 `calib_type: "OpenCV"` + 4 个 k 系数 → 就是 `cv::fisheye`
的 Kannala-Brandt 模型：

```
θ = atan(r),  θd = θ(1 + k1θ² + k2θ⁴ + k3θ⁶ + k4θ⁸)
u  = fx·x/‖·‖ · θd/r + cx
```

| 相机 | fx | fy | cx | cy | k1 | k2 | k3 | k4 |
|---|---|---|---|---|---|---|---|---|
| front | 322.838 | 322.208 | 639.527 | 400.029 | 0.065441 | 0.008705 | -0.002846 | -0.000532 |
| left | 322.966 | 322.664 | 639.523 | 401.327 | 0.061982 | 0.014183 | -0.006238 | 0.000132 |
| right | 323.006 | 322.595 | 640.212 | 400.472 | 0.065544 | 0.009006 | -0.002945 | -0.000524 |
| rear | 324.768 | 324.475 | 638.611 | 399.745 | 0.061463 | 0.016219 | -0.007288 | 0.000383 |

按模型算出的视场：**水平 ±98°（HFOV≈196°）**，垂直 ±65°。
四个角（θ≈123–129°）已经超出物理视场，原图那里就是黑的——生成 LUT 时必须把
越界点标成黑边，不能让多项式外推。

**验证**：拿 11-13 的实车录像帧做 90° 视锥重投影，车库墙面的砖缝
（3D 直线）变成笔直的水平线，墙/地交界线也是直的 →
内参是这台车的真实标定，不是 ROM 里的模板值。

## 3. 工具

```bash
# 重投影一路：--ch left|right|front|rear
python3 calib/rectify.py --ch right --in frame.png --out r.png \
        --hfov 90 --yaw 0 --pitch 0 --roll 0 [--aspect 0.8] [--grid]

# 依赖：numpy + opencv-python
```

- `kb.py` — KB 模型（正投影 / 牛顿法反解 θ）、Euler→R、虚拟相机射线、LUT 生成
- `rectify.py` — 命令行：读一路图 → 重投影 → 出图；`--grid` 叠加 10° 经纬网格
- `demo_before_after.png` — 760×475 窗口下「现在 / 90° / 110°」三档对照

`--aspect <1` 会把垂直视场压扁（fx≠fy），观感更像后视镜；`--yaw/--pitch/--roll`
是虚拟相机相对物理相机的转角（度），用来把视锥指向"后方车道"并摆正地平线。

## 4. 还没解决的

1. **`SViewTune_calib.camera` 的角度约定没解出来**。
   格式 `{ f, {cx,cy}, aspect, [a,b,c], [x,y,z] cm, [w,h] }`，
   平移量对得上（右镜 x=+0.99m / y=+0.50m / z=1.08m；后视 -2.14m / 0.65m 高），
   但三个角在四路上的取值是 `0.4 / -87.9 / +92.8 / -179.5` —— 明显是**传感器安装
   旋转**（0 / -90 / +90 / 180），不是欧拉角。
   由于 EVS 出来的原始帧已经是正的（四个方向都正），说明 HAL 已经做过旋转补偿，
   所以这组角度不能直接用来算虚拟相机朝向。**不影响补盲**：补盲的视锥我们自己定。
2. **补盲窗口默认朝哪**：现在 `--yaw 0` 是沿光轴看，画面里是墙/地面。
   真实盲区要看"车身侧后方 15 m 的车道"，需要一次行车录像才能定 yaw/pitch 默认值。
   建议做成运行时可调（设置页拖滑块，daemon 几毫秒重算 LUT），默认值先给经验值。

## 5. 车上实现（已落地，1.3.0）

`recorder/dashcamd.cpp`：

- `parseFisheyeCalib()` 启动时读车机上的 `SViewCamLens.txt`（读不到自动退回原图档）
- `buildBlindLut()` 算「输出像素 → 源像素」表（int16，1/4 px 定点），
  换视角/换窗口尺寸时重建，实测 **21–54 ms**
- `blindRemap()` 逐帧查表：Y 用 2×2 双线性，UV 取最近；越界像素填黑
- `blindScaleRaw()` 保留原来的等比缩放，`blind_view=0` 时走它

配置（`settings.conf` / `settings_app.conf`）：

| key | 取值 | 默认 | 说明 |
|---|---|---|---|
| `blind_view` | 0/1/2 | 1 | 0=原图鱼眼 1=标准 95° 2=广角 115° |
| `blind_yaw` | -60..60 | 0 | 虚拟相机横扫（度） |
| `blind_pitch` | -60..60 | -10 | 俯仰（度，负=抬头） |

`/status` 会回报 `blindview=<view>,<yaw>,<pitch>`。

启动自检日志（和 `rectify.py` 逐点对过，数值一致）：

```
dashcamd: blind LUT selftest 760x475 view=1 yaw=0 pitch=-10 21ms
          center=(2563,1828) tl=(1543,1138) br=(3667,2457) [1/4px]
```

### 实车结果（2026-11-17 20:26，车库，打左右灯）

- 右灯：补盲窗是正经透视，墙/地交界直、砖缝直、比例正常
  → `docs/screenshots/blind-rectified-right.png`
- 左灯：画面看着"斜"，但同一帧用 `rectify.py` 离线重投影结果完全一致 ——
  那是左相机贴着墙擦过去的真实透视，不是 bug
- 全程 24 fps 录制、360 正常

## 6. 顺带修掉的两个 bug

### A. `/snap.jpg` 行偏移只有半行

`captureSnapshots()` 把 `qf.desc.stride`（**像素**步长）当**字节**用，
每行只走半行 → 输出是「右半行 2y + 左半行 2y+1」的错位图
（x=640 一道竖缝 + 隔行梳状纹）。修：传 `stride * 2`。
实测 even/odd 行相关 **0.141 → 0.987**。

### B. 两张通道名表互相错位

拼接帧路序是 `{rear,right,left,front}`（`kNames`，录制文件名用的就是它）；
但 `/snap.jpg`、`/live.mjpg`、`e.name` 用的是另一张 `{front,left,rear,right}`，
四路整体错位一个 4-循环。修：删掉 `kChanNames`，统一用 `kNames`。
对照图 `docs/screenshots/chanmap-before-after.png`。

> 在此之前 App 实时预览、飞书「截图」、手机看页面都是错路；录像本身没坏。

## 7. 还没做

1. **App 设置页**：加「补盲视角」档位 + yaw/pitch 滑块（daemon 已就绪，改配置即生效）
2. **默认视角**：现在 -10° 抬头只够看地面，真正的盲区要看到侧后车道，
   需要一段行车录像才能把 yaw/pitch 定准
3. **版本号**：还是 1.2.6，等 App 侧一起改再切 1.3.0

