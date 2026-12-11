# B3：自写代理 EVS HAL —— 设计与落地计划

> 目标：让 **360 环视（evsapp）** 与 **四路记录仪** 同时拿到 `/dev/video6cif` 的帧，
> 且 360 的画面、倒车影像、显示链路完全不受影响。

---

## 0. 为什么必须"代理"，而不能"另开一路"

- 物理采集只有一条：`/dev/video6cif`（MAX96722 四路 GMSL2 合成 1280×3200），
  由 EVS HAL 独占；DMABUF 再开也是 EBUSY。
- 厂商 HAL 是**单消费者**：二进制里写死了
  `"Killing previous camera because of new caller"` 和
  `"ignoring startVideoStream call when a stream is already running"`。
  → 记录仪一旦 `startVideoStream`，360 的流被顶掉 → 黑屏（已复现）。
- 车机没有第二个真实摄像头节点（`video0vicam` 是录屏虚拟设备，Camera2 = 0）。

**结论：要让两个消费者同时拿到帧，只能在 EVS HAL 这一层做多播。**

---

## 1. 关键事实：360 的渲染链路（决定代理的边界）

从 evsapp 进程符号（frida 枚举）确认，360 不是普通 SurfaceView 渲染，而是标准 EVS 显示模型：

```
evsapp:
  RenderBase::getTargetBuffer(BufferDesc&)        ← 向 IEvsDisplay 要一块显示 buffer
  RenderAvmInsideViewBX1::drawFrame(BufferDesc&)  ← 把相机帧画进这块 buffer
  RvcRenderView::drawFrame(BufferDesc&)           ← 倒车影像
  returnTargetBufferForDisplay(BufferDesc&)       ← 交还 HAL 上屏
```

也就是说 **IEvsDisplay 必须真实可用**：`getTargetBuffer` 返回可写的 GraphicBuffer，
`returnTargetBufferForDisplay` 真正上屏。**代理不能只做摄像头。**

---

## 2. 两种实现形态

### B3-a 完全替换（自己实现 enumerator + camera + display）
- 自己采集（我们已有魔改 V4L2 协议）、自己实现 HIDL 服务、自己上屏。
- 优点：不依赖厂商二进制。
- 缺点：**上屏要自己做**（SurfaceFlinger/Composer 或 gralloc+framebuffer），风险最大；
  一旦上屏写错，360 直接没有画面。

### B3-b 代理 + 后端改名（推荐）
```
        ┌──────────── 我们的 proxy HAL（注册为 default）────────────┐
360 ───►│ IEvsEnumerator / IEvsCamera（多播）  IEvsDisplay（转发）  │
记录仪 ►│                                                          │
        └───────────────┬───────────────────────────┬─────────────┘
                        │ camera: 只开 1 条流        │ display: 直接转发
                        ▼                           ▼
              厂商 HAL（实例名改成 vendor1）  ←── openDisplay 也转发给它
```
- **厂商 HAL 继续负责真正的采集与上屏**，我们只在中间做"流的复制"和"显示的透传"。
- 需要把厂商 HAL 的 HIDL 实例名从 `default` 改成别的（同一进程 registerAsService 的字符串，
  长度相同可直接替换；**改前必须备份二进制，并准备一键还原**）。
- 风险显著低于 B3-a：显示逻辑原样保留。

### 2.1 两个形态的共同点
两者都需要 **server 侧 HIDL 代码**（`BnHwEvsEnumerator` / `BnHwEvsCamera` / `BnHwEvsDisplay`），
这必须用 `hidl-gen` 从 `.hal` 生成——这是当前第一道工程门槛。

---

## 3. 多播设计（核心）

### 3.1 流与帧
- proxy 对后端只保持 **一条** stream（唯一消费者），后端持续出帧。
- proxy 维护 `StreamHub`：
  - `startVideoStream(client)`：登记客户端，引用计数 +1；第一个客户端到来时向后端开流。
  - 每收到一帧：向所有登记客户端 `deliverFrame(buf)`（**同一份 BufferDesc，不拷贝**）。
  - 每个客户端 `doneWithFrame(buf)`：引用计数 -1；归零后才向后端 `doneWithFrame(buf)`。
  - `stopVideoStream`：注销；计数归零时关后端流。

> 不拷贝的原因：1280×3200×2 = 8.2MB/帧，30fps 下每客户端 246MB/s，拷贝不可接受。
> 客户端只读该 buffer；`doneWithFrame` 的引用计数保证 buffer 不会被提前回收。

