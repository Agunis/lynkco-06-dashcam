# `/status` 字段契约（dashcamd）

> **为什么要有这份文档**：`/status` 不是一份设计出来的接口，是 `recorder/dashcamd.cpp` 里
> `buildStatusText()` 用一个 `snprintf`（`char buf[2048]`）拼出来的纯文本——51 行、53 个 `key=value`。
> 没有 schema、没有版本号、没有测试守着，**字段名事实上就是接口**。
>
> 现在有 **17 个文件、3 种语言**直接引用它：App 12 个 Java 文件、飞书机器人 4 个 Go 文件、
> 监控脚本 1 个 Python 文件；再加 3 个消费 `parseStatus()` 结果的 Go 文件和读心跳文件的 `Storage.java`。
> 改名或删字段不会让任何东西编译失败，只会让某个消费方在车上静默失效。
>
> `selfheal=` 就是代价：自愈逻辑早删了，值恒 0，但因为「feishu-bot 和 monitor_run.py 还在解析」，
> 字段一直不敢删（见 `dashcamd.cpp` 里 `g_selfHealCount` 的定义注释、`docs/drive-track-engine.md:898`）。
> 这份文档把这层隐式契约显式化：每个字段什么意思、什么单位、**谁真的在读**、能不能动。
>
> 基线：工作区 `recorder/dashcamd.cpp` 的 `buildStatusText()`（daemon `1.7.16`，commit `dbda016d` 之后的结构改动）。字段以那段 format 串为准；该文件正在拆模块，**行号会漂，认函数名**。

---

## 一、接口长什么样

| 项 | 事实 | 依据 |
|---|---|---|
| 触发点 | `GET /status` → `statusText()` → `buildStatusText()` | `dashcamd.cpp` 的 `path.rfind("/status", 0)` 分支 |
| 返回 | `200` + `Content-Type: text/plain`，body 就是缓冲区 | 同上 |
| 鉴权 | **loopback 免 token**；从局域网/手机访问要 `?k=<token>` | `if ((isCtl || !localPeer) && ...) 403` |
| 同一份文本 | 每 2 秒还写到 `status.txt` 心跳文件（候选 `/data/media/0/Android/data/com.dashcam.viewer/files`、`/data/vendor/dashcam`、录制目录、`/data/local/tmp`… | `writeStatusHeartbeat()` |
| 规模 | **53 个 key、51 行**（`vi=` 那行塞了 3 个 key） | 见下面的核对命令 |
| 版本 | 没有接口版本号；只有 `ver=`（daemon 版本）和 `blindlutkey=v1` 这种局部指纹 | —— |

自己核对一遍字段数（当前应为 53）：

```bash
sed -n '/^static std::string buildStatusText() {/,/^    return buf;/p' recorder/dashcamd.cpp \
  | sed 's/\\n/ /g' | grep -oE '[a-z0-9_]+=' | sed 's/=$//' | sort -u | wc -l
```

> 注意别用 `buildStatusText` 当前向声明的搜索范围，会把整个文件都扫进来（实测 162 个假字段）。
> 用上面带 `^static ... {` 的精确范围。

---

## 二、字段表（53 个，按 format 串顺序）

文件都在仓库里，表里只写文件名：

- **App（12 个，直接引用 `Remote.statusText` 或 `/status`）**：`player/src/com/dashcam/viewer/` 下的
  `MainActivity.java`、`SettingsPage.java`、`Remote.java`、`StatusBarItem.java`、`CoreService.java`、
  `SystemUiReadyReceiver.java`、`OverlayService.java`、`LivePreviewPage.java`、`Installer.java`、
  `Daemon.java`、`PlatformKit.java`、`BlindSpotService.java`
- **另** `Storage.java`：不引用 `/status`，但读 `status.txt` 心跳（同一份文本）取 `usbname=`，也算消费方
- **飞书机器人**：`dashcam.go`（唯一解析 `/status` 的地方）、`alert.go`（告警判定）、`mock.go`（假 `/status`）、
  `commands_test.go`（契约测试）；另 `commands.go`、`check.go`、`feishu.go` 消费 `parseStatus()` 解析后的
  `Status`，字段表里一并列出
- **监控脚本**：`tools/monitor_run.py`

稳定性判据：有外部消费者且语义明确 = **稳定**；只有 daemon 自己或诊断页用 = **内部**；恒 0 / 已被取代 = **deprecated**。

