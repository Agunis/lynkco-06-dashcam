
### 版本命名切换（2026-11-29）

- 显示版本改回 `1.3.x` 序列：当前源码显示版本 **1.3.1**（2026-11-29 由用户指定重新归到 1.3.1），后续到 1.3.99；
- 内部 versionCode 继续单调递增：1.3.1 曾经是 1414，车上已装到 **1419**，
  所以源码里现在的 1.3.1 用 **versionCode 1420**（不能回退，否则覆盖安装不上）；
- 1.3.2~1.3.6 是未获用户批准就出的中间包（已停止这种操作），显示版本重新归到 1.3.1；
- 不把 versionCode 回退到 1301，避免无法覆盖已安装的 1.4.3/1.3.5-beta；
- **发版规矩（用户明确要求，务必遵守）**：只有用户说「出 APK / 保存 APK」时才 bump
  versionCode、打包、更新 `dist_update/`；平时改代码 / 实装验证不要自己出版本号包。
  （实测旧产物 vc 都低于 1415：dist_update 里 1.3.2=1402、1.4.3=1413）。

### 1.3.2（2026-11-29）：单路全屏 + 相册缩略图

**先核对再改**：1.3.1 源码里 `PlayerPage` 只有"外部传 singleCh 时隐藏其余三路"，
没有点击切换；相册 `showPhotoPage()` 传的 `thumb()` 恒返回 null（相册其实没有缩略图）。
所以 1.3.2 补的是这两块，不是重写已有修复。

- **回放页**（`PlayerPage` + `player.xml`）：四个 `FrameLayout` 加 `tile0..tile3` 和 id
  `player_grid`。点任一路 → 该格在 `GridLayout` 里跨 2×2、其余 GONE（`applySoloLayout()`）；
  再点 → 还原原始 `GridLayout.LayoutParams`，并把还没建的三路按当前位置 **惰性创建**
  （`ensurePlayersAt(pos)`，prepare 前 `seekTo` 记住起点）。
  主时钟 `masterIdx` 跟着被点的那一路走，进度条/对齐不再写死 `players[0]`。
  右上角提示：`点画面看单路` / `单路全屏 · 点画面回四路`。
- **相册**（`PhotoTimelineView` + `MainActivity`）：`Callback.thumb` 改成
  `(Remote.Seg, ch)`，接回 `ThumbLoader`（内存 + 磁盘），20/16/10 列沿用；
  点缩略图 → 前视单路全屏（`showPlayerPage(..., "front")`），播放页里再点回四路。
- **顺带修的三处自洽问题**（都是实车截图确认过的）：
  1. `ThumbLoader` 内存缓存从"128 条"改成 **按字节 24MB 限容**：相册一屏约 200 格，
     128 条会把先加载的挤掉，又因为"每 key 只请求一次"永不回来 → 顶部整片只有色块；
     改成按 key 3 秒冷却重试 + 字节限容。
  2. 相册 `scrollToLatest()/scrollToTime()` 在首次布局前 `getWidth()` 还是 0，
     会停在第 0 行；改成 `pending` 标记 + `onSizeChanged()` 重试。
  3. 重启/点「今天」后标题时间与游标不一致（`setDay()` 的"按旧 scrollX 取中间格"
     回调先跑，之后才 `scrollToNow()`）：`scrollToNow()` 现在把游标下那一段真正报出去；
     重启恢复上次选中时用 `TimelineView.focusSegment(prefix)` 按索引定位。
- **验证**（车机 192.168.x.x，实装后逐项截图）：四路→点前/右/后→单路全屏→再点回四路；
  相册缩略图铺满（09:00–11:49）、点图开前视单路、再点回四路且四路时间戳对齐
  （11:14:56/11:15:59/11:37:40 三次均同步）；重启/今天标题与游标一致；无 crash/ANR。
- **发布**：`四路记录仪_1.3.2.apk`（vc1415，sha256 b7379d4e…d3b6c）；
  `dist_update/version.json` 已指向它（旧的 dashcam_1.3.2.apk 是 vc1402，已被同名覆盖）。
  NAS `https://www.mytangdou.top/dashcam/` 从开发机访问超时（http=000），
  上传那两个文件仍需在 NAS 侧执行。
- **已知**：修复前录的旧 fMP4 sidx 仍可能让 seek 不到位（如 08:26 段左路停在段首），
  对齐循环已限制每路 1.2 秒最多纠一次；新录像正常。
  fMP4 的 `moov/mvex` 里没有 `mehd`，播放器要读完整个文件总时长才稳定
  （实车 00:55→00:58→00:59），要立刻准可在 writer 里补 `mehd` 并随 fragment 回填。

### 1.3.3（2026-11-29）：相册四路 + 旧 fMP4 可拖/总时长立即准（组件 1.7.9）

**相册**：`onOpenSegment` 改回 `showPlayerPage(prefix, kind, null)` —— 点缩略图进四路，
页内再点某一路才是单路全屏（1.3.2 里点开就是前视单路，用户要求改回四路）。

**旧记录不能拖 / 总长不准的真实原因**（实车 + 离线解析确认）：
- 11:04 之前的分段：**没有 sidx、mvhd/mdhd/tkhd 时长全是 0**，moov 里也没有 mehd；
  ExoPlayer 对分片 MP4 的 timeline 时长来自 seek map（sidx），所以旧文件既不可 seek、
  总长也读不到（实车：拖到 75% 回到开头，总长显示 `-:--`）。
- 11:04 之后的分段：每片一条 sidx（1 个引用），能 seek，但总长要读到文件尾才累加完整
  （实车 00:55→00:58→00:59）。**只补 mehd 不够**：实测新文件仍是 00:55→00:59，
  说明这版 ExoPlayer 的 display duration 不取 mehd，仍按已解析的 sidx 累加。

**组件侧（recorder，1.7.9）**：
1. `fmp4writer.h`：`mvex` 里补 `mehd`，和 mvhd/mdhd/tkhd 一起按 `decode_` 回填（元数据完整，
   其它播放器也能用；对本机 ExoPlayer 不是决定性的）。
2. `dashcamd.cpp` 新增"读时修复"：`/mp4` 请求到达时，若文件不是"moov 后紧跟一条覆盖整段的
   sidx"（本机所有磁盘文件都属于这种，边录边写只能做到每片一条），就在内存里重排成
   `ftyp + moov(回填时长+mehd) + sidx(全部片段) + [moof+mdat]...`，再按 Range 发；
   结果按「路径|大小|mtime」缓存，200MB，按插入顺序淘汰（不能像转封装那样满了全清，
   四路同开会互相清掉对方）。构建放在锁外，四路并行。
   - 正在录的分段（mtime < 5s）不动，避免文件持续增长导致反复重排；
   - 修复失败或盒子是 64 位版本时原样发，不影响能播。
3. 踩到的三个解析坑（都已修）：`trun` 要先跳过 `data_offset`(0x1)/`first_sample_flags`(0x4)
   两个可选字段，否则把偏移当帧时长读（总长算出 4 亿毫秒）；`mp4FragTiming` 传入的是整个
   `moof`，要先剥一层再找 `traf`；`mehd` 是 `mvex` 的子盒子，不能在 moov 直接子节点里找。

**实车验证**（192.168.x.x，装 1.3.3 / vc1416 + /vendor/bin/dashcamd 1.7.9）：
- 旧段 `20261129_082645`：总长 00:59（打开即显示），拖到 75% → 00:49，四路水印 08:27:35 对齐；
- 新段（修复后录的）：打开 1–2 秒内总长 01:00，四路对齐，拖到 43s 水印 12:11:44；
- 相册：20 列缩略图铺满，点任意一张 → 四路回放；
- 组件日志：`fmp4 fix ... (15 MB, entries=4, total=59 MB)` 四路在同一毫秒窗口完成；
- 录制侧正常：`rec=1 fps=24 writefail=0 U盘`。

**发布**：`四路记录仪_1.3.3.apk`（vc1416，sha256 5ea933ee…f0db2），APK 内 `assets/dashcamd`
与车上 `/vendor/bin/dashcamd` 同一份（md5 27395243…01ff）。
**注意**：装 APK 不会替换 `/vendor/bin/dashcamd`，别的车要「设置 → 工具 → 一键启用」；
这台车本轮已直接 push 并 `ctl.restart dashcamd`。

**已知/代价**：每个分段首次播放会多做一次读+重排（≈15MB，缓存后不再做）；
正在录的那一段总长仍会随时间增长（本来就在录）。

### 1.3.4（2026-11-29）：飞书「截图」四路拼图的黑边（组件 1.7.10）

**现象**：飞书里发「截图」，四路拼图下面多出一大块黑色画布。

**根因**：`/snap.jpg?ch=all` 的拼图画布高度写成了全景帧的 `CAM_H`：

```cpp
const int W = CAM_W, H = CAM_H;   // CAM_H = 3200（4 路垂直堆叠的全景帧）
const int tw = W / 2, th = CH_H / 2;   // 每格 640x400，只填满顶部 800 行
```

内容只画了 `0..800`，`jpegMem(..., W, H)` 却按 1280×3200 出图 → 下面 2400 行是初始化色 16。

**修复**：`H = CH_H`（1280×800）；顺手把拼图顺序对齐 App 预览和导出视频的
「左上=前 右上=右 左下=左 右下=后」（`kSnapSlot[4] = {3,1,2,0}`，之前是内部通道顺序，
后路跑到了左上角，和 App 不一致）。

**验证**：
- `/snap.jpg?ch=all` → JPEG 尺寸 `1280×800`、约 320KB；底部一行平均亮度 ~21（不是填充 16），
  四路都铺满；
- 通过机器人把这张图发到飞书：`im/v1/images` + `im/v1/messages` 都 `code 0`
  （顺带验证了 `im:resource` / `im:send_as_bot` 权限）；
- 截图后机器人仍在线：`conf=1 run=1 link=1`，录制 `fps=22~25 writefail=0`。

**发布**：`四路记录仪_1.3.4.apk`（vc1417，sha256 163d3fef…b5bba），APK 内 dashcamd = 车上
`/vendor/bin/dashcamd`（md5 9d78dbb9…）。

**注意**：这次二进制大小没变（617744 字节），而 App 判断"组件是不是旧版"只比大小，
所以别的车 **不会自己提示** 组件需要更新 —— 装完 APK 要去「设置 → 工具 → 一键启用」。
（要做成自动提示，得把 `/status` 的 `ver=` 也纳入判断，下一版可以加。）

### 1.3.5（2026-11-29）：四路画面左侧/后路右侧那条“多出来的画面”（组件 1.7.11 + 新引擎）

**现象**：预览里前/右/左三路画面**左侧**多出一条（约 32 px）别的画面；后路因为镜像，
这条跑到**右侧**。

**根因**：厂商的全景帧（`/dev/video6cif` 1280×3200 行交错）**前面有 64 字节帧头**：

- 驱动 `G_FMT` 报的 `sizeimage = 8192064`，比 `1280×3200×2 = 8192000` 多 **64** 字节；
- dump 出来的原始帧前 64 字节 = 32 个 `0` + 8 字节序号/时间戳（`BA/E8 .. 01 40/4B 06`）+ 24 个 `0`；
- 我们从 buffer 偏移 0 开始 mmap+memcpy，整帧就**右移了 32 px**：每行的前 32 px 是上一行
  （行交错 → 上一路相机）的尾巴，本行最后 32 px 则落到下一行去了；
- 后路在预览/录制里做左右镜像，所以它那条跑到了右侧 —— 和你看到的完全对应。

**证据**：把 dump 的帧按 64 字节对齐后重排，前路左端 64 列内的最大梯度从 **63.9 降到 7.4**
（即缝消失）；四路 `/snap.jpg` 的 x=31/32 接缝从 35~72 降到 5~9。

**修复**（两处都必须改，各管一段）：

1. `recorder/dashcamd.cpp`：`mmap` 多映射 64 字节，检测到前 32 字节全 0（帧头特征）就从
   `mapped+64` 开始拷进 slot buffer。录制、`/snap.jpg`、缩略图、补盲、导出全部走这份拷贝；
2. `proxy/src/V4l2Camera.cpp`：喂 `PreviewShare`（App 实时预览的 2×2 马赛克）时同样跳过 64 字节。

**验证**（车机实装）：
- `/snap.jpg` 前/右/左/后四路：左侧杂画面消失（缝 72/55/66/36 → 5/8.6/6/6.9）；
- 新录分段的 `.thumb` → `/thumb.png` 四格干净；
- App「实时预览」页四路干净（前/右/左/后边缘不再有多余内容）；
- 录制正常：`ver=1.7.11 rec=1 fps=24 cam=ok writefail=0`。