### 3.2 客户端慢（例如记录仪在编码）
- 后端只有 6 块 buffer；客户端持有过久会拖垮后端出帧。
- 策略：记录仪侧收到帧后**尽快 memcpy 到自己的环形缓冲**（或直接在 deliverFrame 里编码），
  然后立刻 `doneWithFrame`；proxy 侧对超过 N 帧未归还的客户端打日志并强制回收。

### 3.3 设备/相机模型
- 实测 `getCameraList` = 3 个：`avm` / `apa` / `rvc`（同一物理源的不同视图）。
- proxy 必须原样返回这份列表与 `CameraDesc`（含 `cameraInfo`），否则 evsapp 会走错分支。
- 待确认：`apa`/`rvc` 是否也是同一条流（还是不同裁剪）。**这是一个成本极低的实验**：
  车上让 360 开 `avm` 的同时，记录仪 `openCamera("apa")`，看是否还会 "Killing previous camera"。
  如果不杀 → 根本不需要代理，直接双开。

---

## 4. 组件划分（代码目录）

```
proxy/
  main.cpp               # 注册 HIDL 服务，hidl transport 初始化
  ProxyEnumerator.{h,cpp}# 转发 getCameraList/openCamera/display，注册多播
  ProxyCamera.{h,cpp}    # startVideoStream/stopVideoStream/doneWithFrame + 多播
  ProxyDisplay.{h,cpp}   # 透传给后端 IEvsDisplay
  StreamHub.{h,cpp}      # 客户端登记 + buffer 引用计数
  backend/
    BackendHidl.{h,cpp}  # 以客户端身份连后端（改名后的厂商 HAL）
    BackendV4l2.{h,cpp}  # 备用：自己直采（复用 capture/cif_dmabuf2.c 的协议）
```

`BackendV4l2` 的意义：如果"改名"走不通，可以退回 B3-a 的采集部分，只把 display 留待解决。

---

## 5. 落地顺序（车不在身边时能做的）

| 步骤 | 内容 | 能否离线做 |
|---|---|---|
| 1 | 重建 `hidl-gen`（Mac），从 AOSP android11-release 生成 EVS 1.0 服务端头 | ✅ 仅需网络 |
| 2 | 搭 `proxy/` 骨架 + `StreamHub` 单元逻辑（可写纯逻辑测试） | ✅ |
| 3 | 写 `BackendV4l2`（复用已验证的采集协议） | ✅ |
| 4 | 交叉编译 arm64 `.so` / 可执行文件（链接系统桩库） | ✅ 编译期可不链接 |
| 5 | 车上：只读探针（见 §6），确认相机 ID / display 行为 / 实例名 | ❌ 需车 |
| 6 | 车上：备份 HAL → 改名 → 起 proxy → 验证 360 + 记录仪并存 | ❌ 需车 |
| 7 | 回滚脚本 + 开机自启 | ❌ 需车 |

---

## 6. 上车先做的只读探针（5 分钟，不改任何东西）

```bash
# 1) 相机列表与描述（确认 avm/apa/rvc 及分辨率/格式）
adb shell "logcat -c"; # 起 360 后
adb logcat -d | grep -i evs

# 2) 厂商 HAL 的 HIDL 实例名与注册信息
adb shell "dumpsys -l | grep -i evs"
adb shell "lshal | grep -i evs"          # 看 interface/instance 名

# 3) 360 是否真的走 display（看 evsapp 是否调 getTargetBuffer/returnTargetBufferForDisplay）
#    用已恢复的 frida 脚本：frida/evs_capture_hook.js 系列

# 4) 关键实验：360 开 avm 时，记录仪 openCamera("apa") 是否触发 Killing previous camera
```

> 第 4 条如果答案是"不杀"，整个 B3 可以不做——直接双开。

---

## 7. 风险与回滚

- **改厂商 HAL 二进制**（实例名）有风险：必须
  1. 先 `dd` 备份原文件到 `/data/local/tmp/`，记录 md5；
  2. 改完立刻验证 360；
  3. 准备 `restore_evs.sh` 一键还原。
- proxy 自身崩溃时：360 会失去 HAL（黑屏）。建议 proxy 由 init 拉起并 `restart` 策略，
  或先用 `setprop ctl.start/stop` 手动控制。
- 最坏情况：还原备份 + 重启，360 必然恢复。

---

## 8. 与旧方案的关系

- 旧 v1.5（记录仪直接 `startVideoStream`）保留在 `evs/`，作为"客户端侧"参考代码。
- 旧的 R 挡让位版 APK（`app/`）作为**保底交付**：即使 B3 失败，也有可用版本。