| 字段 | 含义与单位 | 谁在读（文件） | 稳定性 |
|---|---|---|---|
| `epoch` | Unix 秒（`time(NULL)`）。App 用它判断心跳/状态是否过期（>15 秒转 HTTP） | MainActivity.java、OverlayService.java、commands.go | 稳定 |
| `rec` | 1=正在录，0=已暂停（`g_effPaused` 取反） | Remote.java、LivePreviewPage.java、MainActivity.java、SettingsPage.java、StatusBarItem.java、OverlayService.java、alert.go、check.go、commands.go、mock.go、monitor_run.py | 稳定 |
| `seg` | 当前分段前缀 `YYYYMMDD_HHMMSS` | MainActivity.java、commands.go、check.go、commands_test.go、monitor_run.py | 稳定 |
| `storage` | 存储**偏好** `internal`\|`usb`。**不是**实际落盘位置 | MainActivity.java、SettingsPage.java、OverlayService.java、alert.go、commands.go、check.go | 稳定 |
| `usbname` | U 盘挂载点最后一段（通常是卷 UUID）；没插为空 | Storage.java、SettingsPage.java、alert.go | 稳定 |
| `usbmount` | U 盘挂载路径；没插为空 | commands.go（MainActivity.java 也解析但没用） | 稳定 |
| `usbtotal` | U 盘总字节；没挂载=0 | MainActivity.java、alert.go、commands.go | 稳定 |
| `usbfree` | U 盘可用字节；没挂载=0 | MainActivity.java、alert.go、commands.go | 稳定 |
| `httpport` | 实际监听端口（默认 8765，被占会回退） | Remote.java（从 status.txt 读）、commands.go | 稳定 |
| `dir` | 实际录制目录 | 无（dashcam.go 解析进 `Status.Dir` 后全仓没有引用） | 内部 |
| `turn` | 转向灯 `none`\|`left`\|`right` | commands.go | 稳定 |
| `token` | 访问令牌，8 位十六进制，持久化在 token 文件里（重启不变） | Remote.java、SettingsPage.java、MainActivity.java、dashcam.go、commands.go | 稳定 |
| `ip` | 手机可达的 IPv4（优先 wlan/ap 网卡） | MainActivity.java、commands.go | 稳定 |
| `usbfail` | U 盘不可写/没挂载的原因字符串；正常为空 | SettingsPage.java、MainActivity.java（dashcam.go 解析后没用） | 稳定 |
| `dsz` | 运行中 daemon 的字节数（`/proc/self/exe`） | Installer.java、SettingsPage.java | 稳定 |
| `storage_actual` | 实际落盘位置 `internal`\|`usb` | MainActivity.java、SettingsPage.java | 稳定 |
| `writefail` | 0/1 标志：本次开机出现过写盘失败。**不是次数**（见 §七） | StatusBarItem.java、SettingsPage.java、alert.go、monitor_run.py | 稳定 |
| `diskfree` | 录制目录所在盘剩余字节，-1=未知 | 无有效出口（见 §3.2） | 内部 |
| `disktotal` | 同上，总字节 | 无（dashcam.go 解析后没用） | 内部 |
| `screen` | 屏幕 `on`\|`off`（App 上报的熄屏状态） | alert.go、commands.go、SettingsPage.java | 稳定 |
| `gear` | VHAL 档位原值，-1 未知；1=N/P、2=R、4=P、8=D（注释口径，见 §七） | commands.go、SettingsPage.java | 稳定 |
| `speed` | VHAL 车速，标称 km/h（未做 m/s 换算，见 §七） | 无 | 内部 |
| `holdoff` | 唤醒后「不碰相机」的剩余秒数 | SettingsPage.java（诊断页） | 内部 |
| `fps` | 四路实测帧率。窗口 = 距上一次 `buildStatusText()` 的间隔（心跳每 2 秒也调一次，所以通常≈2 秒；开机后第一次为 0） | commands.go、feishu.go、monitor_run.py | 稳定 |
| `cam` | `ok`\|`no-frame`\|`released`\|`init`；3 秒没帧算 `no-frame` | StatusBarItem.java、alert.go、commands.go、feishu.go、monitor_run.py | 稳定 |
| `cam_paused` | 1=相机被释放（熄屏/下电） | 无（文档说界面该用，实际没人用，见 §3.1） | 内部 |
| `v360` | 厂商 EVS 客户端数；-1=还没收到代理上报 | commands.go、feishu.go、monitor_run.py | 稳定 |
| `selfheal` | **恒 0**。厂商渲染器自愈，逻辑已删 | dashcam.go、commands.go（`>0` 才显示，永不触发）、monitor_run.py（只记日志） | **deprecated** |
| `recmode` | 0 自动 / 1 手动 / 2 D 挡触发 | commands.go | 稳定 |
| `ver` | `DASHCAM_VER`，当前 `1.7.15`（`recorder/build.sh` 注入） | Daemon.java、SettingsPage.java、monitor_run.py | 稳定 |
| `built` | 编译日期 + 时间（`__DATE__ __TIME__`），**一个 key 两个值** | 无 | 内部 |
| `blindview` | 补盲视角 4 值：全局 view、yawL、yawR、全局 pitch（度） | 无（曾被 App 当 LUT 指纹，1.4.5 起改用 `blindlutkey`） | **deprecated** |
| `blindroll` | 左右画面倾角 `rollL,rollR`（度，正=逆时针） | 无 | 内部 |
| `blindlutkey` | `v1,` + 8 个整数（viewL,yawL,pitchL,rollL,viewR,yawR,pitchR,rollR）。App 侧 LUT 磁盘缓存的指纹 | BlindSpotService.java | 稳定 |
| `vi` | **一行 3 个 key**。`vi=` 后依次：车速(km/h)、档位、电量(%)、油量(L)、车内温度(℃)、四轮胎压(bar) | 无 | 内部 |
| `raw_speed` | 车速原始读数（%.2f），用来和仪表对照 | 无 | 内部 |
| `impact` | 动态增量峰值 / 触发阈值（g，已扣 1g 重力） | 无代码消费者；NEXT.md 让人肉眼看峰值调阈值 | 内部 |
| `uid` | 进程 uid | SettingsPage.java（诊断页） | 内部 |
| `root` | 1/0，是否 root | SettingsPage.java（诊断页） | 内部 |
| `domain` | SELinux 域（`/proc/self/attr/current`） | SettingsPage.java（诊断页） | 内部 |
| `mounts` | 前 3 个候选挂载点 `path(type,rm)`，空格分隔；没有则 `-` | SettingsPage.java（诊断页） | 内部 |
| `caps` | CapEff 十六进制 | 无（`docs/test-2026-11-13.md` 里人工看） | 内部 |
| `adbusb` | 有线 ADB `on`\|`off`（`persist.sys.usb.config` / `sys.usb.config` 里有没有 adb） | 无（`docs/test-2026-11-13.md` 里人工看） | 内部 |
| `tether` | 热点 `on`\|`off`（看 `init.svc.hostapd`） | PlatformKit.java | 稳定 |
| `usbfs` | U 盘设备文件系统类型；识别不到回落**字面量** `fuseblk/unknown` | SettingsPage.java（提示控件被置 GONE，见 §3.2） | 内部 |
| `psz` | `/vendor/lib64/libevsproxy_preload.so` 字节数 | 无（组件判定已不用，见 §四） | **deprecated** |
| `rsz` | `/vendor/etc/init/dashcamd.rc` 字节数 | Installer.java | 稳定 |
| `auto_tether` | 1/0，配置项回显（有移动网络时自动开热点） | 无（App 读自己的 SharedPreferences，不读这里） | 内部 |
| `mobile` | 1/0，是否检测到移动网络 | 无 | 内部 |
| `cpu` | 本进程 CPU%，单核口径（可 >100），2 秒窗口 | 无（文档说飞书「状态」能看，实际 `renderStatus` 不打印，见 §3.1） | 内部 |
| `cpupk` | 本进程 CPU 峰值（进程启动以来） | 无 | 内部 |
| `syscpu` | 系统整体 busy% | 无 | 内部 |
| `cputop` | 最近 2 秒最忙的 3 个线程，`name:pct` 逗号分隔 | 无 | 内部 |