**发布**：`四路记录仪_1.3.5.apk`（vc1418，sha256 e32dc66c…9dd46）。这次 `dsz` 变成 618744，
与 APK 资源一致，别的车装上会提示「组件旧版」；**引擎不在大小校验里，必须点一次
「一键启用」**才会把 `/vendor/bin/evs_proxy_standalone` 换掉（App 实时预览才生效）。

**调试入口**：`/pano.raw?k=<token>` 会把下一帧全景（1280×3200，含 64 字节帧头）写到
`/data/local/tmp/pano.raw`，排查这类布局问题用；token 校验，非本机拿不到。

**已知**：本次之前录的旧分段仍带那条 32 px（源帧就是错的），新录的正常。

### 1.3.6（2026-11-29）：手机看录像（iPhone）播不了 / 下载解不了（组件 1.7.11）

**现象**：手机打开「手机看」页面能出列表和缩略图，但点开**播放失败**；下载下来的文件
在相册/文件里也**解不了**。

**根因**：录制从 `.h264` 改成 **fMP4**（每段一个分片 MP4）之后，网页播放/下载把 fMP4
原样发给了浏览器。iOS Safari 的 `<video>` **不支持渐进式播放分片 MP4**（fMP4 只能配 HLS），
AVFoundation 解不了；`.h264` 时代是服务端先转成普通 MP4 再发，所以以前能播。
日志里能看到手机（iPhone iOS 18.7）`/list` 正常、但拿不到能播的流。

**修复**：`dashcamd` 新增 **fMP4 → 渐进式 MP4** 重排（`mp4ToProgressive()`）：

- 从各 `moof/trun` 抽采样（时长/大小/关键帧），拼出完整 `stbl`（stsd/avc1+avcC、stts、
  stss、stsc、stsz、stco，一个样本一个 chunk），`ftyp=isom/mp42`，单块 `mdat`；
- 网页的播放与下载链接加 `&web=1` 才走这条；**车内 App 仍走 fMP4**（ExoPlayer 无所谓，
  而且 1.3.3 的 sidx/时长修复就是给它用的）；
- 结果按「路径|大小|mtime」缓存（160MB，LRU）；正在录的分段（mtime < 5s）不转，文件还在长。

**验证**：
- 重排结果结构自检：`stsz=stco=1489`、`stss=61`（关键帧）、`mvhd/mdhd=60120ms`、
  首个 chunk = `mdat+8`、末个 chunk+末样本 = `mdat` 结尾、无 `mvex/sidx`；
- 手机同款 `Range: bytes=0-1` 探测 → `206 + Content-Range: bytes 0-1/18160286`；
- 用 iPhone UA 走 LAN：`/list` 200、带 Range 的 `/mp4?...&web=1` 206；
- 车内 App 播放与录制不受影响：`fps=24~25 cam=ok writefail=0`。

**发布**：`四路记录仪_1.3.6.apk`（vc1419，sha256 f41b9018…7114）。组件 `dsz=630072`，
与 APK 里一致；别的车装完会提示组件旧版，点「一键启用」即可（引擎无变化）。

**待确认**：请在 iPhone 上重新打开页面（会拿到带 `web=1` 的链接）点播放 / 下载各试一次。

### 1.3.1 发版汇总（2026-11-29，vc1420）

按用户要求，1.3.2~1.3.6 这些中间包全部归到 **1.3.1 / versionCode 1420**（显示版本回到 1.3.1，
内部号继续单调递增，能覆盖车上已装的 1419）。本包包含：

1. **四路画面 32 px 错位**：厂商全景帧前有 64 字节帧头，之前从 0 读，四路左侧混进上一行
   （另一路相机）的尾巴、后路镜像后跑到右侧；已在 daemon + 引擎两处跳过帧头；
2. **手机看录像**（iPhone）：网页播放/下载改为服务端把 fMP4 重排成普通 MP4（`web=1`，
   `Cache-Control: no-store` 页面刷新即生效），车内 App 仍走 fMP4；
3. **飞书「截图」黑边**：拼图画布高度用错 `CAM_H`(3200)，改回 `CH_H`(800)，并统一顺序
   （左上=前 右上=右 左下=左 右下=后）；
4. **相册**：接回真实缩略图、点图进四路、相册滚动/时间轴标题与游标自洽；
5. **旧 fMP4**：读时补 sidx/回填时长（缓存），拖进度条不再回开头、总时长打开即正确；
6. 组件 **1.7.11**（APK 内 `assets/dashcamd` 与车上 `/vendor/bin/dashcamd` 同一份，
   md5 f0fe4ab1…），引擎同批更新（md5 d2e5b776…）。

产物：`四路记录仪_1.3.1.apk`（sha256 c6d89361…adec7e，5215875 字节）；
`dist_update/version.json` 指向 `dashcam_1.3.1.apk`（vc1420）。NAS 未上传（开发机访问超时）。
注意：`dist_update/` 里还留着 1.3.2~1.3.6 的中间包，未删；上传 NAS 时只拷
`version.json` + `dashcam_1.3.1.apk` 这两个即可。

### 开车时 CPU 偶尔飙到 80%+（2026-11-29 排查，组件 1.7.12）

**先给结论**：`dashcamd` 常驻约 **116%（单核口径）** 是 4 路 1280×800 H.264 编码的
正常开销（历史实测，见 STATUS.md 第八十几节）；车友说的"偶尔 80%+"对应的是**补盲**
这条增量路径，代码里有个实打实的 bug：

**根因**：`buildBlindLut()` 的去畸变 LUT 只有**一份全局缓存** `g_lut`，而补盲一帧里
会先算左路（cam2）再算右路（cam1）（倒车 / 360 弹出时走双路）。缓存判定带 `g_lut.cam`，
两路来回切就**每帧都对不上 → 每帧重建两次 361K 点的 LUT**（每次要跑 atanf/asinf），
再加上双路各一次 760×475 的 remap + 3×3 锐化，25fps 下能把一个核吃满。
触发条件正好是"偶尔"：只在 **R 档 / 360 弹出** 的双路模式出现。

**修复**（组件 1.7.12）：
1. LUT 改成**按相机各一份**（`static BlindLut g_lut[4]`），左右各自只建一次；
2. 双路补盲的发送**限到 ~15fps**（只是后视镜大小的小窗，25fps 没必要），再省一半。

**顺带加了现场遥测**（`/status` 新增，App/飞书都能读）：
```
cpu=37        # 本进程 CPU%（单核口径，可 >100）
cpupk=118     # 开机以来峰值
syscpu=41     # 系统整体 busy%
cputop=blindTx:31,enc3:12,enc1:9   # 最近 2 秒最忙的三个线程
```
车友再反馈"高"时，让他在复现时发一次飞书「状态」（或看 `/status`），就能直接看出
是补盲、截图、编码还是别的线程。

**验证计划**：车机实装后，R 档/360 弹出时对比 `cpu=`/`cputop=`，预期 `blindTx` 大幅下降；
平时 `cputop` 应该主要是编码相关线程。**本条未实装验证**（排查时车机离线：adb 未授权、
8765 未监听），等车机在线后补。

### 更新失败：`Failed to parse APK file: /data/local/tmp/dashcam_update.apk`（2026-11-29）

车友截图里的报错（老版本点「检查更新」）：

```
IllegalArgumentException: Error: Failed to parse APK file: /data/local/tmp/dashcam_update.apk
Caused by: IOException: Failed to load asset path /data/local/tmp/dashcam_update.apk from fd 399
```

**意思**：`pm install` 拿到的那个文件不是有效 APK。两个来源都真实存在：

1. **下载到的不是 APK**：更新地址 404/502 时返回的是网页或半截文件；老版本没有
   Content-Type / 长度 / 文件头 校验，就把它当 APK 往下走；
2. **写进车机时被截断**：旧实现是把 5MB APK 做 base64 通过 `adb shell base64 -d >`
   推 5MB，adb 中途断（车机切 USB host、热点抖动）就留下半截文件，**推完也不核对字节数**。

**修复（本次）**：
- `Adb.push()`：推完用 `stat -c %s` 核对远端字节数，不一致就删掉重推一次，仍失败给
  "写入车机失败（x/y 字节）"；
- `Updater.install()`：下载 2 次重试 + 核对 `Content-Length`；拒绝 `text/html`；
  校验文件头 `PK\x03\x04`、最小 1MB、version.json 的 sha256、签名、包名、版本号必须更高；
- **首选安装路径改为**：直接 `pm install -r '<App 自己目录>/update.apk'`（root 的 pm 能读），
  不再经过 5MB 的 base64 push；只有这条路失败才回退 push（带回读校验）；
- 安装失败/校验失败都会 `rm -f /data/local/tmp/dashcam_update.apk`，不再留坏包给下次。

**给车友的临时办法**（老版本没法自己带这个修复）：
1. 先确认 NAS 上 `version.json` 和它指向的 APK 都在、能下（`curl -I` 看 200 和大小）；
2. 再点一次「检查更新 / 立即更新」——旧版本也会重推，网络好的时候能过；
3. 还不行就用 U 盘 + 应用管家手动装，或者让我们远程 adb 装一次。

**待办**：这次只改了 App 代码并编译验证，**没有打包**（按发版规矩）；下次出包时一并带上。

**实车 A/B 实测（2026-11-29 19:35~19:42，车机 192.168.x.x，`ctl dual_on` 触发与 R 档/360 同一路径）**：

| 场景 | 1.7.11（线上） | 1.7.12（修复后） |
|---|---|---|
| 空闲（单路，视角=原图） | 45% | 42~50% |
| 双路 + 原图（view=0） | 84~86%（发送线程 33%） | 73~77%（blindTx 24~25%） |
| **双路 + 广角（view=2）** | **148%**（发送线程 **96%**，8 秒 LUT 重建 **30 次**，补盲画面约 2.5fps） | **71~76%**（blindTx 19~24%，LUT 只建 **2 次**：左 215ms + 右 175ms，之后全命中，15fps） |

关键数字：单次 LUT 构建 **175~215ms**。旧代码双路每帧要建 2 次（≈400ms/帧），
所以发送线程 96% 打满、整个进程 **148%**，画面还只有 2~3fps —— 这就是车友看到的
"开车时偶尔 80%+"（R 档/360 弹出时）。注意 App 的**默认视角是广角**（SettingsPage
`blind_view` 缺省 "2"），所以多数车友命中的是这一档。

验证时车上最后状态：`ver=1.7.12 rec=1 fps=25 cam=ok writefail=0`，`blind_view` 已还原成
车原来的 0（原图）。

### 1.3.2 发版（2026-11-29，vc1421）

本版把补盲 CPU 修复（组件 **1.7.12**）打进 APK：

- 去畸变 LUT 按相机各缓存一份，双路（R 档 / 360 弹出）不再每帧重建两次；
  实测广角双路：进程 **148% → 71~76%**，LUT 重建 **30 次/8s → 2 次**，补盲画面 2.5fps → 15fps；
- 双路补盲发送限 ~15fps；原图视角下双路 84~86% → 73~77%；
- `/status` 新增 `cpu/cpupk/syscpu/cputop`（线程已命名：encode / blindTx / blindRx / mjpg / preview…），
  进程 CPU ≥60% 时每 10 秒打一条带最忙线程的日志；
- 顺带修：`/proc/<pid>/stat` 解析把 state 字母当数字导致遥测全 0；
- 另含更新流程加固（拒绝网页/半截包、优先 `pm install` 直读 App 目录、失败清理坏包）。

产物：`四路记录仪_1.3.2.apk`（sha256 f16757a5…e6a4ad，5224067 字节）；
`dist_update/version.json` → `dashcam_1.3.2.apk`（vc1421）。车上实装：`1.3.2 / 1421`，
组件 `ver=1.7.12 dsz=644696` 与 APK 资源一致（不会提示旧组件），录制 `rec=1 fps=23~25 cam=ok`。
NAS 仍未上传（开发机访问超时）。

### 暂停/恢复录制"卡卡的"分析（2026-11-29，组件 1.7.13）

**暂停链路上的耗时点（按影响排序）**：

1. **daemon 里固定 `sleep(1)`**：`/ctl?cmd=pause|resume` 无条件睡 1 秒才回包
   （`handleCtl`，自动/手动两条分支都有）。App 的 Toast 立刻弹，但图标/状态条要等
   这 1 秒 + 再一次 `/status` 才变 → 手感就是"点了没反应"。
2. **暂停要真关 4 个编码器**：`closeEncoders()` 在编码线程里做 4× `AMediaCodec_stop/delete`
   + 4 个 fMP4 收尾，通常 0.2~1.2 秒；这期间状态条仍显示录制中。
3. **恢复更重**：`resume` → `openSegment()` → `cleanupStorage()` 扫 U 盘
   （300+ 段 × 4 文件 + `.thumb`/`.event`/`.thumbs`，readdir+stat 几百毫秒~数秒，
   代码注释里就写了）+ 重新创建 4 个编码器。**每 60 秒的自然切段也会扫一次**，
   所以"每分钟卡一下"也可能是它。
