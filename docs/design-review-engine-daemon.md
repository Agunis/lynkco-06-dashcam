# 引擎与 daemon 的设计评审（2026-12-10）

用 `codebase-design` 的词汇做的静态分析：**模块 / 接口 / 实现 / 深度 / seam / adapter / leverage / locality**。
只谈结构，不谈功能对错。所有数字都是当天实测（`wc -l`、`grep -c`），没有估算。

## 一句话结论

- **引擎**（`evs_proxy_standalone`，3,004 行 / ~20 个文件）是一个**深模块**：接口窄（EVS HIDL 规范本身）、
  实现深（多播、补盲裁剪、预览、状态上报都在里面），而且有一个**真 seam**（`Backend` + 3 个 adapter）。
  问题是接口的两条不变量只写在注释里，另有一条跨语言协议没有单一来源。
- **daemon**（`recorder/dashcamd.cpp`，**10,307 行单文件**）行为非常深，但**几乎没有接口**：
  26 条路由、25 个 `/ctl` 命令、53 个 `/status` 字段、4 个抽象 socket、19 处 `setprop ctl.*` 字符串拼接、
  28 个线程、249 个 `g_*` 全局。它不是"浅模块"，是**接口没有边界**——每个消费者都直接依赖内部细节。
  结果是 leverage 很高、**locality 极差**，而且**没有测试面**（0 个单测）。

## 引擎

### 接口与 seam

`proxy/include/Backend.h` 定义了 9 个方法：`init / name / cameraList / acquireCamera / releaseCamera /
restartCameraStream / openDisplay / closeDisplay / displayState`，配 3 个 adapter：

| adapter | 干什么 |
|---|---|
| `HidlBackend` | 连改名后的厂商 HAL（`evs_vendor`），显示/采集都复用厂商实现 |
| `V4l2Backend` | 直采 `/dev/video6cif`（备用后端） |
| `DirectBackend` | 进程内包住厂商 enumerator（LD_PRELOAD 包裹方案） |

按「一个 adapter 是假想 seam，两个以上才是真 seam」判据，这是**真 seam**：三个后端的
开/关/重启语义确实各自不同，而且 `DirectBackend` 和 `HidlBackend` 走的是完全不同的对象图。
**删除测试也通过**：删掉 `Backend`，`acquireCamera`/`releaseCamera`/`restartCameraStream` 的差异化语义
会在 `ProxyEnumerator`、`ProxyCamera`、`StreamHub` 里重复三遍。

深度上：对外只暴露 EVS HIDL（厂商规范接口，不是我们发明的），内部承担多播（`StreamHub` 472 行）、
补盲裁剪（`BlindShare` 320 行）、预览（`PreviewShare` 286 行）、状态上报（`EvsStateReport`）、
帧所有权。接口小、实现深 —— 这是本项目里唯一一个"教科书式"的深模块。

### 三个弱点

1. **不变量只写在注释里**（`Backend.h:32`）：
   > 注意：整个进程只应打开一台后端相机（厂商 HAL 是单消费者）。

   这是接口的一部分（调用者必须知道才能用对），但类型上没有任何约束，`cameraList()` + `acquireCamera()`
   允许调 N 次。今天没错，是因为调用方（`ProxyEnumerator`）自己守着；明天多一个调用点就会踩。
2. **静默降级**（`Backend.h:38`）：`virtual bool restartCameraStream() { return false; }` ——
   "后端不支持软恢复"和"软恢复失败"是同一个返回值，调用方无法区分。
3. **跨语言协议没有单一来源**：补盲流 20 字节头 + magic `'DBL1'`
   = `0x314C4244`，在引擎 C++（`BlindShare.h:27`）和 App Java（`BlindSpotService.java:53`）**各写一份**。
   这和今天刚修掉的"编码器配置 6 份副本"是同一种病，只是跨了语言边界 —— 改头就是两边都改，漏一边就是黑屏。
   另外 `@dashcam_evsstate`（`v=<count>`）和 `@dashcam_blind_ctl`（转向状态）的文本协议，
   两边都靠字符串约定，没有共享定义。

## daemon

### 规模与它的"接口"

| 项 | 数量 |
|---|---:|
| 行数（单文件） | 10,307 |
| 线程（`std::thread`） | 28 |
| 全局状态（`g_*`） | 249 |
| HTTP 路由 | 26 |
| `/ctl` 命令 | 25 |
| `/status` 字段 | 53 |
| 抽象 socket | 4（`@dashcam_preview` / `@dashcam_evsstate` / `@dashcam_blind_ctl` / `@dashcam_live`） |
| `setprop ctl.*` 拼接点 | 19（start 7 / stop 9 / restart 3） |

`/status` 的 53 个字段被**三种语言的消费者**解析：App（12 个 Java 文件引用，真正解析字段的是
`SettingsPage` / `BlindSpotService` / `StatusBarItem` / `Installer` 这些）、feishu-bot（4 个 Go 文件）、
`tools/monitor_run.py`。字段名事实上就是接口，但从来没有被当成接口管理过 —— 最直接的证据是
`selfheal=`（`dashcamd.cpp:317` 的注释自己写着）：**恒 0 但不敢删**，因为删了会打断监控契约。

这就是"接口缺失"的代价：深度是有（行为全在里面），但**调用方学到的是实现细节**，不是接口。
任何字段改名、任何全局语义变化，都要跨这三类消费者（17 个文件）核对一遍。