---

## 三、没有任何消费者的字段

这不是猜测，是逐字段 grep `player/src`、`feishu-bot`、`tools` 的结果。分两类：
**完全没人解析**（连字段名都没出现）和**解析了但没有出口**（进了变量/结构体，再没人用）。

### 3.1 完全没人解析（17 个）

| 字段 | 当初为什么加 | 现在的情况 |
|---|---|---|
| `speed` | VHAL 车速兜底（D 挡模式判据） | 全仓没有读取点。App 顶部/诊断页的车速走别的路径 |
| `cam_paused` | `docs/drive-track-engine.md:775`：熄屏/下电释放相机时界面不该显示「录制中」 | App 里 grep 不到 `cam_paused`。界面靠 `rec` + `cam` 判断，这个字段没接上 |
| `built` | 排障时看 daemon 是哪次编的 | 没人读。要判断组件新旧用的是 `dsz`/`rsz` |
| `blindroll` | `STATUS.md:1715/1726/1735`：手动调倾角时肉眼确认 | 现在 `blindlutkey` 已包含 roll，这个单独的回显没人看 |
| `vi` | 水印用的车辆信息，顺便上报 | 没人读。要看只能 curl 或翻心跳文件 |
| `raw_speed` | 和仪表对照，确认厂商车速口径 | 没人读 |
| `impact` | 调碰撞阈值 | `NEXT.md:196` 只写了「过减速带时看 `impact=` 峰值」，没有脚本消费 |
| `caps` | 确认 DAC_OVERRIDE 是否真的拿到 | 只在 `docs/test-2026-11-13.md` 里教人 `grep caps=` |
| `adbusb` | 确认 USB 口是不是被有线 ADB 占了 | 同上，人工看 |
| `psz` | 组件新旧「三件套」之一（daemon + preload + rc） | 判定已改成只用 `dsz`/`rsz`（`docs/drive-track-engine.md:700`），见 §四 |
| `auto_tether` | 配置回显 | App 读的是自己 SharedPreferences 的 `auto_tether_on`，不读这里 |
| `mobile` | 自动开热点的判据 | 没人读（判据在 daemon 内部用） |
| `cpu` / `cpupk` / `syscpu` / `cputop` | 1.7.12 加的现场遥测，`docs/drive-track-engine.md:226-233` 说「让车友发一次飞书『状态』就能看出」 | 飞书的 `renderStatus()` 并没有打印这四项，只能 `curl /status` 看。文档和实现对不上 |
| `blindview` | 旧版 App 的 LUT 缓存指纹 | 被 `blindlutkey` 取代，见 §四 |