4. **App 端叠加**：暂停成功后立刻 `refresh()`（重排时间轴 + 重拉缩略图），
   正好撞上 daemon 关编码器/换段那一段。

**已改**：
- `sleep(1)` → 20ms 轮询等"状态真的切过去"再返回（最多 1.5s，通常几十~几百 ms）；
- 恢复录制时**跳过本次配额扫描**（`g_skipCleanupOnce`，下一次自然切段照常清理）；
- App：暂停/恢复**乐观更新**（点下立刻翻图标），成功后延后 1.5s 再 `refresh()`，
  失败或状态没切过去才立刻回读真实状态。

**待验证**（做这次分析时车机离线了，ping 不通）：
`curl -w '%{time_total}'` 量 pause/resume 耗时（预期 1s+ → 0.1~0.5s）、
恢复后日志里 `resumed -> new segment` 的间隔、以及点一下到图标变化的实际延迟。

**实车实测（2026-11-29 20:00~20:02，车机 192.168.x.x）**：

| 指标 | 1.7.12 | 1.7.13 |
|---|---|---|
| `/ctl?cmd=pause` 返回耗时 | **1.010 s**（固定 sleep(1)） | **0.030~0.053 s** |
| `/ctl?cmd=resume` 返回耗时 | **1.009 s** | **0.032~0.051 s** |
| ctl resume → `resumed -> new segment` | ~2.1 s（含 U 盘配额扫描 + 建 4 个编码器） | **0.16~1.9 s**，日志有「恢复录制，跳过本次配额扫描」 |
| 暂停 → `paused -> encoders released` | ~0.9 s | ~0.1 s |

注：测完 1.7.13 后，车上有人点了设置页的「一键启用」，安装器又把 APK 里的 1.7.12
推了回去（`ver=1.7.12`），所以现在车上跑的是发布版 1.3.2 自带的 1.7.12；
1.7.13 的改动要等下次出包（APK 的 assets 更新）才会长期生效。

### 1.3.3 发版（2026-11-29，vc1422，组件 1.7.14）

**暂停/恢复"卡卡的"**：
- daemon `/ctl?cmd=pause|resume` 的固定 `sleep(1)` → 等状态真正切换就返回：
  实测 **1.010s → 0.030~0.053s**；
- 恢复录制不再走 `cleanupStorage()` 的 U 盘扫描（实测 resume→开始录新段 2.1s → 0.16~1.9s）；
- App 暂停/恢复**乐观更新**（点下立刻翻图标），成功后延后 1.5s 再 `refresh()`。

**每 60 秒切段的 U 盘扫描**（台架实测：DashCam 目录 1727 个条目，一次全量 stat 约 40ms，
慢 U 盘上几百 ms~秒级）：
- 切段只做 `statvfs`（微秒级）；**空间宽裕就完全不扫目录**
  （阈值 `max(2GB, 总容量/10)`，这台车 8.8GB 空闲 → 阈值 2.9GB → 跳过）；
- 空间真紧张才排队到 **低优先级后台线程**（`nice 19` + `ioprio_set` IDLE），
  编码线程不再停顿；同一时间只跑一个清理任务。

验证（车机 192.168.x.x，`ver=1.7.14`）：
- 一次自然切段后日志无 `quota`/`目录清理`（说明跳过），`diskfree` 仍实时更新；
- 暂停/恢复 `0.05s`；录制 `rec=1 fps=24~26 cam=ok writefail=0`；
- 装上 1.3.3 后 `dsz=646064` 与 APK 资源一致。

产物：`四路记录仪_1.3.3.apk`（sha256 28fb5e44…a799，5224067 字节）；
`dist_update/version.json` → `dashcam_1.3.3.apk`（vc1422）。NAS 仍未上传。

### 原生状态栏状态项（2026-11-29，未发版）

给 App 加了一个「状态栏状态项」：状态栏出现记录仪图标，点开是面板（录制中/已暂停 + 暂停/继续 + 打开 App）。

**机制（反编译车机 `/system/app/GeelyAutoSystemUIPlugin` 得到，EVCC 用的是同一套）**：

1. **插件声明**：清单里一个 `exported=true` 的 Service，带
   `com.flyme.auto.plugin.action.PLUGIN_STATUS_BAR`；类实现
   `com.flyme.auto.plugin.systemui.StatusBarPlugin`，加 `@Requires(target=…, version=1)`。
   SystemUI 启动时由插件宿主（`PluginActionManager`）扫描并**在 SystemUI 进程内**实例化。
2. **图标**：App 发一条通知，`Notification.extras` 里带
   `flag_status_icon_notification=true`、`flag_status_icon_id=<槽位>`、
   `flag_status_icon_icon`（Icon）、`flag_status_icon_describe`；SystemUI 的
   `StatusIconManager` 用它建 `StatusIconInfo`，状态栏出图标，按 id 匹配同 id 的插件面板。
3. **面板**：`getDialogView()` 返回的 View 被塞进宿主的弹窗；点图标 → 弹窗 → `onDialogShowed()`；
   通知更新时 `onStatusIconPosted(sbn)` 会把最新 extras 给插件（我们用它同步"录制中/已暂停"）。
4. **动作**：插件在 SystemUI 里，不能直接操作 App；按钮点击发 PendingIntent
   （`dashcam_pi_toggle` / `dashcam_pi_open`），落到 App 的 `StatusBarActionReceiver`。

**踩到的三个坑**：
- 槽位 `0x20 (STATUS_BAR_DVR)` 被宿主**预置了默认图标视图**（`customViewResId`），我们发的 icon
  会被忽略、显示成宿主画的"划掉的摄像机"；改用 `0x27 (HUD_TELEPROMPTER)` 这种宿主没有默认
  视图的槽位，才会用我们自己的 icon；
- 状态栏是**浅色底**，图标必须是深色（一开始用纯白，白底白图标完全看不见）；
- `StatusBarActionReceiver` 没在 proguard keep 名单里 → R8 改名 → 广播收不到（`pi sent` 但无反应）。
- 插件改动（含面板高度）要**重启 SystemUI** 才生效；SystemUI 重启后不会重读旧通知，
  所以 `CoreService` 每 20 秒补发一次通知（幂等，同一条）。

**实测（192.168.x.x，EVCC 同款页面）**：
`StatusPluginManager: OnPluginConnected -> ...StatusBarPluginService - 32`（旧槽位）/
`… - 39`；`Find existing pluginLayout and use it -> 39 - 四路记录仪：录制中`；
点面板「暂停」→ `pi sent` → `dashcamd: ctl pause` → `rec=0`，面板同步变「已暂停/继续」。

### 状态栏状态项：位置/大小/配色（2026-11-29 晚，未完成）

用户要求：图标别放最左、放到原来"录像机"的位置、图标大一点、框线按状态着色（绿/橙/红，与悬浮窗一致）。

实测结论（宿主的限制）：
1. **位置**：`0x20 (DVR)` 槽位被宿主预置了自绘视图（`customViewResId=0x7f0d00d9`），
   我们的图标不在那里显示；`0x27` 能显示我们自己的图标，但宿主把它排在**最左**（rank
   由 `mIdRankMap` 决定，未知 id 用默认 28，发 `flag_status_icon_rank` 对已知 id 无效，
   对 0x27 也没能改变顺序）。
2. **大小**：宿主按固定尺寸渲染（`width=72`，`flag_status_icon_specific_width` 可改宽度但
   图标本身被缩放）。
3. **颜色**：宿主会给状态栏图标**统一染色**（深色主题染白、浅色染深）——我们试了
   - 绿色描边矢量 → 显示成白色；
   - 绿色实心矢量 → 同上；
   - 按状态染色的 96×96 位图 → 也被染色。
   所以"框线绿色"这个效果，走 `flag_status_icon_icon` 做不到。
4. 唯一可能完全自绘的是 `flag_status_icon_remote_view`（宿主 `StatusContentLayout` 里有
   "remote view type icon" 分支，会 inflate `0x7f0d00de` 再套我们的 RemoteViews）——
   我们发过一次 RemoteViews，宿主收到了（`remoteViews=android.widget.RemoteViews@...`）
   但界面没渲染出来，需要继续拆它的容器 layout（id/尺寸/apply 方式）。

另外：测试期间车机屏幕进入休眠/切换主题/换壁纸，部分截图是同一帧（无效），
上面的结论以 21:29~21:36 与 21:44 前后的日志/截图为依据。

### 状态栏状态项：二级菜单（2026-11-29 晚）

点状态栏图标**不打开 App**，由 `CoreService`（PendingIntent.getService + action
`show_status_panel`）弹一个 **TYPE_APPLICATION_OVERLAY 悬浮卡片**：

- 样式照原生「账号中心」overlay：白底圆角卡、深色标题、绿/橙状态圆点、蓝色主按钮；
- 按钮：暂停/继续（直接 ctl daemon，改完刷新通知）+ 打开APP（才拉起 MainActivity）；
- 全屏透明遮罩：点卡片外关闭，**不会穿透**到下面的图标（之前点"关闭"会误触账号图标）；
- 图标位置：`StatusBarItem` 里位图偏移 `dx=4% dy=5%`（往右下微调），大小 `scale=0.68`；
- 宿主的图标点击被账号插件抢走，所以走 App 自己的 overlay，不再依赖宿主弹窗。