### locality 的三个现成证据

今天修的三个东西，全是 locality 失败的结果，不是我挑出来的：

1. **编码器格式 6 份副本**（录制 2 + 导出 2 + encprobe + surfacetest）→ 改一处、漏五处。
   收进 `recorder/videoenc.h` 后，这个问题从"6 个地方"变成"1 个地方"。
2. **注释/日志把 VBR 写成 CBR** → 没有任何单点能回答"实际设的是什么"。这是**没有单点**的直接后果，
   不是笔误问题。
3. **引擎生命周期散落 5 处**：`powerOffLoop` 的上电分支、`handleCtl` 的 `resume/recover/evs_start`、
   开相机零帧重启、以及今天新加的 `ensureEngineAlive()`。删掉 `engineKeepAliveLoop` 之后出现的
   "停了没人拉"的洞，就是这个形状的必然结果 —— 没有一处能回答"引擎现在该不该活着"。

### 测试面：0

`find` 全仓库没有引擎/daemon 的单测（只有 `.tools/go/test`，是 Go 工具链自带）。原因不是懒：
root + `/proc` + `/dev/video*` + HIDL 让宿主机测试几乎不可能。按"接口就是测试面"的标准，
daemon 现在**没有测试面可言** —— 任何验证都得靠实车跑一遍，所以每次改动都只能靠"读代码 + 实车"兜底。

## 落地进度（2026-12-10）

四条建议**已全部落地**，行为不变、按提交分开：

| 建议 | 状态 | 落点 |
|---|---|---|
| 1 `EngineCtl` | ✅ 已做 | `recorder/initsvc.h/.cpp`（19 处 `setprop` 收口），提交 `dbda016d` |
| 2 `/status` 契约表 | ✅ 已做 | `docs/status-contract.md`（53 字段逐条 + 无消费者清单 + deprecated） |
| 3 跨语言协议单一来源 | ✅ 已做 | `protocols/blind_proto.json` + `tools/gen-blind-proto.py` 生成 C++/Java 常量 |
| 4 `SysProbe` | ✅ 已做 | `recorder/sysprobe.h/.cpp`（/proc、backlight 读取入口），提交 `dbda016d` |
| 引擎侧两小步 | ✅ 已做 | `Backend::Restart` 枚举 + 进程内单消费者令牌（`claimBackendCamera`） |

契约表本身还查出四件事实，值得单独记一笔：`cpu/cpupk/syscpu/cputop` 四个遥测**没有任何消费者**
（飞书的 `renderStatus()` 没打印它们，只有 `curl /status` 能看到）；`cam_paused`、`speed`、
`psz` 等 17 个字段完全没人解析；`dir`/`diskfree`/`disktotal`/`usbfs` 解析了但没有出口。
见 `docs/status-contract.md` 第三、四节。

## 建议（按 leverage / 成本比排序）

1. **`EngineCtl` 模块（最便宜，立刻止血）**
   把 19 处 `setprop ctl.*` 字符串、`initSvcState()`、`evsService()` 的缓存、start/stop/restart 收进一处。
   接口只要 4 个函数：`state()` / `start()` / `stop()` / `restart()`；**"该不该动"的策略留在调用方**
   （那是业务判断，不是进程控制）。收益：今天这种兜底以后只改一处；宿主机可以用假 adapter 测策略。
2. **`/status` 契约化**
   把 53 个字段整理成一张表（字段 / 语义 / 消费者 / 是否承诺稳定），让"加字段"和"删字段"变成
   需要说明的动作；`selfheal=` 这类僵尸字段标 deprecated。不用改代码，先把契约写下来 —— 写下来之后
   才知道哪些字段其实没人读。
3. **跨语言协议单一来源**
   `BlindHeader`（引擎 ↔ App）和 `/status` 的关键字段，用一份 JSON/常量文件生成两边的常量。
   不需要 protobuf，一个生成脚本就够 —— 和 `videoenc.h` 是同一个模式。
4. **`SysProbe` 模块**
   `/proc/stat`、`/proc/self/task`、backlight、`/sys/class/*`、VHAL 现在散落各处 `fopen`。
   收起来之后，CPU 统计、屏幕状态判定这些**纯逻辑**可以在宿主机上测；这是让 daemon 有可能被测试的第一步。
5. **引擎侧两小步**
   把"单消费者"写成接口约束（`acquireCamera` 的钳制，或 `init()` 里断言）；
   `restartCameraStream()` 返回枚举（`kUnsupported` / `kOk` / `kFailed`）而不是默认 `false`。

## 不建议做的

- **不要为了"拆文件"去动录制热路径**：memcpy 布局、喂编码器、缓冲池那条 25fps 的实时路径，
  拆分的收益是美学，风险是黑屏。今天刚把编码器**格式**收成一处，够了。
- **不要给 daemon 上抽象基类/依赖注入框架**：10k 行 + 28 线程的现实里，先做 (1)(4) 两个内部 seam，
  就能让"进程控制"和"系统事实读取"变成可替换、可测的部件。其余保持现状。
- **不要把 `/ctl install|uninstall` 这类一次性运维动作也包进 EngineCtl**：它们改的是文件系统，
  不是进程状态，混进去会让接口变宽（浅化）。