| `enc` | 编码器状态：`hw`=全部硬编 /`swN`=N 路在软编（降级中）/`none`=没有在跑 | `driving`（待接） | **新增（1.7.19）** |
> 合计：`speed`、`cam_paused`、`built`、`blindroll`、`vi`、`raw_speed`、`impact`、`caps`、`adbusb`、
> `psz`、`auto_tether`、`mobile`、`cpu`、`cpupk`、`syscpu`、`cputop`、`blindview`。

### 3.2 解析了但没有出口（4 个）

| 字段 | 谁解析了 | 为什么等于没人读 |
|---|---|---|
| `dir` | `feishu-bot/dashcam.go`：`s.Dir = kv["dir"]` | 全仓没有 `s.Dir` / `.Dir` 的引用；App 不读 |
| `diskfree` | `SettingsPage.refreshStorageNote()`、`feishu-bot/dashcam.go` | 前者函数第一行就 `note.setVisibility(GONE)`（注释「描述已去掉」），之后再没显示过；后者解析进 `DiskFree` 后没有引用 |
| `disktotal` | `feishu-bot/dashcam.go` | 解析进 `DiskTotal` 后没有引用 |
| `usbfs` | `SettingsPage.refreshUsbHint()` | 读进 `tv_usb_hint`，而 `refreshStorageNote()` 把 `tv_usb_hint` 一起置 GONE；没找到恢复可见的代码 |

### 3.3 结论

- **不建议现在删。** 这些字段的写入成本就是一次 `snprintf`，而删字段的风险（旧消费方静默退化、
  老版本 App/机器人还在车上跑）比收益大。本文的作用是让下一个人知道「这些真的没人读」。
- **下次要动它们时优先删**，而不是「保留 + 加一行注释」。`selfheal=` 就是这么留下来的。
- 剩下两个不能随手删的：`selfheal`（feishu-bot 与 monitor 的解析契约）和 `blindlutkey`
  （App LUT 缓存正确性，删了会拿旧表顶新参数）。

