package com.dashcam.viewer;

import android.content.Context;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/**
 * 一键启用/恢复：通过本机 adbd（root shell）把代理 HAL 与录制进程装到 /vendor。
 * 不需要电脑。
 */
final class Installer {
    private static final String TAG = "DashCamInstall";

    static final String RC = "/vendor/etc/init/android.hardware.automotive.evs@1.0-service.rc";
    /** 录制进程的 init 服务定义（3.5 起由 init 拉起，不再依赖 adbd） */
    static final String RC_DAEMON = "/vendor/etc/init/dashcamd.rc";
    /** root 侧开热点用的小工具（dashcamd 以 root 跑 app_process 调它） */
    static final String TETHER_DEX = "/data/local/tmp/dashcam_tether.dex";
    /** 相机引擎（独立进程，360 和录制都从它取图；不进 /vendor 就还是旧版） */
    static final String ENGINE = "/vendor/bin/evs_proxy_standalone";
    static final String DAEMON = "/vendor/bin/dashcamd";
    /** 升级前的组件备份（推失败时还原，避免空 /vendor） */
    static final String BAK_DIR = "/data/local/tmp/dashcam_bak";

    interface Progress {
        void onStep(String text);
    }

    /** 最近一次带 Context 的调用（走 daemon 的 HTTP 需要 token） */
    private static android.content.Context lastCtx;

    private Installer() {}

    /** 是否已启用 */
    /** 车机上的组件是否比 APK 自带的旧（大小不一致即认为需要重新启用） */
    static boolean componentStale(android.content.Context ctx) {
        long d1 = assetSize(ctx, "dashcamd");

        long d3 = assetSize(ctx, "dashcamd.rc");
        if (d1 <= 0) return false;
        // 快路径：daemon 在 /status 里报了自己和另外两个组件的大小，不用连 adb
        String st = Remote.statusText(ctx);
        if (st != null && st.contains("dsz=")) {
            long f1 = field(st, "dsz="), f3 = field(st, "rsz=");
            Log.i(TAG, "component size apk=" + d1 + "/" + d3 + " dev(status)=" + f1 + "/" + f3);
            if (f1 <= 0) return false;
            if (f3 <= 0) return true;                  // 老版本没有 init 服务定义
            return d1 != f1 || (d3 > 0 && d3 != f3);
        }
        Adb adb = new Adb();
        try {
            adb.connect();
            long f1 = fileSize(adb, DAEMON);
            long f3 = fileSize(adb, RC_DAEMON);
            Log.i(TAG, "component size apk=" + d1 + "/" + d3 + " dev=" + f1 + "/" + f3);
            if (f1 <= 0) return false;
            // 老版本没有 init 服务定义：也算需要更新（3.5 起录制由 init 拉起）
            if (f3 <= 0) return true;
            return d1 != f1 || (d3 > 0 && d3 != f3);
        } catch (Exception e) {
            return false;
        } finally {
            adb.close();
        }
    }

    static long assetSizeOf(android.content.Context ctx, String name) {
        return assetSize(ctx, name);
    }

    private static long assetSize(android.content.Context ctx, String name) {
        try (java.io.InputStream in = ctx.getAssets().open(name)) {
            long total = 0;
            byte[] b = new byte[8192];
            int n;
            while ((n = in.read(b)) > 0) total += n;
            return total;
        } catch (Exception e) {
            return -1;
        }
    }

    /** 推送失败时从备份还原组件（保持"先删再推"的干净安装，又不至于把车机弄瘫） */
    private static void restoreBackup(Adb adb) {
        try {
            adb.exec("if [ -d " + BAK_DIR + " ]; then "
                    + "cp -f " + BAK_DIR + "/dashcamd " + DAEMON + " 2>/dev/null; "
                    + "cp -f " + BAK_DIR + "/evs_proxy_standalone " + ENGINE + " 2>/dev/null; "
                    + "cp -f " + BAK_DIR + "/dashcamd.rc " + RC_DAEMON + " 2>/dev/null; "
                    + "cp -f " + BAK_DIR + "/android.hardware.automotive.evs@1.0-service.rc " + RC + " 2>/dev/null; "
                    + "chmod 755 " + DAEMON + " " + ENGINE + " 2>/dev/null; "
                    + "chmod 644 " + RC_DAEMON + " " + RC + " 2>/dev/null; "
                    + "restorecon -R /vendor/bin /vendor/lib64 /vendor/etc/init 2>/dev/null; "
                    + "echo RESTORED; fi");
        } catch (Exception e) {
            Log.w(TAG, "restoreBackup failed: " + e);
        }
    }

