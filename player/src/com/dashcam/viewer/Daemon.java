package com.dashcam.viewer;

import android.content.Context;
import android.util.Log;

/**
 * 录制进程（dashcamd）的生命周期管理。
 *
 * 方案 B：dashcamd 不再由厂商 EVS HAL 进程 fork，而是由 App 用 root 直接拉起，
 * 这样它跑在 su 域 + adbd 的 mount namespace 里，能：
 *   - 看到 FUSE 挂载的 /sdcard、/storage/XXXX-XXXX（U 盘）
 *   - 写 App 私有目录（心跳/状态文件）
 *   - 写任意可写存储
 * 相机仍然通过 EVS 代理（在 HAL 里）拿，功能不变，效率不变（同一个进程干活）。
 */
final class Daemon {
    private static final String TAG = "DashCamDaemon";
    static final String BIN = "/vendor/bin/dashcamd";

    private Daemon() {}

    /**
     * init 服务状态："" 表示 init 不认识这个服务（rc 没加载 / 还没重启），
     * 否则是 running / stopped / restarting。
     */
    private static String initState(Adb adb) {
        try {
            return adb.exec("getprop init.svc.dashcamd").trim();
        } catch (Exception e) {
            return "";
        }
    }

    /** pidof 的输出里是否真的有 pid（过滤空串/错误文本） */
    private static boolean isPid(String out) {
        if (out == null) return false;
        String s = out.trim();
        if (s.isEmpty()) return false;
        // pidof 可能返回多个 pid，取第一个；非数字说明命令失败
        String first = s.split("\\s+")[0];
        return first.matches("\\d+");
    }

    /** 进程是否在跑 */
    static boolean isRunning() {
        return isRunning(null);
    }

    /**
     * 进程是否在跑：先问 daemon 自己的 /status（HTTP，不依赖 adbd），
     * 问不到再退回 adb pidof。adbd 有时起不来，这条能让"看录制状态"不受影响。
     */
    static boolean isRunning(android.content.Context ctx) {
        if (ctx != null) {
            String st = Remote.statusText(ctx);
            if (st != null && st.contains("ver=")) return true;
        }
        Adb adb = new Adb();
        try {
            adb.connect();
            return isPid(adb.exec("pidof dashcamd"));
        } catch (Exception e) {
            return false;
        } finally {
            adb.close();
        }
    }

    /**
     * 运行中的 daemon 上报的版本（/status 的 ver=）。
     * 3.1 的旧进程没有这个字段 → 返回空串，可据此判断"跑的不是 APK 里这一版"。
     */
    static String runningVersion(Context ctx) {
        String st = Remote.statusText(ctx);
        if (st == null) return "";
        for (String line : st.split("\n")) {
            if (line.startsWith("ver=")) return line.substring(4).trim();
        }
        return "";
    }

    /** 没跑就拉起来（root 上下文）。返回 null 表示成功，否则返回错误描述 */
    static String ensureRunning(Context ctx) {
        Adb adb = new Adb();
        try {
            adb.connect();
            adb.ensureRoot();
            if (adb.exec("test -x " + BIN + " && echo OK || echo NO").contains("NO")) {
                return "dashcamd 未安装（先点一键启用）";
            }
            if (isPid(adb.exec("pidof dashcamd"))) return null;

            // 3.5 起 dashcamd 是 init 服务：优先让 init 拉起（不依赖 adbd、namespace 正确）。
            // 注意 init 只在开机时解析 rc，装完没重启时这里会是空串，自动落到下面的 adb 方式。
            String svc = initState(adb);
            // init 已经在跑就别再 ctl.start —— 实测会让 init 杀掉正在录的 daemon 再拉一个新的
            // （2026-11-21：开机 1 分钟后 daemon 596 被杀，分段被打断）。
            if ("running".equals(svc) || "restarting".equals(svc) || "starting".equals(svc)) {
                Log.i(TAG, "init says dashcamd is " + svc + ", leave it alone");
                return null;
            }
            if (!svc.isEmpty()) {
                adb.exec("setprop ctl.start dashcamd");
                for (int i = 0; i < 5; i++) {
                    Thread.sleep(400);
                    if (isPid(adb.exec("pidof dashcamd"))) {
                        Log.i(TAG, "dashcamd started by init (state was " + svc + ")");
                        return null;
                    }
                }
                // init 起了但没成功（seclabel / capability 被拒）：回退到 adb 拉起
                Log.w(TAG, "init service did not start (state=" + initState(adb)
                        + "), falling back to adb");
            }

            // 后台驻留：
            //  - exec: 服务不经过 shell，`>`、`2>&1`、`&` 会原样当成 argv 传给 setsid，
            //    等于没后台化、没重定向，而且 adb 侧要等到读超时才返回；
            //  - exec: 服务还会回收后台子进程（Bot.start 的注释里已经踩过）。
            // 所以照抄 Bot.start：shellInput → execShell → exec 依次尝试，每步用 pidof 确认。
            String cmd = "setsid " + BIN + " >/dev/null 2>&1 < /dev/null &";
            String[] methods = {"shellInput", "execShell", "exec"};
            for (String m : methods) {
                try {
                    if ("shellInput".equals(m)) {
                        adb.shellInput(cmd);
                    } else if ("execShell".equals(m)) {
                        adb.execShell(cmd);
                    } else {
                        adb.exec(cmd);
                    }
                } catch (Exception ignored) {
                    // 命令没回执/超时都很常见，下面用 pidof 判断真实结果
                }
                for (int i = 0; i < 4; i++) {
                    Thread.sleep(400);
                    String pid = adb.exec("pidof dashcamd");
                    if (isPid(pid)) {
                        Log.i(TAG, "dashcamd started via " + m + ", pid=" + pid.trim());
                        return null;
                    }
                }
            }
            return "dashcamd 启动失败（看 logcat: dashcamd）";
        } catch (Exception e) {
            Log.w(TAG, "ensureRunning failed: " + e);
            return "启动失败：" + e;
        } finally {
            adb.close();
        }
    }

    /** 停掉录制进程（锁车/下电时） */
    static void stop() {
        Adb adb = new Adb();
        try {
            adb.connect();
            adb.ensureRoot();
            String svc = initState(adb);
            if (!svc.isEmpty()) {
                // init 会自动重启退出的进程，所以必须用 ctl.stop（pkill 会立刻被拉起）
                adb.exec("setprop ctl.stop dashcamd");
                for (int i = 0; i < 6; i++) {
                    Thread.sleep(300);
                    if (!isPid(adb.exec("pidof dashcamd"))) {
                        Log.i(TAG, "dashcamd stopped by init");
                        return;
                    }
                }
            }
            adb.exec("pkill -f dashcamd");
            Log.i(TAG, "dashcamd stopped (pkill)");
        } catch (Exception e) {
            Log.w(TAG, "stop failed: " + e);
        } finally {
            adb.close();
        }
    }
}