---

## 四、deprecated 字段

| 字段 | 判 deprecated 的理由 | 证据 |
|---|---|---|
| `selfheal` | **恒 0，保留只为 feishu-bot 与 monitor_run.py 的监控契约**。厂商渲染器自愈（`vendorRenderWatchdog`）已删，自愈不再发生 | `dashcamd.cpp` 里 `g_selfHealCount` 定义处注释；`docs/drive-track-engine.md:898`；`feishu-bot/dashcam.go:356`、`tools/monitor_run.py:46` |
| `blindview` | 曾被 App 当 LUT 磁盘缓存指纹（只含全局 pitch，不含 per-side pitch/roll）。1.4.5 起改成 `blindlutkey`，这行不再有人读 | `BlindSpotService.currentBlindKey()` 的注释（明说「以前用 blindview= 行做指纹」）；`docs/drive-track-engine.md:876, 885-887` |
| `psz` | 组件新旧判定从「三件套」收成 `dsz`/`rsz` 两件，`psz` 只剩上报 | `Installer.java:47-48`；`docs/drive-track-engine.md:700`「`psz` 字段保留但不再参与判定」 |

> `selfheal` 和 `psz` 都属于「保留但没用」；区别是 `selfheal` 还有人在解析，`psz` 连解析都没有。
> 真要清理，先删 `psz`，`selfheal` 得先改 feishu-bot + monitor_run.py。

---

## 五、改字段前要做什么

### 5.1 改名 / 删字段：必须同步改的文件

按字段查（§二 是完整表；下表只列「改错就会静默坏掉」的）：

| 字段 | 必须同步 |
|---|---|
| `rec` | Remote.java、MainActivity.java、SettingsPage.java、StatusBarItem.java、OverlayService.java、LivePreviewPage.java、feishu-bot 的 dashcam.go/alert.go/check.go/commands.go/mock.go、monitor_run.py |
| `seg` | MainActivity.java（`parseSegTime`）、dashcam.go、commands.go、check.go、commands_test.go、monitor_run.py |
| `token` / `ip` / `httpport` | Remote.java（`token`/`port`）、SettingsPage.java、MainActivity.java（二维码）、dashcam.go（`ensureToken`）、commands.go |
| `ver` / `dsz` / `rsz` | Daemon.java、Installer.java（`componentStale`）、SettingsPage.java（诊断页）、monitor_run.py |
| `cam` / `fps` / `v360` / `writefail` | StatusBarItem.java、alert.go、feishu.go、commands.go、monitor_run.py |
| `screen` | alert.go（熄屏不算录制中断）、commands.go、SettingsPage.java |
| `storage` / `storage_actual` | MainActivity.java、SettingsPage.java、OverlayService.java、alert.go、commands.go |
| `epoch` | MainActivity.java、OverlayService.java（两处都拿它判 15 秒过期） |
| `blindlutkey` | BlindSpotService.java（`currentBlindKey` + `LUT_CACHE_VERSION`）；改格式时 daemon 侧的 `vN` 前缀和 App 的版本号都要动；同步 `docs/drive-track-engine.md` |
| `selfheal` | **不要删**：feishu-bot + monitor_run.py 还在解析（见 §四） |

做不到「一次全改完」时，**只能加不能删/改名**：加字段对旧消费方无害（都按行首 `startswith` 匹配），
删/改名会让旧 App 或旧机器人静默退化，而车上跑的是哪个版本你控制不了。

### 5.2 新增字段

1. **单独一行**，`key=` 开头。别学 `vi=` 把多个 key 塞一行——`raw_speed`/`impact` 就是这样变成
   「curl 才看得见」的（见 §六）。
2. key 只用 `[a-z0-9_]`，值里不要有换行。值可以有空格（`usbfail` 就有），但不要有 `=` 开头的东西
   让人误解析。
3. 不要复用已删字段的名字——旧消费方可能还在按老语义解读。
4. 先想清楚「谁读」。没有确定的消费者就别加（本文 §三 已经攒了 21 个没人读的）。
5. 同步 `feishu-bot/mock.go`：它现在的 `/status` 只发 13 个字段（`epoch rec seg storage usbname
   usbmount usbtotal usbfree httpport dir turn token ip`），`selfheal`/`cam`/`fps`/`v360`/`writefail`
   这些是测试里直接构造 `Status{}` 补的。新增字段如果影响渲染，mock 要跟着补。
