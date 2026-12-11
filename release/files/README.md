# init 服务与部署脚本

| 文件 | 用途 |
|---|---|
| `evs-engine.rc` | 引擎服务 `vendor.dashcam-engine`（我们的 EVS 代理） |
| `dashcamd.rc` | 录制守护进程 `dashcamd` |
| `evs-vendor-fallback.rc` | 回退服务 `vendor.evs-hal-mock`（引擎不可用时保底） |
| `dashcam-engine-watchdog.sh` | 引擎自愈脚本（可选） |
| `patch_rc.sh` | 把上面这些写进 `/vendor/etc/init/` 并修复 SELinux 上下文 |

`evs-service.rc.orig`（车机原厂的 EVS 服务定义）不随仓库分发：安装脚本会在替换前
从 `/vendor/etc/init/` 备份一份到 App 私有目录，卸载时还原。