    /** push 之后按 md5 校验，不一致就重推（adb push 偶尔会写一半） */
    private static boolean pushVerified(Adb adb, String path, byte[] data) {
        for (int attempt = 1; attempt <= 3; attempt++) {
            try {
                adb.push(path, data);
                if (hashIs(adb, path, data)) return true;
                Log.w(TAG, "push " + path + " verify failed (attempt " + attempt + ")");
            } catch (Exception e) {
                Log.w(TAG, "push " + path + " attempt " + attempt + ": " + e);
            }
            try {
                Thread.sleep(400);
            } catch (InterruptedException ignored) {
            }
        }
        return false;
    }

    private static long field(String text, String key) {
        for (String line : text.split("\n")) {
            if (line.startsWith(key)) {
                try {
                    return Long.parseLong(line.substring(key.length()).trim());
                } catch (Exception ignored) {
                    return -1;
                }
            }
        }
        return -1;
    }

    private static long fileSize(Adb adb, String path) throws Exception {
        String out = adb.exec("stat -c %s " + path + " 2>/dev/null").trim();
        out = out.replaceAll("[^0-9]", "");
        return out.isEmpty() ? -1 : Long.parseLong(out);
    }

    static boolean isInstalled() {
        Adb adb = new Adb();
        try {
            adb.connect();
            String out = adb.exec("test -x " + DAEMON
                    + " && echo INSTALLED || echo NONE");
            return out.contains("INSTALLED");
        } catch (Exception e) {
            Log.w(TAG, "isInstalled failed: " + e, e);
            return false;
        } finally {
            adb.close();
        }
    }

    /**
     * 一键启用：优先让录制进程装（root + HTTP，不依赖 adb）；
     * 录制进程没装/没在跑（全新车机）时才回退到 adb。
     */
    /** 把 APK 里的组件解包到 files/pkg（install 和 uninstall 都要用：恢复原厂靠里面的原厂 rc） */
    private static java.io.File stagePayload(Context ctx) {
        try {
            java.io.File dir = new java.io.File(ctx.getExternalFilesDir(null), "pkg");
            if (!dir.exists() && !dir.mkdirs()) return null;
            for (String name : new String[]{"dashcamd",
                    "dashcamd.rc", "tether.dex", "evs_proxy_standalone",
                    "evs-engine.rc", "evs-service.rc.orig"}) {
                try {
                    writeTo(new java.io.File(dir, name), readAsset(ctx, name));
                } catch (Exception ignored) {
                    // 有的版本没有的组件，跳过
                }
            }
            return dir;
        } catch (Exception e) {
            Log.w(TAG, "stage payload failed: " + e);
            return null;
        }
    }

    static String install(Context ctx, Progress cb) {
        lastCtx = ctx;
        cb.onStep("准备组件…");
        java.io.File dir = stagePayload(ctx);
        if (dir != null) {
            cb.onStep("通过录制进程安装…");
            String r = Remote.ctl(ctx, "install", 180000);
            Log.i(TAG, "ctl install -> " + r);
            if (r != null && r.startsWith("OK")) {
                markInstalled(ctx, true);
                // 引擎已经就地更新过，不用再重启车机（文案里别出现"重启"，
                // 否则调用方会用关键字判断要不要弹重启提示）
                return "安装完成（引擎和录制进程都已就地更新，无需重启车机）";
            }
            Log.w(TAG, "daemon install not available, fallback to adb: " + r);
        }
        cb.onStep("回退到 adb 安装…");
        return installViaAdb(ctx, cb);
    }