6. 同步本文表格。加完在车上 `curl` 一遍，确认行数和字段名。
7. daemon 有实质改动就 bump `DASHCAM_VER`（`recorder/build.sh`，约定见 `AGENTS.md`）。它只用于排障
   显示，组件新旧靠 `dsz`/`rsz` 字节数判断，所以 bump 不会让车机弹更新。
8. 改补盲 LUT 的入参 → 同时改 `blindlutkey=` 的 `vN` 和 App 的 `LUT_CACHE_VERSION`，否则会出现
   「参数变了但缓存命中旧表」。

### 5.3 验证

```bash
# 1) 字段数与字段名
sed -n '/^static std::string buildStatusText() {/,/^    return buf;/p' recorder/dashcamd.cpp \
  | sed 's/\\n/ /g' | grep -oE '[a-z0-9_]+=' | sed 's/=$//' | sort -u | wc -l   # 应为 53

# 2) 车上实际输出
adb shell "curl -s 127.0.0.1:8765/status"

# 3) 飞书侧的解析与 mock 形状
cd feishu-bot && go test ./...

# 4) 监控脚本（会 adb forward 到 8765，跑 2 分钟）
python3 tools/monitor_run.py <车机IP>:5555 2
```

---

## 六、解析陷阱（写消费者时必看）

1. **`vi=` 一行里有 3 个 key**：`vi=... raw_speed=... impact=...`。按行首 `startswith("raw_speed=")`
   的解析器永远匹配不到；按 `line.split("=", 1)` 的解析器（`tools/monitor_run.py`）会把后两个 key
   整个塞进 `vi` 的值里。这是现在的真实行为，不是 bug。
2. **`built=` 一个 key 两个值**：`built=Dec 10 2026 10:00:00`，日期和时间用空格分隔。
3. **多值字段没有子键**：`blindview=`（4 值）、`blindroll=`（2 值）、`blindlutkey=`（`v1,` + 8 值）、
   `vi=`——**顺序就是契约**，加值只能往后加。
4. **两条读取路径**：HTTP `/status` 和 `status.txt` 心跳（App 里 `Remote.port`、`Storage.usbName`、
   诊断页的部分字段读的是文件）。文件可能过期，所以 App 用 `epoch` 判 15 秒。
5. **`/status` 从局域网访问要带 `?k=<token>`**，loopback 不用。
6. **别依赖行号/行数**：字段顺序是固定的，但用 `head -20` 或 `sed -n '30p'` 取字段迟早在加字段时坏掉。

---

## 七、未确认的点（照代码看到什么写什么）

| 字段 | 看到了什么 |
|---|---|
| `speed` | `g_speedKmh` 有两个写点：VHAL 直读路径直接存（不换算），车辆信息采集路径按 `speed_ms` 换算成 km/h 后写。注释写「km/h」，但 `speed_ms=1` 时两条路口径可能不一致。**未实车确认** |
| `raw_speed` | 一条路存换算后的 km/h，另一条路存 VHAL 原始 float。注释只说「原始读数，便于对照仪表」。**口径未确认** |
| `impact` | 注释写「最近一分钟的最大动态增量」，但 `g_impactPeak` 全文件只有单调递增的 `store`，没有重置点 → 实际是**进程启动以来的峰值** |
| `gear` | 同一段代码里两处注释不一致：`1=N`（说明「VHAL: 1=N 2=R 4=P 8=D」）和 `1=P/N`（日志注释）。飞书 `gearLabel` 用的是「P/N」。**1 到底叫什么未确认** |
| `cpupk` | `docs/drive-track-engine.md:229` 写「开机以来峰值」，代码里 `g_cpuPeak` 没有重置 → 实际是**进程启动以来** |
| `usbfs` | 回落值 `fuseblk/unknown` 是**字面量**，不是检测结果；别把它当成一种真实文件系统类型 |
| `cam_paused` | `docs/drive-track-engine.md:775` 说界面该用它，但 App 里没有消费者。**是漏接还是后来改回用 `rec`+`cam`，未确认** |
| `fps` | 值依赖「上一次调用 `buildStatusText()` 的时间」。只调一次会是 0；心跳线程每 2 秒也会调，所以实际窗口通常是 2 秒而不是你两次轮询的间隔 |