**卡片二次调整（照 EVCC 面板）**：浅灰底(#F0F0F2)、圆角 10dp，位置 x=195/y=65、宽 515（与 EVCC
面板 195..710 / 65..355 对齐）；标题 20sp、状态 22sp、副标题 14sp、按钮 17sp；
需要 `FLAG_LAYOUT_IN_SCREEN | FLAG_LAYOUT_NO_LIMITS`，否则 overlay 窗口被压在状态栏下面（差 73px）。
按钮：暂停/继续（蓝底）+ 打开APP（浅灰，拉起 MainActivity）。

**位置再调（按用户标红区域）**：卡片改为 x=64、y=85、宽 460（原来 195/65/515），
即贴在状态栏正下方、与左侧录像机图标对齐；字号不变（20/22/14/17sp）。

**底色对齐 EVCC**：EVCC 面板实测底色 RGB(225,231,237)=#E1E7ED（冷调浅灰），我们原来
#F0F0F2 偏白；已改同色，次按钮改 #F7F9FB，副标题 #7A828C。

**图标镜头居中**：机身主矩形 y=27..47（中心 37.0），镜头圆心原来在 y=13.5（图形坐标）
偏下 0.8；改成 12.7 后实测镜头中心 y=37.5、机身中心 37.0，基本正中。

**图标左右居中 + 设置开关**：
- 机身路径原来 1.4~20.6（中心 11），镜头在 12 → 偏右 1 个单位；改成对称 1.4~22.6、
  取景器凸起居中后，实测机身 x 中心 58.0、镜头 x 中心 58.0（竖直 37.0 vs 37.5）；
- 设置→工具 顶行改为「字号  状态栏[开关]  桌面悬浮窗[开关]」，开关直接控制那条状态项通知
  （关=cancel，开=forceUpdate 重发）；
- 修了开关重新打开时不生效的问题（update 有 30 秒节流，改用 forceUpdate）。

### 1.3.4 发版（2026-11-29，vc1423，组件 1.7.14）

本版新增**原生状态栏状态项**：

- 通过车机 Flyme SystemUI 插件框架注册（`com.flyme.auto.plugin.action.PLUGIN_STATUS_BAR` +
  `StatusBarPlugin` + `@Requires`），状态栏出现相机图标（RemoteViews 自绘，绿色 #2ECC71 /
  暂停橙 #FFB020 / 异常红 #FF5C5C，与悬浮窗一致）；
- 点图标弹**二级菜单**（`CoreService` 的 overlay 卡片，不打开 App 界面）：
  浅灰 #E1E7ED 卡片、位置 x=64/y=85、宽 460，按钮「暂停/继续」+「打开APP」；
- 设置 → 工具 顶行加「状态栏」开关（字号 / 状态栏 / 桌面悬浮窗），关=撤通知、开=重发；
- 图标：机身对称、取景器居中、镜头圆心对齐机身中心（实测 x 58.0/58.0、y 37.5/37.0）；
- 插件改动画要重启 SystemUI 才生效；SystemUI 重启后靠 `SYSTEM_UI_READY` 广播 +
  CoreService 每 20 秒补发恢复。

产物：`四路记录仪_1.3.4.apk`（sha256 0374adf9…aaff3，5236760 字节）；
`dist_update/version.json` → `dashcam_1.3.4.apk`（vc1423）。车上实装：1.3.4/1423，
`ver=1.7.14 dsz=646064 rec=1 fps=25 cam=ok writefail=0`。NAS 仍未上传。

### BlindShare：补盲流搬到引擎（2026-12-05 第一版，已上车验证）

**动机**：补盲的帧拷贝/分配跑在 daemon 编码线程上，打灯时掉帧。改成引擎直接从同一路
全景帧裁左/右，走 abstract socket 直给 App，daemon 完全不参与。

- 引擎新增 `proxy/src/BlindShare.{h,cpp}`：`dashcam_blind_e` socket，协议与 daemon 的
  `BlindHeader` 完全一致（magic 'DBL1'/20 字节头/RGB565），12fps 限速；
  采集线程只拷左/右两路（4MB/帧 @12fps），RGB565 转换在 worker 线程；
- App `BlindSpotService` 优先连 `dashcam_blind_e`，连不上退回 `dashcam_blind`（daemon）；
- **坑**：abstract socket 的 `bind` 长度必须 `offsetof(sun_path)+1+strlen(name)`，
  传 `sizeof(sockaddr_un)` 会 ECONNREFUSED（尾部补零算进名字）；
- 实测（192.168.x.x，引擎补盲 12fps，App 连引擎）：
  - daemon 进程 **50%**（encode 37%），对比 daemon 自己做双路补盲时 **75%**（encode 44%+blindTx 24%）；
  - 引擎进程 **25%**（BlindShare worker 22%）；
  - 录制 `fps=25`，App PSS 36.8MB，引擎 PSS 10.8MB；
  - 盲区窗口正常显示引擎来的左右两路（未去畸变，原图鱼眼）。
- 待办：引擎不知道转向灯状态（现在恒发双路 → 窗口常亮），要让引擎自己读 VHAL 或由
  daemon 通过一条小控制通道下发；去畸变可在引擎或 App 端补；稳定后删掉 daemon 的补盲代码。

### BlindShare 转向灯门控（2026-12-05，已上车验证）

- 引擎新增控制 socket `dashcam_blind_ctl`：daemon 每 100ms 计算"有效侧位"
  （`forceDual/reverse`→3，转向灯→1/2，含 `blind_hold_ms` 保持），变化即推 1 字节，
  1 秒保活；引擎 2 秒收不到就当作 0（daemon 挂了也不会一直发）；
- 引擎按侧位决定：0=只发 250ms 心跳（App 收起窗口）、1/2=单路、3=左右双路；
  单路只拷 2MB/帧（原来无脑双路 4MB）；
- 实测（192.168.x.x）：
  - **无转向**：引擎 **2%**、daemon **46%**（盲区窗口隐藏，橙色边框像素 0）；
  - **双路**（`dual_on`）：引擎 **23%**、daemon **49%**，窗口正常显示；
  - 日志：`BlindShare: side -> 3` / `side -> 0`，`blind ctl connected`；
  - 对比旧路径：daemon 自己做补盲时 ~75%（encode 44 + blindTx 24）。
- 待办：去畸变（引擎 LUT 或 App GPU）；稳定后删 daemon 的 blindCapture/blindSendLoop。

**右侧补盲定格首帧（2026-12-05 修复）**：两个原因
1. 单路模式下 `BlindShare::submit` 只把该路拷到缓冲**前半段**，而 worker 对"右路"读的是
   后半段（从没更新）→ 右侧永远显示上一帧；改为单路统一读前半段；
2. 引擎 ctl socket 的 `recv` 有 2 秒超时，超时被当成断线关闭连接 → daemon 侧位归零、
   画面停住；改为超时(EAGAIN)继续等，只有对端真关闭才断开；daemon 调试分支补 1 秒保活。
- 新增调试命令 `ctl?cmd=blind_side=0|1|2|3|-1`（-1=跟随转向灯），用于台架验证单路。
- 实测：side=1 左侧蓝框、side=2 右侧橙框，两帧间隔变化 2.5 万像素（不再冻结），
  side=0 窗口隐藏（边框像素 0）。

### GPU 去畸变（2026-12-05，已上车验证）

- daemon 新增 `/blindlut?side=l|r&w=760&h=475`（**按需生成一次**，不是每帧）：
  返回 `BLUT` + w/h + 760×475 的 RGBA8，R,G=源 x（16 位）、B,A=源 y，单位 1/4 px；
- App 新增 `BlindGlView`（GLSurfaceView）：RGB565 帧贴图 + 左右两张 LUT 贴图，
  片元着色器查表得到去畸变画面；窗口显示时刷新 LUT（视角参数改动可生效）；
- 坑：GLSL ES 1.0 里 sampler 不能做三元运算符（`Sampler can't be an l-value`），改 if/else；
  GL 纹理原点在左下，输出 uv 要 `1-y` 翻转；
- 实测（双路 12fps）：App **4%**（原来是 CPU 画 Bitmap）、引擎 **35%**（RGB565 转换仍在引擎）、
  daemon **47%**；无补盲时引擎 1%、App 0%；
- 下一步可把引擎的 RGB565 转换也去掉（发 YUYV，着色器里做 YUV→RGB），引擎可再降到 ~5%。

### 右后视野/左右独立 pitch（2026-12-05）

- daemon 原来只有一个全局 `blind_pitch`，App 配置里的 `blind_pitch_l/r` 被忽略；已改为
  `g_blindPitchL/g_blindPitchR`（-1000=跟随全局），配置键 `blind_pitch_l` / `blind_pitch_r`，
  建 LUT 和 `/blindlut` 都按左右分别取；
- 右后视野偏低（路面顶到画面上沿）：`blind_pitch_r` 12 → **18**，路面收到画面下半部，
  街景/店铺占上部 2/3（LUT 中心源坐标 y: 327→290）；
- 注意：`settings_app.conf` 末尾有 `#sum=crc32(前面所有字节)`，手改配置必须重算校验和，
  否则 daemon 整份忽略、回落默认值（曾因此出现 view=0、pitch 不生效）。

**切回原图鱼眼（2026-12-05）**：用户要求补盲显示原始鱼眼、不做去畸变 → `blind_view=0`。
daemon 的 `/blindlut` 在 view=0 时返回**单位映射表**（源=输出），App 的 GL 着色器照常采样，
等于"原图直出"；以后想恢复去畸变把 `blind_view` 改回 2 即可（LUT 会按需重建）。

**原图映射修正**：`/blindlut` 的 view=0 分支原来写成了"裁剪"（只取源 760×475），
实际应是**整幅 1280×800 等比缩放到输出尺寸**（和 daemon `blindScaleRaw` 一致）。
修正后原图模式显示完整鱼眼（含四角畸变）；换算：sx = x*4*1280/w，sy = y*4*800/h。

### 补盲清晰度 + 引擎零转换（YUYV，2026-12-05）

- **清晰度**：之前引擎把 1280×800 用**最近邻**缩到 760×475 再转 RGB565 → 细节丢、锯齿明显。
  现在改为发**全分辨率 YUYV 原始数据**（单路 1280×800=2MB/帧、双路 4MB/帧，12fps），
  GPU 用双线性采样 + 着色器里做 YUV→RGB → 观感明显更锐（树叶/招牌字/路面纹理）。
  LUT 仍是 760×475（只决定采样坐标），不影响清晰度。
- 协议：`BlindHeader.reserved[0] = 1` 表示 YUYV（0=RGB565 兼容旧 daemon）；
  YUYV 纹理布局：每 4 字节=Y0,U,Y1,V 一个 RGBA texel，宽 640（1280/2），高 800×路数。
- 坑：单路时 pane 偏移必须为 0（`paneOff = (uSide==3) ? pane : 0`），否则 texY 越界 → 花屏。
- 实测 CPU：单路 引擎 **12%** / App 5% / daemon 49%；双路 引擎 **19%** / App 9%
  （改造前双路引擎 35%）。

### 录制掉帧排查（任务 3，2026-12-05）

- U 盘顺序写实测 **3.9 MB/s**（200MB + fsync，即插即用的老 U 盘）；录制实际写 ~0.6-1MB/s，
  理论上还有余量，但余量只有 3 倍左右，清理/缩略图突发时会挤占；
- 温度 61~65.6℃（正常偏高）；摄像头侧 25fps 稳定，recorder fps 在 16~25 之间波动过，
  之后自行恢复到 23-25，和当时的反复重启/写盘突发时间吻合；
- 新增 **health 看门狗**（每 5 秒）：fps<20 时打印 `low fps N, write X MB/s, queue=Q, drops=D`，
  下次现场直接看这行就能区分"U 盘慢"还是"编码器卡"。

**补盲窗口"先黑一下"（2026-12-05 修复）**：根因是 `hideWindow()` 用 `removeView` 把窗口移除，
GLSurfaceView 的 EGL 上下文随之销毁、贴图全丢；再次显示时窗口立刻可见但内容为空 → 黑窗口，
直到重新拉 LUT(2.8MB) + 等到下一帧。
- 改为隐藏时 **保留窗口**：`alpha=0` + `FLAG_NOT_TOUCHABLE`（不销毁上下文/贴图）；
- 显示时清 NOT_TOUCHABLE，先 `alpha=0`，等 GL 画出第一帧（LUT 就绪）再淡入，300ms 兜底；
- LUT 开机预拉（service onCreate），显示时只在后台刷新，旧表继续用，不会白屏。
- 实测连续 2→0→1→0→3 切换，窗口黑像素占比 1~4%（只有黑边，无黑窗口）。

**显示瞬间闪出桌面/胎压（2026-12-05）**：上一版用"alpha=0 再淡入"，透明期用户会看到下面的
桌面（胎压卡）一闪。改为**屏幕外预热**：首次显示时窗口放在 x=-2*width（不透明），
GL 画出第一帧（或 400ms 兜底）再移回保存的位置 —— 全程不透明，既无黑窗也无穿透。
实测连续 0/2/1/3 切换，窗口区域无桌面浅色卡特征像素。

**补盲帧率（2026-12-05）**：12fps 看着卡。限速改成"单路 25ms 间隔（跟摄像头 25fps 同频）、
双路 70ms（约 12.5fps，数据量翻倍）"——注意间隔必须明显小于 40ms，否则会隔帧丢成 12.5fps。
实测：单路 25fps，引擎 25%、App 14%（优化前 21%）；录制 fps 23-26、无低帧告警。
App 侧优化：复用直缓冲 + `glTexSubImage2D`（原来每帧 allocateDirect(2MB)+重建纹理，GC 抖动）。

**左右独立视角模式（2026-12-05）**：新增 `blind_view_l` / `blind_view_r`（-1=跟随全局
`blind_view`）。左后垂直视野小 → 左路改 **原图鱼眼**（`blind_view_l=0`，整幅 1280x800 全给），
上下视野明显变大；右路保持透视（`blind_view=2`、`blind_pitch_r=14`）。
另加 `blind_fov`（水平视场角，0=自动 125/95）：实测加大到 145 会被 LUT 的"坏点回退"逻辑
拉回 ~125，所以垂直取景主要还是靠 pitch/view 调。

### 拖动改视角（真参数，2026-12-05）

补盲窗口里**拖动画面**可以改 yaw/pitch（真正改 LUT 参数，不是平移）：
- 拖动过程用 GPU 平移做即时预览（着色器 `uPan`），松手后才提交；
- 松手 → App 把位移换算成角度（x: 90°/屏宽，y: 70°/屏高），POST
  `/ctl?cmd=blind_view_set,side=l,yaw=-40,pitch=8`（参数必须塞进 cmd 值里，handleCtl 只看 cmd）
  → daemon 改运行时 yaw/pitch 并置 LUT dirty → 下次 `/blindlut` 按新参数重建；
- App 重新拉 LUT、清掉 GPU 平移、把新值写回 `settings_app.conf`（ConfWriter 带校验和），重启后仍生效；
- 长按/双击画面 → 平移复位；拖标题栏仍是移动窗口。
- 拖太远会出现黑楔形（超出镜头覆盖），属正常；需要的话可以按每路限制 yaw/pitch 范围。

**设置页显示拖动后的值（2026-12-05）**：补盲窗口拖动改的是 `blind_yaw_l/r`、`blind_pitch_l/r`
（已实测写入 settings_app.conf，如 yaw_l=-52/pitch_l=10）。设置页原来只在打开时读一次，
现在 `onResume()` 会重新读配置刷新滑杆和度数文字，返回设置页即可看到新值。

### 1.3.9 发版 / 默认配置固化（2026-12-05）

- 新增 `DefaultConfig`：首次启动（配置文件不存在）写入默认配置，值取自 2026-12-05 车上调好的参数：
  bitrate=3000000, seg=60, max_mb=8000, blind_size=2, blind_view=2,
  blind_pitch_l=10, blind_pitch_r=15, blind_roll_l=40, blind_roll_r=-40,
  blind_yaw_l=-52, blind_yaw_r=37, blind_ms=3000, auto_tether=1 等；
- 设置页默认值同步（pitch 10/15、yaw -52/37）；
- 版本 **1.3.9 / vc1428**；产物 `四路记录仪_1.3.9.apk`（sha256 06cc9fb7…c95f），
  `dist_update/version.json` 指向 `dashcam_1.3.9.apk`；
- 首次安装实测：`pm clear` + 卸载重装 → 启动后自动写出默认配置，daemon 读到
  `blindview=2,-52,37`，补盲窗口正常（[截图] 左后盲区）；
  注意首装会弹存储权限，需用户允许（授权后一切正常）。

**"一直显示左后盲区"（2026-12-05）**：是台架调试开关 `blind_side=1`（强制左路）没关，
真实转向状态是 `turn=none`。已复位为 -1（跟随转向灯），并给调试侧位加 **10 分钟自动失效**
（`g_blindSimSetNs`，超时打 `blind sim side expired` 日志），避免以后忘关导致窗口常亮。

**补盲窗口手势（2026-12-05 定稿）**：
- **平时拖动 = 移动窗口**（root 层拖动，画面区域在非调整模式不消费触摸）；
- **双击或长按窗口 = 弹出隐藏菜单**（「复位视角」「完成」）；菜单开着时**拖动 = 改视角**
  （yaw/pitch 写回 daemon 并重建 LUT），点「完成」收起菜单、恢复窗口拖动；
- 「复位视角」把左右拉回默认（l: -34/6，r: 37/15）。

**盲区标签移到左下角（2026-12-05）**：`左后盲区/右后盲区` 原来在左上角挡画面，
改为 `BOTTOM|START` + 8dp 边距；和底部居中的隐藏菜单（复位视角/完成）不冲突。

**内置存储不自动删旧录像（2026-12-05）**：根因是清理只在"磁盘剩余 < max(2GB, 10%)"时才触发，
`max_mb` 配额在空间宽裕时**从不执行**——内置存储的录像会一直涨（车友看到"设置了 8GB 却不删"）。
修复：cleanup 线程每 **5 分钟**兜底跑一次 `cleanupStorage()`（低优先级，nice 19，扫描 ~2ms），
按 `max_mb`（内置）/整盘（U 盘）配额删最旧；日志区分"低空间"和"配额检查"两种触发。
实测：启动即跑一次 `quota base=8000MB ... 目录清理完成（配额检查）`。

**内置存储警告 + U 盘跳过配额检查（2026-12-05）**：
- 5 分钟配额检查只对**内置存储**生效；U 盘配额=整盘，靠低空间触发即可，不额外每 5 分钟扫目录
  （启动那次仍会跑一次，之后跳过）；
- 内置存储模式下，App 每次启动（=开始录像）弹一次警告，10 秒自动关闭：
  「建议改用 U 盘存储 / 内置存储是系统盘，长期高频写入会加速闪存磨损…建议插 U 盘并在
  设置→存储位置切到 U 盘」，带倒计时和「知道了」。

**录制静默停止事故（2026-12-05 15:20）**：车机出现 `fps=0 / cam=init`，daemon 栈停在
`MediaCodec::init`（`openSegment` → `openCodec`）——**media.codec 服务卡死**，编码器创建不出来，
于是 daemon 永远走不到相机订阅。恢复：`kill -9 <media.codec pid>`（init 自动重启）→
`setprop ctl.restart dashcamd` 后 `cam=ok fps=25`。
- 诱因：短时间内多次重启 daemon（每次建 4 个编码器），codec 服务被拖住；
- 已加 `codecwd` 看门狗：`openSegment` 卡在"建编码器"超 8 秒打
  `编码器创建卡住 Xms（media.codec 可能卡死，录像是停的）`，每 10 秒最多一条，便于定位。

**内置存储警告升级为系统悬浮窗（2026-12-05）**：改成和补盲窗口同一套 `TYPE_APPLICATION_OVERLAY`，
不再用 Activity 对话框：
- 640dp 宽深色卡片、橙色 3dp 警告边框、标题 30sp 加粗橙色「⚠ 建议改用 U 盘存储」、
  正文 20sp、行距加大、蓝色大按钮「知道了」；
- **30 秒**倒计时自动关闭，点按钮立即关；
- 只在**内置存储**模式弹（用 U 盘完全不打扰），10 分钟内不重复；
- 旧的对话框版 `StorageWarn` 已删除。

### 1.4.0 发版（2026-12-05，vc1440，组件 1.7.14）

- 修复：内置存储不自动删除旧录像（配额每 5 分钟兜底检查；U 盘不走该检查）；
- 新增：内置存储录像警告改为系统悬浮窗（大字/警告边框/30 秒倒计时）；
- 新增：codec 卡死看门狗（`MediaCodec::init` 卡住超 8s 打日志）；
- 补盲：窗口拖动=移动窗口，双击/长按出菜单后才拖动改视角；标签移到左下角；
- 产物 `四路记录仪_1.4.0.apk`（sha256 598c9413…4d6b），dist_update → dashcam_1.4.0.apk；
- 车上实装：1.4.0/1440，`ver=1.7.14 dsz=655944 rec=1 fps=24 cam=ok writefail=0`。

**"启用失败：代理库写入不完整"事故（2026-12-05 16:11）**：App 的「启用」是**先删掉
/vendor 里全部组件再推送**，这次推 `libevsproxy_preload.so` 连续 3 次校验失败 →
留下空 /vendor：dashcamd、evs_proxy_standalone、preload、rc 全没了 → **录制和 360 全停**。
- 恢复：从仓库 `recorder/build/dashcamd`、`proxy/standalone/build/evs_proxy_standalone`、
  `release/files/*.rc`、`libevsproxy_preload.so` 重新推回，`ctl.start` 拉起两个服务 →
  `ver=1.7.14 dsz=655944 fps=24 cam=ok`；
- 代码改进（保持"先删再推"）：删之前把现有组件备份到 `/data/local/tmp/dashcam_bak/`，
  任何一次推送失败自动 `restoreBackup()` 还原并报错，不会再留下空 /vendor；
- 顺带：飞书 `bot.json` 不知何时被清掉，已重写（并把副本存到 App dir 的 `files/bot/`，
  以后 `bot_config` 能自动恢复），`conf=1 run=1 sup=1 link=1`。

**全新安装「启用失败」根因与修复（2026-12-05 16:35）**：
- 现象：新车上点一键启用 → "代理库写入不完整（重试3次）"，且引擎推送失败被 try/catch 吞掉，报错点被误导向代理库；
- 真因：App 自带 adb 客户端在"一条命令超过一个 WRTE 包"时会丢 OKAY → `Read timed out`（60s）；
  旧的流式 `base64 -d > path` 还会在关连接时**丢掉最后一段**（205560 只到 204314）；
- 修复：组件先由 App 写到自己的外部目录（普通文件写），再用**一条短命令 cp** 进 /vendor 并核对大小；
  另加 /vendor 可写(touch)、剩余空间(≥4MB)预检，引擎推送异常不再被吞；
- 实测（清空 /vendor 模拟新车）：引擎 205560、代理库 188280、录制进程 655944、rc 408/1412 全部一次到位，
  4 秒完成；随后 `ctl install -> OK`，`cam=ok fps=21~25 ver=1.7.14`。

**「部署热点辅助」卡住的真相（2026-12-05 16:38）**：那一步不是显示问题——`tether.dex`
用旧的流式 push 推成了 **0 字节**（3156 → 0），异常被 catch 吞掉，所以只留下进度文字。
改用 `pushViaLocal`（本地落盘 + cp）后实测 `tether.dex -> OK 3156`；
这一步之后流程还有：设置权限 → 校验相机服务配置 → 启动录制进程 → 重启相机引擎 → 自检 → 报"安装完成"。

### 1.4.1（2026-12-05，vc1441）：清理历史遗留

去掉旧"LD_PRELOAD 注入厂商 HAL"方案的残留：
- 不再打包/推送 `libevsproxy_preload.so`、`evs-vendor-fallback.rc`（备用厂商 HAL 服务）；
- 安装（App 的 adb 路径 + daemon 的 `ctl install`）都会顺手 `rm -f` 这两个旧文件，老车升级时自动清掉；
- 组件新旧判断不再比 preload（`psz` 字段保留但不再参与判定）；
- **保留** `evs-service.rc.orig`（"恢复原厂"要用它逐字节还原厂商 rc）。
- APK：5,195,650 字节（去 preload 后小 ~57KB）；产物 `四路记录仪_1.4.1.apk`。

**车友升级后"没有 4G"（2026-12-05 22:23）**：和我们的代码有关。
1.3.9 起把默认配置固化成 `auto_tether=1`（照我车上那套），daemon 的 `autoTetherLoop` 检测到
移动网络且热点未开就会**自动开 WiFi 热点**；部分车型/运营商开热点会把移动数据连接切走或触发
tethering 策略 → 表现为升级后没 4G（我车上碰巧没复现）。
修复（1.4.2）：
- `DefaultConfig` 的 `auto_tether` 改为 **0**；
- daemon 的自动热点循环停用（保留手动 `tether_on/off` 与设置开关，`auto_tether_on` 默认 false）；
- 已受影响的 1.4.0 车友：升级 1.4.2 即恢复（或先在设置里关掉「有移动网络时自动开热点」）。

**一键启用 / 一键还原 与"还原原厂"对齐（2026-12-05 22:47，1.4.3）**：
1.4.0 起启用会装 `/vendor/bin/evs_proxy_standalone` 并把厂商 rc 换成我们的引擎 rc，
但 **adb 回退路径的还原**没管这个引擎（daemon 的 `ctl uninstall` 有）。补齐：
- 一键启用（adb）：先停 dashcamd / vendor.dashcam-engine / vendor.evs-hal-mock，
  再用 APK 里的 `evs-service.rc.orig` **逐字节**还原厂商 rc，然后删组件、装新的（和"还原原厂"同一套前置）；
- 一键还原（adb）：补 `ctl.stop vendor.dashcam-engine` + `rm /vendor/bin/evs_proxy_standalone`，
  还原后 `ctl.start android.hardware.automotive.evs@1.0-service`（原厂服务名）；
- daemon 路径（`ctl install` / `ctl uninstall`）本来就是先 `purgeOurComponents()`，无需改。

**补盲默认关闭（2026-12-05 22:52）**：`BlindSpotService.enabled()` 的默认值 `true → false`，
新车主装好后补盲是**不勾选**状态，需要自己到设置里打开（开关读取的就是这个默认值）。
另：1.4.1/1.4.2/1.4.3 的三个包已撤回，`dist_update` 回到 **1.4.0（vc1440）**；
这几版的代码改动（preload 清理、自动热点关闭、启用/还原对齐）保留在源码里，下次出包一起带。

### 1.4.1（2026-12-05 23:20，vc1441）

- **补盲渲染移出主线程**：读 socket 的线程把帧直接交给 GL 线程（`submit` + `requestRender`），
  主线程只在"切左右路"时更新标签/边框/显示窗口；`hideTask` 改成看 `lastFrameMs`，
  不再每帧 `removeCallbacks`；缓冲改为 GL 上传完成后再归还（回调），并加 scratch 兜底丢帧，
  避免每帧 2MB 分配；
- **补盲默认不勾选**（`blind` 默认 false）；
- **一键启用先完整还原原厂**、**一键还原补上相机引擎的停止与删除**（adb 路径与 daemon 对齐）；
- **清理 preload 注入方案**（不再打包/推送 preload 与备用 HAL rc，安装时顺手删除）；
- 自动热点保持原行为（4G 那次误判已澄清，恢复 daemon 自动开热点 + 默认 `auto_tether=1`）。
- APK 5,199,746 字节，sha256 `c9eca413…f649`。

### 录像「一顿一顿」根因与修复（2026-12-06，1.4.1）

现象：车友反馈录像播放几秒一顿。用自车分段做帧间隔分析（trun 的 sample duration）定位：
1. **主因：编码器码控用了 CBR**。CBR 在 I 帧码率尖峰时会**丢帧**（丢帧位置 100% 对齐关键帧，
   13/15、17/17），文件里留下 80ms 的空洞 → 播放时画面停一下。
   实测：CBR 3Mbps 16~52 次/分钟；CBR 6Mbps 更糟（60 次/分钟）；**改 VBR 后 4 路全部 0 次**，
   1498 帧/59.9s = 25.0fps，四路时长一致（59.92~59.96s）。
2. `dequeueInputBuffer` 只等 20ms，等不到就丢帧 → 改成最多等 3×40ms（也减少了一部分）。
3. fMP4 每个分片都 `patchDuration()`（回文件头改 4 处 4 字节，U 盘随机写）→ 改为只在分段结束补一次；
   stdio 缓冲加到 256KB。
4. 补盲：渲染不再经过主线程（帧直接交 GL 线程、缓冲上传完再归还）；修复缓冲池初始化导致
   首帧全部被丢、窗口不显示的问题；补盲默认不勾选。

**存储提示的触发时机（2026-12-06 15:19）**：原来只在 MainActivity 启动时检查一次，
在设置里改存储不会弹。现在选「内置存储」当下就弹（`SettingsPage` 的 sp_storage 监听里
延迟 900ms 调 `StorageWarnOverlay.show`）；另外修了 `maybeShow` 用不带 ctx 的
`usbPreferred()` 导致新装误报"写内置存储"的问题（改为 `Storage.preference(ctx)`）。

**补盲"横向杂画面"（2026-12-06 18:54）**：车友反馈补盲窗口出现横向杂条，调一下视角就恢复。
原因：渲染器在 LUT（去畸变映射表）还没拉到时**仍然照画**，LUT 纹理里是未初始化数据，
算出来的采样坐标全是垃圾 → 横向杂条；调视角会触发 `loadLuts()` 重拉，所以恢复。
修复：
1. `onDrawFrame` 在 `!lutReady` 时直接返回（不画），并给帧加上字节数校验（尺寸不符就丢）；
2. `loadLuts()` 失败重试 5 次（间隔 700ms）——以前只拉一次，daemon 刚重启/忙时会永久失败。

### 1.4.2（2026-12-06 19:2x，vc1442）

车友反馈三项 + 我们自查一项，一起修：
1. **补盲横向杂画面**：渲染器在 LUT 未拉到时仍绘制（LUT 纹理是未初始化数据→采样坐标全乱）。
   现在 `!lutReady` 不绘制；`loadLuts()` 失败重试 5 次（700ms）；上传前校验帧字节数。
2. **锁车→再上车录制不恢复（状态栏红、继续录制无效，只能重启车机）**：
   下电时 daemon 会释放相机并停引擎，但"上电"和"继续录制"都没有把 `g_camWanted` 复位成 true，
   相机永远不重开。现在：上电（VHAL 轮询 0→非0）和 `ctl resume` 都会重新置位并确保引擎在跑；
   另外加自愈：连续 8 次拿不到 EVS enumerator / 开相机失败 → 重启引擎。
3. **诊断包抓不到 logcat**（daemon 域 SELinux 不让执行 logcat）：daemon 现在把 ALOG* 同时写入
   `/data/local/tmp/dashcamd.log`（500KB 滚动 .1），诊断包直接带上这份日志。
4. `/status` 新增 `cam_paused`（熄屏/下电释放相机时界面不该显示"录制中"）；
   `usbfs` 识别失败回落显示 fuseblk/unknown。

**锁车黑屏后再上车录制起不来（2026-12-06 21:56）**：车友反馈锁车→黑屏→再上车，录制启用不了，
必须重新点"一键启用"（等于重装组件并重启一切）才好。
原因：下电时 daemon 会释放相机（`g_camWanted=false`）并停引擎；上电/继续录制虽然会重新置位（1.4.2），
但如果 VHAL 的电源状态没送出 0→非0 的跳变，或者引擎句柄失效，相机就一直不重开，只能靠重装。
1.4.3 修复：
1. daemon 新增 `ctl cmd=recover`：重新要相机 + 拉引擎 + 清暂停；
2. App `CoreService` 每 12 秒看 `/status`，**屏幕亮着 + 未暂停 + 相机不是 ok** 连续 3 轮就发一次 recover
   （60 秒限一次）；
3. `Remote.setRecording(true)`（点继续录制）3 秒后自检，相机没回来就补一次 recover。

**锁车黑屏后再上车录不起来 = 熄屏释放相机的老坑复现（2026-12-06 22:0x）**：
- 1.2.16（156a098f）当时的结论：**新引擎自己持有相机并分发给 360/录制，daemon 只是订阅者，
  熄屏释放相机没有意义**，录像是否继续由"车机是否还带电"决定 → 删掉了 `if (g_screenOff) wantPause = true`。
- 但 3.0.5（d743b891）又加回"熄屏停止录像并释放相机"，`screenLoop` 里 `g_camWanted.store(!off)`，
  结果锁车（屏幕灭）→ 相机被释放 → 再上车时如果 VHAL 电源跳变没送到，相机永远不重开，
  表现就是"录不了，要点一键启用（重装）才好"。
- 1.4.3 修复：`screenLoop` 里**熄屏只记日志，不再动 g_camWanted**；真正断电（VHAL power off）
  才释放，并由 1.4.2 的上电复位 + 1.4.3 的 recover 看门狗兜底。

**1.4.3 收尾：删掉多余的看门狗（2026-12-06 22:06）**：
根因（熄屏释放相机）修掉之后，1.4.2/1.4.3 临时加的三处自愈是多余的，已删：
- App `CoreService` 的"相机 3 轮不对就 recover"；
- `Remote.setRecording` resume 后 3 秒自检；
- daemon 的"开相机连续 8 次失败重启引擎"。
保留：
- **上电复位**（VHAL 0→非0 时 `g_camWanted=true` + 拉引擎）——这是状态恢复，不是看门狗；
- `ctl cmd=recover` 命令本身（没有自动调用，留作人工/远程急救，比重新点"一键启用"轻）。

**锁车黑屏后再上车录不起来——真正的根因（2026-12-07 08:25，车内复现）**：
现象：锁车（下电）→ 再上车，状态栏红、fps=0、`cam=released cam_paused=1`，必须重装才好。
日志证据：
```
08:22:09 W power off confirmed, stopping recording and evs service
08:22:09 I releasing camera (g_camWanted=false: power off)
08:22:27 W power on (push) -> start EVS HAL eagerly      ← 只拉引擎，没复位 g_camWanted
```
`g_camWanted` 是"想要相机"的总开关，下电时置 false 并释放相机；上电有两条路径：
**VHAL 推送（push，实际最常走）** 和 轮询兜底。1.4.2 只在轮询分支里复了位，
push 分支只 `ctl.start` 引擎，所以相机永远不重开。
修复：push 分支同样 `g_screenOff=false; g_camWanted=true;` 再拉引擎。
实测（1.4.4）：`power on (push) -> ... re-arm camera` → 解锁后 `rec=1 fps=24~25 cam=ok cam_paused=0`，
全程无需任何手动操作。

**彻底删除补盲旧通道（2026-12-07 14:41）**：
旧通道 = daemon 的 `@dashcam_blind` + `blindSendLoop`：逐像素重映射（`blindRemap`）+ RGB565 转换，
每帧 ~1MB 经 socket 发。实测它工作时 `blindTx` 单线程 87%、整机 CPU 134~144%，
车友"偶尔开补盲卡死"就是它（叠加 4 路录制编码，UI/360 一起卡）。
处理：
1. daemon 删除整条旧链路（`blindFromChannel`/`blindRemap`/`blindScaleRaw`/`buildBlindYCurve`/
   `blindSharpen`/`blindCapture`/`blindSendLoop`/`blindServerLoop`/`maybeSendBlind` 及 `@dashcam_blind`），
   约 15.7KB 代码；**保留** `/blindlut`（GPU 去畸变的映射表）和 `blindCtlLoop`（推侧位给引擎）。
2. App 不再回退：`connectAndRead()` 只连 `@dashcam_blind_e`，连不上就等 1 秒重试；宁可不显示也不走旧路。
3. 验证：`/proc/net/unix` 里 `@dashcam_blind` 消失，只剩 `@dashcam_blind_e` / `@dashcam_blind_ctl`；
   打灯补盲正常（app 9%、engine 23%），daemon 657672 字节（原 669320）。

**HTTP 线程崩溃修复（2026-12-07 14:45）**：`httpServerLoop` 每连接一个 detached 线程，
线程创建失败（`pthread_create` EAGAIN）时 `std::thread` 构造抛 `std::system_error`，
没人接 → `std::terminate` → **整个 daemon abort**（12-07 13:42、14:29 各一次，tombstone 指向这里）。
修复：
1. `std::thread` 构造包 try/catch，失败只丢这一条连接并记日志；
2. 线程体内部也包 try/catch（handler 抛异常同样不该带走整个进程）；
3. 并发连接上限 32，超了直接回 `503 Busy` 并关连接。
压测：40 个并发 `/blindlut` → 8 个 503、其余正常，**daemon 存活**，录制 24fps 不受影响。

**删掉"救别人"的看门狗 + 周期性 dumpsys（2026-12-08 17:22，未打包）**：
1. 删除 `vendorRenderWatchdog`：它每 10 秒跑一次 `dumpsys window`（实测单次 1~2 秒
   system_server CPU + 持 WindowManager 锁 1~2 秒）来判断 360 是否在前台，判定"卡死"后
   重启 `evsrenderengine`+`evsapp`；
2. 删除 `boostVendorRenderer`：每 10 秒把厂商 360 渲染进程所有线程 `nice` 提到 **-20**
   （熄屏也提），等于让一个我们控制不了的进程优先级高于 system_server；
3. `waitVendorUiReady` 去掉 dumpsys 兜底，只等代理上报的 `g_vendorEvsClients > 0`。
结果：daemon 658600 → 656240 字节，源码里 **不再有任何 dumpsys 调用**；
上电开相机少等 1~2 秒，也不再周期性按住 system_server 的窗口锁。

**缓冲槽位按不变量定容（2026-12-09 20:15，车上实测）**：
不变量：`daemon 在途 × 40ms ≤ 240ms < hub 的 300ms 强制回收线`；`池(10) ≥ slots + 厂商(2~3) + 采集(1)`。
- SLOTS=8（原）：320ms 超过回收线，且 8+3+1=12 > 10 → 池子超订，实测 `forced` 回收；
- SLOTS=5：200ms 安全，但 60 秒切段边界丢 5 帧（200ms）；
- **SLOTS=6（采用）**：240ms，边界丢 2 帧（80ms），引擎日志 `pool free=6 inflight=4 total=10` 仍有裕量。
同时修掉一个硬编码 bug：`g_freeSlots = {0..7}` 不随 SLOTS 变化，5 槽时会把越界槽位发出去
（日志刷 `no slot buffer`、整帧被丢）。现在由 SLOTS 生成。

**零拷贝尝试被实测否决（2026-12-09 20:26）**：
把 daemon 的 8.2MB/帧 memcpy 去掉、直接对厂商 ion buffer 做转换。结果：
- 零拷贝版：`cpu=100`、`encode:93`、fps 22、RSS 21MB；
- memcpy 版：`cpu=43`、`encode:35`、fps 24~25、RSS 114MB。
原因：厂商 buffer 是 uncached DMA 内存，全景 4 路按行交错（stride 5120B），
逐像素跨行读只有 ~45MB/s；原代码的**顺序 memcpy** 反而是快路径（注释里早已写明）。
结论：这台硬件上"删 memcpy"不是优化。要降 encode CPU 只能走硬件转换
（MediaCodec 输入 Surface 或 VGS），属另一个量级的改造。
最终采用：SLOTS=6 + 线性 memcpy，实测段 1498 帧/59.92s/25.0fps/0 长间隔。

**第一批优化（2026-12-09 20:45，已上车）**：
1. **删 `engineKeepAliveLoop`**：引擎是 init 服务，崩溃由 init 重启；上电/ctl recover 已显式 ctl.start，
   daemon 不再重复监管（少一个 15 秒一次、约 4 次/分钟的空转线程）。
2. **补盲降采样 2:1**（引擎 BlindShare）：单路 1280×800 → **640×400（512KB）**，双路 1MB；
   采集线程的拷贝量减半、走线带宽减半；App 的 shader 改为按实际帧宽算配对（`uSrcW`），
   上传不再硬编码 640。窗口 760×475，画质轻微变软但可接受。
3. **App 的 LUT 磁盘缓存**：按 `/status` 的 `blindview=` 做指纹，参数没变直接用盘上的表，
   不再让 daemon 重建（实测：`blind LUT from cache`，daemon 侧重建次数 0；以前一次显示可能要重建 1~16 次，
   每次 350~480ms CPU）。

**补盲降采样撤回（2026-12-09 20:56）**：640×400 实测**太糊**（窗口最大 900×562，放大后更糊），
用户否决。补盲回到 1280×800 全分辨率；App 侧的 shader 自适应（uSrcW）保留（对任何分辨率都正确）。
降采样本来是为省带宽，但补盲不是卡死的主因（主因是缓冲池超订 + dumpsys/-20），不值得用画质换。

**1.4.5 代码评审与修复（2026-12-10，未出包）**：
1. **修 LUT 缓存指纹（功能回归）**：`/status` 新增
   `blindlutkey=v1,<viewL>,<yawL>,<pitchL>,<rollL>,<viewR>,<yawR>,<pitchR>,<rollR>`，
   App 改用这一行做缓存 key。原来用 `blindview=` 行做指纹，它只有全局 pitch、没有 per-side
   pitch/roll，而 UI 拖动发的就是 `blind_view_set,side=l,yaw=…,pitch=…`：只纵向调视角时
   指纹不变 → 命中旧表，**调了等于没调**。旧 daemon 没有这行时 App 直接不用缓存（宁可重建）。
   缓存写入改为 bin/key 各自 `tmp → rename`、key 最后落盘，掉电最坏只是回源重建。
2. **槽位注释与不变量对齐**：写清 8/5/6 三种取值的实测代价；6 槽 = 240ms、6+3+1 正好占满池 10，
   并注明这就是最终取 6（不是 5）的理由。改 SLOTS 要同时复算两条不变量。
3. **`encprobe` 收进编译开关**：改为 `#ifdef DASHCAM_ENABLE_ENCPROBE`（默认不编进发布版），
   补 `ANativeWindow_release`（原来每次探测漏一个窗口引用），颜色格式改具名常量。
   注：`/ctl` 一直有 token 校验（`isCtl` 分支 403），此前评审里"`/ctl` 无 token"的说法不成立。
4. **`waitVendorUiReady`** 去掉已无用的 `minSec` 形参（4 处调用同步改），并在注释里写明
   "没有厂商客户端时会等满 maxSec" 是有意的时间上限。
5. **删死代码** `readProcCpuTicks`；`g_selfHealCount` 保留并注明恒 0，只因 `selfheal=`
   仍被 feishu-bot 和 `tools/monitor_run.py` 解析，删字段会打断监控契约。
6. **修正本文两处事实错误**：daemon 体积 `655360` → `656240`；"15 次/分钟" → "15 秒一次（4 次/分钟）"。
7. **BlindGlView**：删掉 `panes > 0` 永真分支；LUT 源坐标系常量具名（1280×800，按 CAM_W×CAM_H
   固定、与帧分辨率无关）；上传注释改为"引擎给 1280×800 全分辨率"（2:1 降采样已撤回）。
8. **待办（出下一版 APK 时做）**：`dist_update/version.json` 的 1.4.5 说明把 1.4.3/1.4.4 的改动
   也算在 1.4.5 名下，需要按实际 diff 重写。本次只改代码/文档、没有 bump 版本号、没有出包，
   所以没有动 `dist_update/`。

**上电边沿引擎兜底（2026-12-10，未出包）**：
> 对应 `docs/review-1.4.5-2026-12-10.md` 待办第 4 条。
1. **缺口**：`engineKeepAliveLoop` 删掉后，引擎只在下两类时机被 `ctl.start`：
   上电边沿（VHAL 推送 + 轮询两条分支）、`ctl resume/recover/evs_start`。而**下电时
   `powerOffLoop` 自己会 `ctl.stop` 引擎**，所以"停了之后没人 start"是一种没有兜底的状态：上电
   那一刻 daemon 正好不在（被杀/重启中）、或 VHAL 电源值没发生 `0 -> 非0` 跳变，就永远没人拉它回来
   —— 表现为 360 黑屏 + 录不了，只能重装才好。
2. **修法**：`powerOffLoop` 里每 **60 秒**调一次 `ensureEngineAlive()`。复用既有的电源线程，
   **不新开线程**：引擎正常时只多一次 `getprop`，只有确实不在时才 fork 一次 `setprop ctl.start`。
   判定条件（全满足才动手）：电源非 0（下电状态本来就该停）、服务名是我们的引擎
   （`evsService()`，老部署/已还原原厂时是厂商 HAL，不管）、`/vendor/bin/evs_proxy_standalone`
   存在（排除卸载与 purge 窗口）、`init.svc` 是 stopped/disabled 类状态（`running`/`starting`/
   `restarting` 都不碰）。
3. **为什么不放 App 侧**：App 只能用 adb 敲 `getprop`，慢且依赖 adbd；daemon 本来就在电源线程里
   1 秒一跳、已经持有 `g_powerMode`，判断的是同一份状态。两边都放会出现两个"所有者"互相打架
   （卸载流程要故意停引擎），所以只加一处。
4. **为什么不算"看门狗回归"**：不 `dumpsys`、不碰厂商进程、不 `nice -20`（就是上面删掉的三样），
   引擎 `running` 时零副作用；60 秒一次 `getprop` 是既有线程里的一次子进程，不是新线程。
5. **仍然覆盖不到**：VHAL 电源属性整体读不到时 `g_powerMode` 恒 0，兜底不激活。但那种情况下
   `powerOffLoop` 也不会去停引擎，不会产生"停了没人拉"的状态，所以不额外处理。
6. **验证**：`recorder/build.sh`（仓库内 `.carlibs` 的 VHAL stub）编译通过、无新增告警；
   daemon `654032 → 655824`（+1792 字节）。**未实车验证**：需要确认上电后断掉引擎
   （`setprop ctl.stop vendor.dashcam-engine`）时 daemon 会在 60 秒内把它拉回来、360 恢复。
   注：本文上面的 `656240` 是 1.4.5 出包时那个二进制；评审修复 `5969df97` 删了死代码之后，
   同一份源码编出来是 `654032`。

**编码器配置收成一处（2026-12-10，未出包）**：
> 对应 `docs/review-1.4.5-2026-12-10.md` 待办第 3 条。
1. **问题**：AVC 编码器格式以前在 **6 处**各写一遍 —— 录制的高级/最小两套、导出的两套、
   `/ctl encprobe`、`tools/surfacetest`；而且 surfacetest 把几何和码率写死成自己那套
   （1280×800 / 3Mbps）。重复本身不致命，**致命的是诊断口和实际录制用的不是同一套参数**
   —— 那种"诊断说 OK、线上却不是这样"的结论比没有诊断更糟。
2. **`recorder/videoenc.h`（新）**：全仓库唯一的编码器格式定义 —— 通道几何
   （`kChannelW/kChannelH` = 1280×800）、颜色格式常量（NV12 / Surface / 不设）、
   `kBitrateModeVbr`，以及 `videoenc::format(w, h, bitrate, fps, gopSec, colorFmt, vbr)`。
   录制（`openCodecOnce`）、导出（`expEncOpen`）、`/ctl encprobe`、`tools/surfacetest` 全部走它；
   `dashcamd.cpp` 的 `CH_W/CH_H` 改成引用同一组常量（`#define` → `constexpr`，用法不变）。
3. **顺手消掉的重复与注释漂移**（都是搬代码时看见的，不是新发现的 bug）：
   - 录制/导出的"高级参数失败就退回最小参数"各自复制了整段，改成 2 次循环；
   - 导出那段注释写"有些编码器不认这些高级参数"，但它的两次尝试**参数完全一样**
     （导出本来就没设高级参数），实际是"VPU 忙时重建编码器重试"，注释改正；
   - 录制路径的注释和日志都写着 **"CBR"**，代码设的却是 `BITRATE_MODE=1`（VBR）——
     两处都改成 VBR，并注明 **CBR(2) 才是一开就丢 ~5% 帧的那个**（NEXT.md 导出章节的结论）。
     编码器参数一个都没变，只是说法对齐了事实。
4. **`tools/surfacetest`**：源码改成薄壳（3 段探测收成 1 个 `probe()`，走同一头文件），
   **编译产物从仓库移除**，改由 `tools/build-surfacetest.sh` 现场编到 `tools/build/`（已忽略）。
   它的独立价值保留：daemon 起不来（或正在装/卸组件）时也能探编码器。
5. **验证**：`recorder/build.sh` 通过，告警 **15 → 15（无新增）**，daemon `655824 → 655840`；
   `-DDASHCAM_ENABLE_ENCPROBE` 路径 `-fsyntax-only` 通过；
   `tools/build-surfacetest.sh` 产出 aarch64 PIE（10768 字节，`-lmediandk -landroid`）。
   **未实车验证**：参数是同一批 key/value、同一组数值，只是搬了位置；上实车录一段 + 导出一段
   就能确认（导出会走 `expEncOpen`，录制日志应打 `VBR ... kbps`）。

**daemon 结构整理：init 服务控制与系统读取收口（2026-12-10，未出包）**：
> 来自 `docs/design-review-engine-daemon.md` 的建议 1 与 4。**只做结构，行为逐条对照过，未实车验证。**
1. **`recorder/initsvc.h/.cpp`（新）**：`setprop ctl.*` / `getprop init.svc.*` 的唯一入口。
   接口只有四个动作（`state/start/stop/restart`）加一个引擎服务名解析（缓存语义与老 `evsService()` 一致）。
   **"该不该动"留在调用方** —— 例如上电兜底的三个条件（电源非 0、是我们的引擎、二进制存在）仍在
   `ensureEngineAlive()` 里，模块本身不做业务判断。
   替换掉 19 处散落拼接（start 7 / stop 9 / restart 3），删掉 `evsService()` 和上一轮临时加的 `initSvcState()`。
   为什么值得收：删掉 `engineKeepAliveLoop` 之后出现的"引擎被停了没人拉回来"，就是这个形状的必然结果
   —— 没有任何一处能回答"引擎现在该不该活着"。
2. **`recorder/sysprobe.h/.cpp`（新）**：`/proc/<pid>/stat`、`/proc/stat`、`/proc/self/task/*`、
   `/sys/class/backlight/*` 的读取入口。**判定逻辑留在 daemon**（CPU 百分比怎么算、屏幕文件多久算新鲜）。
   为什么值得收：这些读取以前散在 5 处 `fopen`/`opendir`，导致"CPU 统计""屏幕状态"这类纯逻辑
   没法在宿主机上测 —— 这是让 daemon 有可能被测试的第一步。
3. **验证**：`recorder/build.sh` 通过，告警 **15 → 15（无新增）**；daemon `655840 → 666992`（+11,152，
   `std::function`/`mutex` 抽象的代价）。替换是逐条对照的：同一条 `setprop` 命令、同一个服务名解析规则；
   但 **`setprop` 这条路只有实车能验证**（起停引擎、重新上电兜底）。

**补盲协议单一来源 + 引擎 Backend 收紧（2026-12-10，未出包）**：
> 来自 `docs/design-review-engine-daemon.md` 的建议 3 与 5。
1. **补盲帧头只有一个来源**：新增 `protocols/blind_proto.json`，`tools/gen-blind-proto.py` 生成
   `protocols/blind_proto.h`（引擎）与 `player/src/com/dashcam/viewer/BlindProto.java`（App）。
   生成结果入库，**构建不依赖 python**；改协议先改 json 再跑脚本（幂等）。
   原来 20 字节头 + magic `'DBL1'` 在 `BlindShare.h` 和 `BlindSpotService.java` **各写一份**，
   和"编码器配置 6 份副本"是同一个病，只是跨了语言。生成的头文件带 `static_assert` 校验
   `sizeof(Header)==20` 与每个字段偏移，编译器会替我们守着。
   顺带把 `reserved[0]` 的语义写进协议（0=RGB565 1=YUYV，引擎实际发的是 YUYV）——
   App 原本就在读这个字节，但协议里没有它的名字。
2. **引擎 Backend 的两处收紧**（`proxy/include/Backend.h`）：
   - `restartCameraStream()` 从 `bool` 改成 `enum class Restart { kOk, kUnsupported, kFailed }`。
     旧接口把"后端没有这个能力"和"试了但失败"压成同一个 `false`，调用方只能记一句含糊日志；
     现在 `ProxyCamera` 对两者分别处置（`kFailed` 才值得退到重开相机）。
   - Backend.h 注释里那条"整个进程只应打开一台后端相机（厂商 HAL 是单消费者）"变成**可观测告警**
     （`ProxyEnumerator.cpp` 的 `admitBackendCamera`）：出现第二个相机 id 时打 ALOGW、把两个 id 都写进
     日志，但**仍然放行**。
     为什么只告警不硬拦：`docs/B3-proxy-hal.md:87` 实测 `getCameraList` 有 **3 个 id**
     （`avm`/`apa`/`rvc`，同一物理源的不同视图），厂商 360 可能在倒车等场景换 id；硬拦会让第二个 id
     拿不到相机 —— **360 黑屏比"两边互踢"更糟**。要真硬拦，得先在车上确认 360 会不会换 id。
3. **验证**：`proxy/standalone/build.sh` 通过（引擎 205,560 → 208,480 字节）；
   Java 全量 `javac` 通过（含 Flyme stub，0 错误）；`gen-blind-proto.py` 连跑两次输出一致。
   **未实车验证**：协议字段、`reserved[0]` 语义、单消费者令牌都没改正常路径的行为，
   但补盲和软恢复只有实车能确认。

> **注意**：这些结构改动比已发布的 1.4.6 晚。`四路记录仪_1.4.6.apk` 里的 daemon（655,840 / `1.7.15`）
> 和引擎（205,560）都是**重构前**的构建；仓库里的 `player/assets/*` 也仍是 1.4.6 那两个二进制。
> 因为 daemon 二进制变了，`DASHCAM_VER` 跟着 **1.7.15 → 1.7.16**（否则两个不同的 daemon 又都自称同一版）。
> 下次出包时 `player/build.sh` 会自动把它们换成新构建（daemon 666,992 / 引擎 208,480）——
> 那时才需要重新验收。

**实测：4 路编码掉到了「软件编码」上（2026-12-10 车内追查）**：
> 起因是装 1.4.8 后看整机负载：`syscpu=87~95`，daemon 只占 ~40%。查下去发现大头不在我们进程里。
1. **现象**：`top` 里 `media.swcodec` 持续 **250~320% CPU**，进程内有 8 个 `c2.android.avc.encoder`
   线程（4 路 × 2）—— 4 路录制掉到了 AOSP **软件** H.264 编码；厂商硬编进程
   `media.codec hw/...omx@1.0-service` 反而只有 ~10~30%。
2. **什么时候掉的**：`dumpsys media.metrics` 里有全部编解码会话（按关闭时刻记录）。
   11:43（开机）~11:54 之间是 **45 个 60 秒的 `OMX.hantro.video.encoder.avc` 会话**（= 11 个分段全是硬编）；
   11:54「一键启用」重启 daemon 之后变成 **35 个 `c2.android.avc.encoder` 会话**（软编），
   并且**每次切段都会先尝试硬编、几毫秒内失败**（94 个 lifetime < 20ms 的 hw 会话）再回退软编。
   → **硬编本身没坏，是组件更新那次 daemon 被 `ctl.stop` 掐断后，Hantro OMX 核的实例记账卡住了。**
3. **确认工具**：`tools/codectell`（`createEncoderByType` + `getName`）返回 `c2.android.avc.encoder`；
   按名建 `OMX.hantro.video.encoder.avc` 报
   `Hantro_omx_core: Max instances of component ... already created`（`0x80001000 InsufficientResources`）。
   连新写的一次性探针（连续建 6 个硬编实例）也是 **0/6** 成功 —— 不是"被别的应用占着"，
   是**核里的实例计数没释放**。
4. **重启 `vendor.media.omx` 有效但不持久**：`setprop ctl.restart vendor.media.omx` 清掉记账后，
   紧接着那一段 `syscpu` 从 **92% 掉到 38%**（4 路回到硬编，约省 2.5 个核）；
   但一两个分段周期后又退回软编（每次切段 `openSegment()` 都会 `closeEncoders()`，见下）。
5. **根因假设（待实车确认）**：`openSegment()` 每个分段都 `closeEncoders()` → 重开。
   正常关闭时核会正常释放；但 **客户端被 `ctl.stop`/崩溃掐断时**，Hantro 核不回收那几个实例槽位，
   之后所有 `create` 都返回 InsufficientResources，只能落软件编码。
   所以"一键启用/组件更新"这类**在录制中掐断 daemon** 的动作，会把车永久留在软编上。
6. **影响**：6 核里约 2.5~3 核被软编吃掉（`syscpu 87~95`）；daemon 侧表现为
   **每 ~5 秒一次 `queue full -> recycled oldest frame`**（编码线程被饿，池子顶满，丢最旧帧）。
   `fps` 仍 25、`rec=1`、USB 分段正常写入 —— 录制没坏，但机器很满。
7. **要做的**：
   - **马上**：重启车机（清 Hantro 核状态），确认 4 路回到 `OMX.hantro`（`syscpu` 应 ≈38~45%）。
   - **安装器**（`Installer` / `/ctl install`）：停止 daemon 之后、重新拉起之前，加一步
     `setprop ctl.restart vendor.media.omx`，或者干脆"停 daemon → 重启 OMX → 启 daemon"，
     避免把车留在软编上。
   - **daemon**：评估切段时不 `closeEncoders()`（4 个编码器常开，只换输出文件），
     既省掉每分钟一次的开关开销，也把"被掐断时漏实例"的窗口缩到只发生在真正暂停/退出时。

工具：`tools/codectell.cpp` + `tools/build-codectell.sh`（产物 `tools/build/`，不入库）。

**修掉「每段重开编码器」→ 4 路回到硬编（2026-12-10 12:30，车内实测）**：
> 接上面那条追查。根因不是"硬编坏了"，是**分段边界关→立刻开**的竞态，加上厂商 OMX 核不回收
> 失败实例的槽位，一层层把硬编饿死。
1. **改法**：`openSegment()` 不再 `closeEncoders()`，改成只关输出的 `closeSegmentOutputs()`
   （fmp4 writer + 文件句柄）；编码器**只在第一次、暂停/导出让出、进程退出时**才真正释放
   （`closeCodecs()`）。循环里 `openCodec()` 也加了 `if (codec == nullptr)`。
2. **为什么这样就行**：硬编实例一旦拿到就一直留着，分段只是换输出文件 —— 厂商核没有机会在
   "刚关还没释放"的窗口里被要求创建，报 `InsufficientResources` → 退软编的链条从源头断了；
   顺带省掉每分钟 4 次编码器开关的开销。
3. **实测对比**（同一辆车、同一路况，车内）：

   | 指标 | 修前 | 修后 |
   |---|---|---|
   | `syscpu`（整机） | **91~92%** | **30~36%** |
   | `media.swcodec` | 300~389% | **0（从 top 里消失）** |
   | `media.codec`（硬编 OMX） | ~30% | 31~32% |
   | daemon `cpu` | 40~48% | 43~45% |
   | 帧耗时（`avg frame`） | 19~21ms | **6ms** |
   | `queue full -> recycled` | 每 ~5 秒一次 | 启动后共 2 次，之后为 0 |
   | 分段写入 | 正常 | 正常（每分钟一个，约 18.8MB） |

4. **怎么确认编码器没再重开**：daemon 日志里 `H.264 Baseline` 那 4 行只在启动时出现一次
   （12:27:xx），之后每分钟的 `new segment` 没有再打新的编码器行；`media.codec`（硬编进程）
   稳定在 ~32%，`media.swcodec` 不再增长。
5. **留个心**：`/vendor/bin/dashcamd` 现在是我手动推的 **667,104 字节 / 1.7.17**，
   而 APK 1.4.8 里带的还是 666,992（没有这个修复）。**所以下一版 APK 必须带上新 daemon**，
   否则在车机上点一次「一键启用」就会把这个修复覆盖回去（组件新旧按字节数判定，会提示更新）。

**让出编码器之后要清 OMX 记账（2026-12-10 12:42，车内验证）**：
> 接上一条"编码器常开"。切段不再关编码器之后，还有几条路径会真的全释放：
> 暂停（`/ctl pause`）、导出（`g_exportHold`）、下电。车内实测这些路径回来后会掉到软编。
1. **现场**：`/ctl pause` → 日志 `paused -> encoders released`，编码器确实释放了（`media.codec` 归零、
   `syscpu` 92%→19%）；但 `/ctl resume` 之后 **4 路全变成 `c2.android`（软件编码）**，
   `media.swcodec` 254~283%、`syscpu 73%` —— 硬编实例拿不回来。
2. **原因**：Hantro OMX 核在客户端 `stop/delete` 之后有时不回收实例槽位；下一次 create 就报
   `InsufficientResources`，MediaCodec 静默退到 `c2.android.avc.encoder`。
   探针 `tools/codectell` 在"刚重启 OMX 服务"时能建满 4 个硬编实例 —— 槽位是记账问题，不是能力问题。
3. **修法**：`closeCodecs()`（**全部**释放那条路径）在释放完之后
   `setprop ctl.restart vendor.media.omx` 并等 500ms，把核的实例记账清零；下次打开就能重新拿到硬编。
   **只在这一条路径做**：单路 stall 回收时另外 3 路还在用硬编，重启会把它们一起带掉。
4. **另外加了一条日志**：编码器打开后打印 `component=OMX.hantro.video.encoder.avc` 或
   `c2.android.avc.encoder`，如果是软的还会打一条 `ALOGW ... is SOFTWARE`。
   以前掉到软编**从 /status 完全看不出来**，只能靠 `top` 看 media.swcodec —— 这就是它悄悄发生了一整天的原因。
5. **实测（daemon 1.7.18）**：
   - `pause → resume`：日志 4 条全是 `component=OMX.hantro...`，`media.codec` ~32%、`swcodec` 0、`syscpu 38%`；
   - 引擎被 `ctl.stop` 后：12 秒内 `ensureEngineAlive` 拉回（日志 `boot-edge fallback`），
     恢复后 `rec=1 fps=25 cam=ok`，编码器仍是 4 路硬编。
6. **顺带发现一个和编码器无关的 bug**：`/export`（区间导出到手机）现在**对所有 fMP4 分段都失败** ——
   `findSegmentH264()` 只匹配 `.h264` 文件，而录制早就默认写 `.mp4` 了（`g_fmp4Enabled=true`）。
   实测报错：`找不到 20261210_124031 的rear录像`（文件明明在，是 `_rear_29947960.mp4`）。
   这个功能 1.10.0 上线时大概是用当时还存在的旧 `.h264` 分段测的。**待修**：让导出能读 fMP4
   （解析 `moof/trun` 取样本、AVCC→Annex-B），或者导出前先转一份临时 .h264。

**编码器降级：整体复位 + 软编上限（2026-12-10 晚，daemon 1.7.19）**：
> 源自 19:47 那次车机卡死。根因链：19:28 daemon 在 `fmp4::Writer::flushFragment()` 里
> `vector::insert` 抛 `bad_alloc` → encode 线程没人接 → SIGABRT（tombstone_30）→ init 重启 daemon；
> 之后写入掉到 0.48MB/s、单路 stall 回收时硬编实例拿不到 → 3 路掉软编（`media.swcodec` 138~300%）
> → 19:46 打转向灯开补盲（再加一点负载）→ 19:48 App 主线程在 `epoll_wait` 空转却 5 秒抢不到 CPU，
> 被判 ANR（`Input dispatching timed out`）、系统杀掉 App。**补盲不是根因，是最后一根稻草。**
1. **`bad_alloc` 不再杀进程**：`encodeLoop` 的整轮循环包了 `try/catch(std::exception)`，
   任何异常只丢这一轮、记日志、200ms 后继续 —— 和 1.4.3 修过的「HTTP 线程异常带走整个进程」同一类病。
2. **一掉软编就整体复位**（`recoverHwEncoders()`）：关掉全部编码器 → `setprop ctl.restart vendor.media.omx`
   → 等 800ms → 4 路全部重开。只在 encodeLoop（单线程喂 4 路）里调用，所以关全部是安全的；
   限频 30 秒、连续最多 3 次。
3. **软编上限 `kMaxSoftChannels = 2`**：复位后还拿不到硬编时，最多只允许 2 路软编，其余通道
   **暂停录制**（30 秒后重试）。理由：4 路 1280×800@25 软编要 2.5~3 个核，会把 UI 拖到 ANR；
   少录两路比整车卡死可接受。
4. **`/status` 新增 `enc=`**：`hw` / `swN` / `none`。以前"掉软编"只有 `top` 里看 `media.swcodec` 才知道，
   App/飞书完全看不见 —— 这次能在状态里直接发现降级。
5. **实测（1.7.19，车内）**：`enc=hw` 正常；录制中 `ctl.restart vendor.media.omx` 模拟厂商抖动，
   4 路 stall 回收后**全部重新拿到硬编**（没有触发复位，因为单路重开就成功了）；
   `enc=hw` 持续，fps 24~25。**"强制掉软编 → 触发整体复位"这条路还没在车上复现过**，留待观察。

**调度器：6 个周期线程合成 1 个（2026-12-11 凌晨，daemon 1.7.22）**：
> 目标还是"停车能睡"。1.4.14 只是把每个固定节拍改小（8 次/秒 → 0.6 次/秒），
> 这一版把结构改对：**一个线程睡到最近的截止点**，不再"每个检查一个线程各自 sleep"。
1. `schedulerLoop()`：任务表 `power/screen/heartbeat/health/cpu/cleanup`，每个任务只声明
   **最大陈旧时间**（active/idle 两档）；每轮算最近到期任务 → `usleep` 到那一刻 → 跑到期任务。
   空闲时整体约 **0.1 次唤醒/秒**。
2. `cleanup` 要扫上千个目录项（可能几秒），到点丢给独立线程跑 —— 合成单线程后它原来会堵住
   电源/屏幕检测。
3. **删掉 `frameWatchdog`**（它原来每 3 秒醒一次只做两件事）：
   - 待机→唤醒检测（BOOTTIME/MONOTONIC 漂移）搬进送帧回调 —— 帧本来就在来，顺手比时钟，**零额外唤醒**；
   - "15 秒没画面"日志并进 `healthTick`；
   - 保留醒来后 25 秒不碰相机的宽限。
4. 未验证：明天上车（推送 / 停车录制 / 调度器）一起验。