    private static void writeTo(java.io.File f, byte[] data) throws java.io.IOException {
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
            out.write(data);
        }
        f.setReadable(true, false);
    }

    /** 老路径：全程 adb（全新车机、录制进程还没装时用） */
    private static String installViaAdb(Context ctx, Progress cb) {
        Adb adb = new Adb();
        try {
            cb.onStep("连接车机…");
            adb.connect();

            cb.onStep("检查权限…");
            String id = adb.exec("id");
            if (!id.contains("uid=0")) {
                // adbd 重启后会变成 root（车机重启后会退回 shell，这里自动提权一次）
                cb.onStep("请求 root 权限…");
                adb.ensureRoot();
                id = adb.exec("id");
            }
            if (!id.contains("uid=0")) {
                return "失败：拿不到 root\n请去 应用管家 → 实验室 → 开启「ADB 提权（adb Root）」并挂载写入权，然后重试";
            }

            cb.onStep("挂载 /vendor 可写…");
            adb.exec("mount -o remount,rw /vendor 2>&1");
            String vmount = adb.exec("mount | grep ' /vendor ' | head -1");
            if (!vmount.contains("rw")) {
                // 再试一次：直接用块设备重新挂载
                String dev = vmount.trim().split(" ")[0];
                if (dev.startsWith("/dev/")) {
                    adb.exec("mount -o rw,remount " + dev + " /vendor 2>&1");
                    vmount = adb.exec("mount | grep ' /vendor ' | head -1");
                }
            }
            if (!vmount.contains("rw")) {
                String verity = adb.exec("getprop ro.boot.veritymode").trim();
                String fstype = "";
                int ti = vmount.indexOf(" type ");
                if (ti > 0) {
                    fstype = vmount.substring(ti + 6).trim();
                    int sp = fstype.indexOf(' ');
                    if (sp > 0) fstype = fstype.substring(0, sp);
                }
                return "失败：/vendor 是只读的（dm-verity 未关闭）\n"
                        + "请去 应用管家 → 实验室 → 开启「ADB 提权（adb Root）」并挂载写入权，再重新一键启用\n"
                        + "挂载：" + vmount.trim() + "\n"
                        + "文件系统：" + (fstype.isEmpty() ? "未知" : fstype)
                        + "  verity：" + (verity.isEmpty() ? "未开启" : verity);
            }

            cb.onStep("先还原原厂状态…");
            // 一键启用前先做一次与"还原原厂"相同的清理：
            // 停我们的服务（录制进程 + 相机引擎）→ 逐字节还原厂商 rc → 删组件 → 再装新的
            adb.exec("setprop ctl.stop dashcamd 2>/dev/null");
            adb.exec("setprop ctl.stop vendor.dashcam-engine 2>/dev/null");
            adb.exec("setprop ctl.stop vendor.evs-hal-mock 2>/dev/null");
            adb.exec("pkill -f dashcamd 2>/dev/null");
            try {
                Thread.sleep(600);
            } catch (InterruptedException ignored) {
            }
            // 关键前置检查：/vendor 真的可写吗？空间够吗？
            // 新车上 /vendor 默认只读、或 adbd 不是 root，都会让后面每次 push 失败，
            // 而失败原因以前被吞掉、只报"代理库写入不完整"，很难定位。
            String rw = adb.exec("touch /vendor/.rwtest 2>&1 && echo RW_OK; rm -f /vendor/.rwtest");
            if (!rw.contains("RW_OK")) {
                restoreBackup(adb);
                return "失败：/vendor 不可写（需要 ADB Root + 挂载写入权）\n" + rw.trim();
            }
            String df = adb.exec("df -k /vendor 2>/dev/null | tail -1");
            Log.i(TAG, "vendor df: " + df.trim());
            try {
                String[] parts = df.trim().split("\\s+");
                long availKb = Long.parseLong(parts[3]);
                if (availKb * 1024 < 4L * 1024 * 1024) {
                    return "失败：/vendor 剩余空间不足（" + (availKb / 1024) + " MB，至少需要 4 MB）";
                }
            } catch (Exception ignored) {
            }

            // 先备份现有组件：删完再推（运行中的二进制必须删掉才能写），
            // 万一推送失败就从备份还原，避免留下空 /vendor（曾导致录制/360 全停）。
            adb.exec("mkdir -p " + BAK_DIR + " && cp -f " + DAEMON + " " + ENGINE + " "
                    + RC_DAEMON + " " + RC + " " + BAK_DIR + "/ 2>/dev/null; "
                    + "ls " + BAK_DIR + " | wc -l");
            adb.exec("rm -f " + DAEMON + " " + ENGINE
                    + " " + RC_DAEMON + " /vendor/etc/init/evs-engine.rc"
                    + " /vendor/etc/init/evs-vendor-fallback.rc"
                    + " /vendor/lib64/libevsproxy_preload.so"
                    + " /vendor/etc/init/vendor.evs-hal-mock.rc");
            // 测试脚本可能把原厂 rc 改名成 evs.disabled.rc，先换回来
            adb.exec("if [ ! -f " + RC + " ] && [ -f /vendor/etc/init/evs.disabled.rc ]; then "
                    + "mv /vendor/etc/init/evs.disabled.rc " + RC + "; fi");
            // 先把厂商 rc 逐字节还原（和"还原原厂"一致），再用我们的引擎 rc 覆盖
            byte[] pristineRc = null;
            try {
                pristineRc = readAsset(ctx, "evs-service.rc.orig");
            } catch (Exception ignored) {
            }
            if (pristineRc != null && pristineRc.length > 0
                    && new String(pristineRc, StandardCharsets.UTF_8).contains("class hal")) {
                boolean ok = adb.pushViaLocal(ctx, RC, pristineRc, "644");
                Log.i(TAG, "pre-install factory rc restore: " + ok);
            } else {
                String oldRc = adb.exec("cat " + RC);
                if (oldRc.contains("libevsproxy_preload") || oldRc.contains("media_rw")
                        || oldRc.contains("DAC_OVERRIDE")) {
                    adb.push(RC, restoreRc(oldRc).getBytes(StandardCharsets.UTF_8));
                }
            }
            // 运行期缓存一并清掉（旧转封装缓存/缩略图/临时文件）
            adb.exec("rm -rf /data/local/tmp/dashcam_thumbs /data/local/tmp/dashcam_cache "
                    + "/data/local/tmp/dashcam_qr.png /data/local/tmp/dashcamd "
                    + "/data/vendor/dashcam 2>/dev/null");
            String left = adb.exec("ls " + DAEMON + " 2>&1");
            if (!left.contains("No such file") && !left.contains("没有那个文件")) {
                Log.w(TAG, "cleanup may be incomplete: " + left);
            }

            cb.onStep("推送相机引擎…");
            try {
                byte[] eng = readAsset(ctx, "evs_proxy_standalone");
                if (eng == null || eng.length == 0) {
                    return "失败：APK 里没有相机引擎（安装包不完整？）";
                }
                if (!adb.pushViaLocal(ctx, ENGINE, eng, "755")) {
                    restoreBackup(adb);
                    return "失败：相机引擎写入不完整（重试 3 次）";
                }
                adb.exec("chmod 755 " + ENGINE + "; restorecon " + ENGINE);
            } catch (Exception e) {
                // 以前这里只 log，导致真正的失败点被后面步骤的报错盖住
                Log.w(TAG, "push engine failed: " + e);
                restoreBackup(adb);
                return "失败：相机引擎推送异常：" + e.getMessage();
            }

            cb.onStep("清理旧代理库…");
            // 独立引擎后 preload 不再需要：老车升级时把它和备用服务一起清掉
            adb.exec("rm -f " + "/vendor/lib64/libevsproxy_preload.so"
                    + " /vendor/etc/init/vendor.evs-hal-mock.rc 2>/dev/null");

            cb.onStep("推送录制进程…");
            byte[] dm = readAsset(ctx, "dashcamd");
            if (!adb.pushViaLocal(ctx, DAEMON, dm, "755")) {
                restoreBackup(adb);
                return "失败：录制进程写入不完整（重试 3 次）";
            }

            cb.onStep("安装 init 服务…");
            // 相机服务：用引擎的服务定义**替换**厂商 EVS 的 rc（和 daemon 路径一致）。
            // 绝不能"厂商 rc + 额外 evs-engine.rc"两套并存 —— 开机两个 EVS 服务抢相机会黑屏。
            byte[] rcEngine = readAsset(ctx, "evs-engine.rc");
            if (!adb.pushViaLocal(ctx, RC, rcEngine, "644")) {
                restoreBackup(adb);
                return "失败：相机服务配置写入不完整（重试 3 次）";
            }
            adb.exec("chmod 644 " + RC + "; chown root:root " + RC);
            adb.exec("rm -f /vendor/etc/init/evs-engine.rc /vendor/etc/init/evs-vendor-fallback.rc");
            byte[] rcDaemon = readAsset(ctx, "dashcamd.rc");
            if (!adb.pushViaLocal(ctx, RC_DAEMON, rcDaemon, "644")) {
                restoreBackup(adb);
                return "失败：dashcamd.rc 写入不完整（重试 3 次）";
            }
            // init 只解析上下文正确的 rc：restorecon 后应该是 vendor_configs_file
            adb.exec("chmod 644 " + RC_DAEMON + "; chown root:root " + RC_DAEMON);
            adb.exec("restorecon -R /vendor/etc/init /vendor/bin/dashcamd "
                    + "/vendor/lib64/libevsproxy_preload.so 2>&1");
            String rcZ = adb.exec("ls -lZ " + RC_DAEMON + " 2>&1");
            Log.i(TAG, "dashcamd.rc: " + rcZ.trim());
            if (!rcZ.contains("dashcamd.rc")) {
                return "失败：/vendor/etc/init/dashcamd.rc 没写进去";
            }

            cb.onStep("部署热点辅助…");
            try {
                byte[] tdex = readAsset(ctx, "tether.dex");
                if (tdex != null && tdex.length > 0) {
                    // 以前用流式 push，实测会推成 0 字节（尾巴丢失），自动开热点就废了
                    boolean ok = adb.pushViaLocal(ctx, TETHER_DEX, tdex, "644");
                    Log.i(TAG, "tether.dex -> " + (ok ? "OK " : "FAILED ") + tdex.length);
                    if (!ok) adb.exec("rm -f " + TETHER_DEX);
                }
            } catch (Exception e) {
                Log.w(TAG, "push tether.dex failed: " + e);
            }

            cb.onStep("设置权限…");
            adb.exec("chmod 755 " + DAEMON + "; ls -l " + DAEMON);

            cb.onStep("校验相机服务配置…");
            String rc = adb.exec("cat " + RC);
            if (!rc.contains("vendor.dashcam-engine")) {
                return "失败：相机服务配置没写进去";
            }

            cb.onStep("检查安装结果…");
            // 注意：不要在这里 stop/start EVS 服务。
            // 实测重启 EVS 后相机进入错误状态（mCameraState=15），必须整车重启才能恢复，
            // 表现为"录不了、360 也可能异常"。新组件本来就要重启才生效，交给用户重启即可。
            Thread.sleep(800);

            cb.onStep("启动录制进程…");
            String daoErr = Daemon.ensureRunning(ctx);
            if (daoErr != null) Log.w(TAG, "start daemon after install: " + daoErr);
            // 相机引擎就地重启（新二进制立刻生效，不用等重启车机）
            cb.onStep("重启相机引擎…");
            adb.exec("setprop ctl.restart vendor.dashcam-engine 2>&1");
            try {
                Thread.sleep(2500);
            } catch (InterruptedException ignored) {
            }
            // 录制进程也换成新二进制（ensureRunning 起的是刚推上去的那个，已是最新）
            String eng = adb.exec("getprop init.svc.vendor.dashcam-engine").trim();
            cb.onStep("自检…");
            String ps = adb.exec("ps -A | grep -E 'evs@1.0|dashcamd'");
            markInstalled(ctx, true);
            if (ps.contains("dashcamd") && !"stopped".equals(eng)) {
                return "安装完成（引擎和录制进程都已就地更新，无需重启车机）";
            }
            if (ps.contains("dashcamd")) {
                return "安装完成；引擎服务当前是 " + eng + "，若 360 无画面请重启车机";
            }
            return "已写入 /vendor，但录制进程未能启动\n重启车机后若仍不行，请点「诊断」查看原因";

        } catch (Exception e) {
            Log.e(TAG, "install failed", e);
            return "失败：" + e.getMessage();
        } finally {
            adb.close();
        }
    }

    /** 安装成功后记录：已安装 + 待重启（用于首启引导文案） */
    private static void markInstalled(android.content.Context ctx, boolean installed) {
        if (ctx == null) return;
        android.content.SharedPreferences sp =
                ctx.getSharedPreferences("sys", android.content.Context.MODE_PRIVATE);
        sp.edit()
                .putBoolean("installed", installed)
                .putBoolean("needsReboot", installed)
                .putLong("bootAt", android.os.SystemClock.elapsedRealtime())
                .apply();
    }

    /** 代理库是否已被 HAL 加载（= 是否真的重启过） */
    static boolean proxyLoaded() {
        Adb adb = new Adb();
        try {
            adb.connect();
            String pid = adb.exec("pidof android.hardware.automotive.evs@1.0-service").trim();
            if (pid.isEmpty()) return false;
            String n = adb.exec("grep -c libevsproxy /proc/" + pid + "/maps 2>/dev/null").trim();
            if (!n.isEmpty() && !"0".equals(n)) return true;
            // maps 读不到（adb 非 root / SELinux 限制）：用录制进程存在性兜底
            String dpid = adb.exec("pidof dashcamd 2>/dev/null").trim();
            if (!dpid.isEmpty()) {
                Log.i("DashCamInstall", "proxyLoaded: maps unreadable, dashcamd alive -> assume loaded");
                return true;
            }
            return false;
        } catch (Exception e) {
            return false;
        } finally {
            adb.close();
        }
    }

    /** 采集系统侧状态（供诊断用）：进程、代理是否加载、/vendor 文件 */
    static String systemReport() {
        Adb adb = new Adb();
        StringBuilder sb = new StringBuilder();
        try {
            adb.connect();
            String ps = adb.exec("ps -A | grep -E 'evs@1.0|dashcamd' | head -4");
            sb.append("进程：\n").append(ps.trim().isEmpty() ? "  （无）" : ps.trim()).append('\n');

            String halPid = adb.exec("pidof android.hardware.automotive.evs@1.0-service").trim();
            if (!halPid.isEmpty()) {
                String maps = adb.exec("grep -c libevsproxy /proc/" + halPid + "/maps 2>/dev/null");
                sb.append("代理已加载：").append("0".equals(maps.trim()) ? "否（没重启？）" : "是").append('\n');
            } else {
                sb.append("代理已加载：未知（AV 服务未运行）\n");
            }

            String files = adb.exec("ls -l /vendor/bin/dashcamd /vendor/lib64/libevsproxy_preload.so 2>&1");
            sb.append("/vendor：\n").append(files.trim()).append('\n');

            // 录制进程日志（定位"进程在跑但没开始录"）
            String dlog = adb.exec("logcat -d -s dashcamd | tail -12");
            sb.append("\n录制进程日志：\n")
              .append(dlog.trim().isEmpty() ? "  （无输出）" : dlog.trim()).append('\n');

            // 存储目录是否可写
            String dirs = adb.exec("ls -ld /sdcard/DashCam "
                    + "/sdcard/Android/data/com.dashcam.viewer/files "
                    + "/data/media/0/DashCam 2>&1");
            sb.append("\n存储目录：\n").append(dirs.trim()).append('\n');


            String rc = adb.exec("grep -c libevsproxy_preload /vendor/etc/init/android.hardware.automotive.evs@1.0-service.rc 2>/dev/null");
            sb.append("rc 已改写：").append("0".equals(rc.trim()) ? "否" : "是").append('\n');

            String svc = adb.exec("getprop init.svc.dashcamd").trim();
            sb.append("init 服务：").append(svc.isEmpty()
                    ? "未定义（dashcamd.rc 没加载，重启后才会生效）" : svc).append('\n');
            String rcD = adb.exec("ls -lZ " + RC_DAEMON + " 2>&1");
            sb.append("dashcamd.rc：").append(rcD.trim().isEmpty() ? "无" : rcD.trim()).append('\n');
        } catch (Exception e) {
            sb.append("（读取失败：").append(e.getMessage()).append("）\n");
        } finally {
            adb.close();
        }
        return sb.toString();
    }

    /** 重启车机（rc 改动必须重启才生效） */
    /** 停止/启动厂商 EVS 服务（也就是我们代理+录制进程所在的进程） */
    /** standalone 引擎存在时用 vendor.dashcam-engine，否则退回厂商 HAL */
    /** 相机主服务是不是我们的引擎（vendor.dashcam-engine） */
    static boolean isOurEngineService() {
        Adb adb = new Adb();
        try {
            adb.connect();
            return "vendor.dashcam-engine".equals(evsServiceName(adb));
        } catch (Exception e) {
            return false;
        } finally {
            adb.close();
        }
    }

    static String evsServiceName(Adb adb) {
        try {
            String eng = adb.exec("getprop init.svc.vendor.dashcam-engine");
            if (eng != null && eng.trim().length() > 0) return "vendor.dashcam-engine";
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        return "vendor.evs-hal-mock";
    }

    static boolean setEvsService(boolean run) {
        // 双重保险：我们的引擎（vendor.dashcam-engine）是相机主服务，任何时候都不许停。
        // 老版本 daemon 不认识 /ctl evs_stop 时会回退到 adb 的 setprop ctl.stop，
        // 那正是"360 黑屏"的来源（2026-11-20 车友反馈）。
        if (!run && isOurEngineService()) {
            Log.i(TAG, "setEvsService(false) ignored: vendor.dashcam-engine must stay up");
            return true;
        }
        if (lastCtx != null) {
            String r = Remote.ctl(lastCtx, run ? "evs_start" : "evs_stop");
            if (r != null && r.startsWith("OK")) {
                Log.i(TAG, "evs service " + (run ? "start" : "stop") + " via daemon");
                return true;
            }
        }
        Adb adb = new Adb();
        try {
            adb.connect();
            adb.ensureRoot();
            adb.exec("setprop ctl." + (run ? "start" : "stop") + " " + evsServiceName(adb));
            Log.i(TAG, "evs service " + (run ? "start" : "stop"));
            return true;
        } catch (Exception e) {
            Log.w(TAG, "setEvsService failed: " + e);
            return false;
        } finally {
            adb.close();
        }
    }

    static boolean reboot() {
        Adb adb = new Adb();
        try {
            adb.connect();
            adb.exec("(svc power reboot || reboot) >/dev/null 2>&1 &");
            return true;
        } catch (Exception e) {
            Log.w(TAG, "reboot failed", e);
            return false;
        } finally {
            adb.close();
        }
    }

    /** 校验远程文件 md5（火车上没有 md5sum 时退回大小校验） */
    private static boolean hashIs(Adb adb, String path, byte[] data) {
        String local = md5(data);
        for (int i = 0; i < 3; i++) {
            try {
                String out = adb.exec("md5sum " + path + " 2>/dev/null").trim();
                if (out.length() >= 32) {
                    String remote = out.substring(0, 32);
                    if (remote.equalsIgnoreCase(local)) return true;
                    Log.w(TAG, "md5 mismatch " + path + " local=" + local + " remote=" + remote);
                } else {
                    break;   // 没有 md5sum
                }
            } catch (Exception e) {
                Log.w(TAG, "md5 check error: " + e);
            }
            try {
                Thread.sleep(200);
            } catch (InterruptedException ignored) {
            }
        }
        return sizeIs(adb, path, data.length);
    }

    private static String md5(byte[] data) {
        try {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("MD5");
            byte[] d = md.digest(data);
            StringBuilder sb = new StringBuilder();
            for (byte b : d) sb.append(String.format("%02x", b));
            return sb.toString();
        } catch (Exception e) {
            return "";
        }
    }

    /** 校验远程文件大小 */
    private static boolean sizeIs(Adb adb, String path, long expect) {
        for (int i = 0; i < 4; i++) {
            try {
                String out = adb.exec("stat -c %s " + path + " 2>/dev/null");
                long got = Long.parseLong(out.trim());
                if (got == expect) return true;
                Log.w(TAG, "size mismatch " + path + " got=" + got + " expect=" + expect);
            } catch (Exception e) {
                Log.w(TAG, "size check error " + path + ": " + e);
            }
            try {
                Thread.sleep(250);
            } catch (InterruptedException ignored) {
            }
        }
        return false;
    }

    /** 恢复原厂（卸载系统部分，保留 App 与录像） */
    /**
     * 恢复原厂：**一步到位** —— 还原 EVS 服务配置 + 删掉我们的组件 + 起回厂商 HAL。
     * 优先让录制进程做（root + HTTP，不依赖 adb），它会在响应后自己退出。
     */
    static String uninstall(Context ctx, Progress cb) {
        lastCtx = ctx;
        // 恢复原厂要还原"逐字节一致"的厂商 rc，这份原文在 APK 里，先解包出来
        stagePayload(ctx);
        cb.onStep("通过录制进程恢复原厂…");
        String r = Remote.ctl(ctx, "uninstall", 120000);
        Log.i(TAG, "ctl uninstall -> " + r);
        if (r != null && r.startsWith("OK")) {
            markInstalled(ctx, false);
            return "已恢复原厂，建议重启车机";
        }
        Log.w(TAG, "daemon uninstall not available, fallback to adb: " + r);
        cb.onStep("回退到 adb 恢复…");
        return uninstallViaAdb(ctx, cb);
    }

    private static String uninstallViaAdb(Context ctx, Progress cb) {
        Adb adb = new Adb();
        try {
            cb.onStep("连接车机…");
            adb.connect();
            String id = adb.exec("id");
            if (!id.contains("uid=0")) {
                // 和"一键启用"走同一条提权路径：车机重启后 adbd 会退回 shell，
                // 这里不自动提权的话，恢复原厂会直接报"拿不到 root"（车友反馈过）。
                cb.onStep("请求 root 权限…");
                adb.ensureRoot();
                id = adb.exec("id");
            }
            if (!id.contains("uid=0")) {
                return "失败：拿不到 root\n请去 应用管家 → 实验室 → 开启「ADB 提权（adb Root）」并挂载写入权，然后重试";
            }

            cb.onStep("恢复服务配置…");
            adb.exec("mount -o remount,rw /vendor 2>&1");
            String vm = adb.exec("mount | grep ' /vendor ' | head -1");
            if (!vm.contains("rw")) {
                String dev = vm.trim().split(" ")[0];
                if (dev.startsWith("/dev/")) {
                    adb.exec("mount -o rw,remount " + dev + " /vendor 2>&1");
                    vm = adb.exec("mount | grep ' /vendor ' | head -1");
                }
            }
            String rc = adb.exec("cat " + RC);
            // 优先用 APK 里的原厂 rc 原文逐字节还原（和 daemon 的 purge 一致），
            // 没有就退回"剥掉我们加的行"的方式
            byte[] pristine = null;
            try {
                pristine = readAsset(ctx, "evs-service.rc.orig");
            } catch (Exception ignored) {
            }
            boolean restoredOk = false;
            if (pristine != null && pristine.length > 0
                    && new String(pristine, StandardCharsets.UTF_8).contains("class hal")) {
                restoredOk = adb.pushViaLocal(ctx, RC, pristine, "644");
                Log.i(TAG, "restore factory rc from pristine: " + restoredOk);
            }
            if (!restoredOk && rc.contains("class hal")) {
                String restored = restoreRc(rc);
                adb.push(RC, restored.getBytes(StandardCharsets.UTF_8));
            }

            cb.onStep("停止录制服务…");
            adb.exec("setprop ctl.stop dashcamd");
            // 1.4.0 起相机由我们的独立引擎提供：还原时也要停掉它并删除二进制，
            // 否则 /vendor 里一直留着 evs_proxy_standalone，原厂 HAL 起不来
            adb.exec("setprop ctl.stop vendor.dashcam-engine");
            adb.exec("setprop ctl.stop vendor.evs-hal-mock");
            Thread.sleep(800);
            adb.exec("pkill -f dashcamd");

            cb.onStep("删除相机引擎与录制程序…");
            adb.exec("rm -f /vendor/lib64/libevsproxy_preload.so /vendor/etc/init/vendor.evs-hal-mock.rc "
                    + ENGINE + " " + DAEMON + " " + RC_DAEMON
                    + " /vendor/etc/init/evs-engine.rc /vendor/etc/init/evs-vendor-fallback.rc");
            adb.exec("restorecon -R /vendor/etc/init /vendor/bin 2>/dev/null");

            cb.onStep("交回厂商相机服务…");
            Thread.sleep(800);
            // 原厂服务名（init 只在开机解析 rc，通常起不来，360 要重启车机才回来）
            adb.exec("setprop ctl.start android.hardware.automotive.evs@1.0-service");
            return "已恢复原厂，建议重启车机";
        } catch (Exception e) {
            Log.e(TAG, "uninstall failed", e);
            return "失败：" + e.getMessage();
        } finally {
            adb.close();
        }
    }

    /** 在 rc 里补上三行（幂等） */
    private static String patchRc(String rc) {
        StringBuilder sb = new StringBuilder();
        for (String line : rc.split("\n", -1)) {
            sb.append(line).append('\n');
        }
        String text = sb.toString();

        if (!text.contains("libevsproxy_preload")) {
            text = text.replaceFirst("(?m)^([ \t]*class hal[ \t]*)$",
                    "$1");
        }
        if (!text.contains("media_rw")) {
            text = text.replaceFirst("(?m)^([ \t]*)group root[ \t]*$",
                    "$1group root sdcard_rw media_rw");
        }
        if (!text.contains("DAC_OVERRIDE")) {
            text = text.replaceFirst("(?m)^([ \t]*)user root[ \t]*$",
                    "$1user root\n$1capabilities BLOCK_SUSPEND SYS_NICE DAC_OVERRIDE");
        }
        return text;
    }

    /** 去掉我们加的三行 */
    private static String restoreRc(String rc) {
        String text = rc.replaceAll("(?m)^[ \t]*setenv LD_PRELOAD .*\\n", "");
        text = text.replaceAll("(?m)^[ \t]*capabilities BLOCK_SUSPEND SYS_NICE DAC_OVERRIDE[ \t]*\\n", "");
        text = text.replaceAll("(?m)^([ \t]*)group root sdcard_rw media_rw[ \t]*$", "$1group root");
        return text;
    }

    private static byte[] readAsset(Context ctx, String name) throws IOException {
        try (InputStream in = ctx.getAssets().open(name)) {
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
            return bos.toByteArray();
        }
    }
}
