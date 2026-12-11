# 参与贡献

这个项目是"在一台具体车型的车机上跑通"的逆向/嵌入式工程，改动之前请先读这两份：

- `README.md` —— 整体结构和免责声明
- `docs/drive-track-engine.md` —— 这一年踩过的坑，很多"看起来多余"的代码都在里面解释了原因

## 提交前

1. **别提交任何厂商文件**：从车机里抠出来的 `.so`、标定文件、ota 包、日志都不要进仓库；
2. **别提交密钥/口令**：签名 keystore、token、内网地址一律用环境变量或占位符；
3. **二进制不进仓库**：编译产物放 `build/`（已在 `.gitignore`）；
4. 代码注释用中文没问题（维护者都是中文），但**解释"为什么"**比"是什么"重要 —— 这个仓库的注释风格就是按这个来的。

## 改完自测

```bash
./recorder/build.sh          # 守护进程能编译
./proxy/standalone/build.sh  # 引擎能编译
cd player && ./build.sh      # App 能打包
```

涉及录制/编码的改动，最好在真车上确认 `/status` 的 `fps=`、`enc=`、`syscpu=` 没有退化：
`fps` 应该稳定在 25、`enc=hw`（掉成 `swN` 说明拿到软件编码了）。

## 提交信息

一行说清"改了什么 + 为什么"，例如：

```
daemon 1.7.20：修 dmabuf 每帧漏一个 VMA 的映射泄漏

mmap 长度是 frameSize+64（厂商帧头），munmap 只给了 frameSize，
而 frameSize 正好页对齐 -> 每帧漏 1 个 VMA，43 分钟耗尽 vm.max_map_count。
```

## 兼容性

目前只在**领克 06 EMP / DHU615G / Android 11** 上验证过。其它车型（极氪、其它 ECARX 车机）
的 EVS HAL、VHAL 属性 ID、OMX 组件名都可能不同 —— 这类改动请把差异做成可配置，别写死。
