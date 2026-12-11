package com.dashcam.viewer;

import android.content.Context;
import android.util.Log;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;

/**
 * 飞书机器人（远程访问）的安装、启停、配置。
 *
 * 机器人是一个独立进程 feishu-bot，跑在 /data/local/tmp/feishu-bot，
 * 通过长连接主动连飞书，所以车机不需要公网 IP。这里只负责：
 *   - 装/更新二进制
 *   - 起/停
 *   - 读写 bot.json（app_id / app_secret / allowed_open_ids）
 *   - 读状态给设置页看
 *
 * 所有操作都走录制进程的 /ctl（HTTP，本机 8765）—— 不依赖 adb，adbd 挂了也能用。
 */
final class Bot {
    private static final String TAG = "DashCamBot";

    static final String DIR = "/data/local/tmp/feishu-bot";
    static final String BIN = DIR + "/feishu-bot";
    static final String JSON = DIR + "/bot.json";
    static final String RUN = DIR + "/run.sh";
    static final String GZ = DIR + "/feishu-bot.gz";
    static final String LOG = DIR + "/bot.log";
    static final String OUT_LOG = DIR + "/bot.out";

    /** 最近一次带 Context 的调用（HTTP 需要 token） */
    private static android.content.Context lastCtx;

    private static final String RUN_SH =
            "#!/system/bin/sh\n" +
            "export TZ=Asia/Shanghai\n" +
            "DIR=/data/local/tmp/feishu-bot\n" +
            "BIN=$DIR/feishu-bot\n" +
            "LOG=$DIR/bot.out\n" +
            "mkdir -p \"$DIR\"\n" +
            "while true; do\n" +
            "  if ! grep -q '\"app_id\": \"cli_' \"$DIR/bot.json\" 2>/dev/null; then\n" +
            "    echo \"[supervisor] $(date '+%F %T') 未配置 bot.json，等待配置\" >>\"$LOG\"\n" +
            "    sleep 20\n" +
            "    continue\n" +
            "  fi\n" +
            "  \"$BIN\" -config \"$DIR/bot.json\" >>\"$LOG\" 2>&1\n" +
            "  echo \"[supervisor] $(date '+%F %T') exit=$? restart in 5s\" >>\"$LOG\"\n" +
            "  sleep 5\n" +
            "done\n";

    private Bot() {}

    /** 读状态：未安装 / 未配置 / 未运行 / 运行中 */
    /** 读状态：未安装 / 未配置 / 未运行 / 运行中（走 daemon 的 /ctl，不依赖 adb） */
    static String status(android.content.Context ctx) {
        String r = Remote.ctl(ctx, "bot_status");
        if (r == null) return "读取失败：无响应";
        if (!r.contains("bin=")) return "读取失败：" + r;
        if (num(r, "bin=") <= 0) return "未安装";
        if (num(r, "conf=") <= 0) return "未配置：点「配置飞书」填写 App ID / Secret";
        boolean run = num(r, "run=") > 0;
        boolean sup = num(r, "sup=") > 0;
        boolean link = num(r, "link=") > 0;
        String tail = text(r, "tail=");
        if (!run && !sup) return "已配置 · 未运行（点「重启机器人」）";
        return (link ? "运行中 · 长连接已就绪" : "运行中（连接中…）")
                + (tail.isEmpty() ? "" : "\n" + tail);
    }

    private static long num(String body, String key) {
        for (String line : body.split("\n")) {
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

    private static String text(String body, String key) {
        for (String line : body.split("\n")) {
            if (line.startsWith(key)) return line.substring(key.length());
        }
        return "";
    }

    /** 守护循环 run.sh 是否在跑（未配置 bot.json 时只有它在跑） */
    static boolean supervisorRunning(android.content.Context ctx) {
        String r = Remote.ctl(ctx, "bot_status");
        return r != null && num(r, "sup=") > 0;
    }

    static boolean isRunning(android.content.Context ctx) {
        String r = Remote.ctl(ctx, "bot_status");
        return r != null && num(r, "run=") > 0;
    }


    // ---- 小工具 ----

    private static void sleep(long ms) {
        try {
            Thread.sleep(ms);
        } catch (InterruptedException ignored) {
        }
    }

    /** 安装/更新二进制并写 run.sh（幂等）。返回 null 表示成功。
     *  9.8MB 的推送偶尔会把连接拖到超时，所以整轮失败就"换连接重来"，最多 3 轮。 */
    /** 解包到 App 的 files/bot，再让录制进程装到 /data/local/tmp（不依赖 adb） */
    static String install(Context ctx) {
        lastCtx = ctx;
        byte[] bin = readAsset(ctx, "feishu-bot");
        if (bin == null || bin.length == 0) return "失败：安装包里没有 feishu-bot";
        java.io.File dir = botPayloadDir(ctx);
        if (dir == null) return "失败：拿不到 App 文件目录";
        try {
            writeFile(new java.io.File(dir, "feishu-bot"), bin);
            writeFile(new java.io.File(dir, "run.sh"), RUN_SH.getBytes(StandardCharsets.UTF_8));
        } catch (Exception e) {
            return "失败：写临时文件 " + e.getMessage();
        }
        String r = Remote.ctl(ctx, "bot_install");
        Log.i(TAG, "bot_install -> " + r);
        if (r != null && r.startsWith("OK")) return null;
        return "失败：" + r;
    }

    private static long assetSize(Context ctx, String name) {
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

    static java.io.File botPayloadDir(Context ctx) {
        java.io.File f = new java.io.File(ctx.getExternalFilesDir(null), "bot");
        if (!f.exists() && !f.mkdirs()) return null;
        return f;
    }

    private static void writeFile(java.io.File f, byte[] data) throws java.io.IOException {
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(f)) {
            out.write(data);
        }
        f.setReadable(true, false);
    }


    static String start(Context ctx) {
        lastCtx = ctx;
        // 随 App 一起升级：APK 里的机器人比车上的新（大小不同）就先自动装一次，
        // 这样用户升级 App 后不用再手动点"配置飞书"。
        try {
            long aSize = assetSize(ctx, "feishu-bot");
            long dSize = num(Remote.ctl(ctx, "bot_status"), "binsize=");
            if (aSize > 0 && dSize != aSize) {
                Log.i(TAG, "bot binary stale (apk=" + aSize + " dev=" + dSize + "), installing");
                String ierr = install(ctx);
                if (ierr != null) Log.w(TAG, "auto install bot failed: " + ierr);
            }
        } catch (Exception e) {
            Log.w(TAG, "auto install check failed: " + e);
        }
        String[] c = loadConfig(ctx);
        boolean hasCfg = !c[0].isEmpty() && !c[1].isEmpty();
        boolean devCfg = num(Remote.ctl(ctx, "bot_status"), "conf=") > 0;
        if (hasCfg && !devCfg) {
            String err = saveToDevice(c[0], c[1], c[2]);
            if (err != null) return err;
        }
        return start();
    }

    static String start() {
        if (lastCtx == null) return "失败：请重新打开设置页再试";
        String r = Remote.ctl(lastCtx, "bot_start");
        Log.i(TAG, "bot_start -> " + r);
        if (r != null && r.startsWith("OK")) return null;
        if (r != null && r.contains("not-installed")) return "未安装";
        if (r != null && r.contains("no-config")) return "未配置：先点「配置飞书」";
        return "启动失败：" + r;
    }


    static String removeAll(android.content.Context ctx) {
        lastCtx = ctx;
        String r = Remote.ctl(ctx, "bot_remove");
        Log.i(TAG, "bot_remove -> " + r);
        if (ctx != null) {
            ctx.getSharedPreferences("bot", android.content.Context.MODE_PRIVATE)
                    .edit().clear().apply();
        }
        return (r != null && r.startsWith("OK")) ? null : ("删除失败：" + r);
    }

    static String stop() {
        if (lastCtx == null) return "失败：请重新打开设置页再试";
        String r = Remote.ctl(lastCtx, "bot_stop");
        Log.i(TAG, "bot_stop -> " + r);
        return (r != null && r.startsWith("OK")) ? null : ("停止失败：" + r);
    }

    static String restart(android.content.Context ctx) {
        lastCtx = ctx;
        String err = stop();
        if (err != null) return err;
        return start();
    }

    static String restart() {
        String err = stop();
        if (err != null) return err;
        return start();
    }


    /** 保存配置：先写 App 偏好（UI 立刻可读），再写设备 bot.json。返回 null 表示成功。 */
    static String saveConfig(Context ctx, String appId, String secret, String openIds) {
        int[] push = loadPushPrefs(ctx);
        return saveConfig(ctx, appId, secret, openIds, push[0], push[1] != 0);
    }

    /** pushMin：定时状态推送间隔（分钟，0=关闭）；alerts：主动告警开关 */
    static String saveConfig(Context ctx, String appId, String secret, String openIds,
                             int pushMin, boolean alerts) {
        if (pushMin < 0) pushMin = 0;
        if (pushMin > 1440) pushMin = 1440;
        if (ctx != null) {
            ctx.getSharedPreferences("bot", Context.MODE_PRIVATE).edit()
                    .putString("app_id", appId.trim())
                    .putString("app_secret", secret.trim())
                    .putString("open_ids", openIds.trim())
                    .putInt("push_min", pushMin)
                    .putBoolean("alerts", alerts)
                    .apply();
        }
        return saveToDevice(appId, secret, openIds, pushMin, alerts);
    }

    /** 读定时推送设置：{间隔分钟, 告警开关(1/0)} */
    static int[] loadPushPrefs(Context ctx) {
        int pushMin = 30;
        int alerts = 1;
        boolean havePrefs = false;
        if (ctx != null) {
            android.content.SharedPreferences sp =
                    ctx.getSharedPreferences("bot", Context.MODE_PRIVATE);
            havePrefs = sp.contains("push_min");
            pushMin = sp.getInt("push_min", 30);
            alerts = sp.getBoolean("alerts", true) ? 1 : 0;
        }
        // 偏好里没有（老配置/手动放的 bot.json）：从车机文件读一次
        if (!havePrefs) {
            String json = readDeviceJson();
            if (!json.isEmpty()) {
                java.util.regex.Matcher m = java.util.regex.Pattern
                        .compile("\"push_interval_min\"\\s*:\\s*(\\d+)").matcher(json);
                if (m.find()) {
                    try { pushMin = Integer.parseInt(m.group(1)); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                }
                java.util.regex.Matcher a = java.util.regex.Pattern
                        .compile("\"alerts_enabled\"\\s*:\\s*(true|false)").matcher(json);
                if (a.find()) alerts = "true".equals(a.group(1)) ? 1 : 0;
                if (ctx != null) {
                    ctx.getSharedPreferences("bot", Context.MODE_PRIVATE).edit()
                            .putInt("push_min", pushMin)
                            .putBoolean("alerts", alerts != 0).apply();
                }
            }
        }
        return new int[]{pushMin, alerts};
    }

    private static String saveToDevice(String appId, String secret, String openIds) {
        int[] push = loadPushPrefs(null);
        return saveToDevice(appId, secret, openIds, push[0], push[1] != 0);
    }

    private static String saveToDevice(String appId, String secret, String openIds,
                                       int pushMin, boolean alerts) {
        String json = "{\n"
                + "  \"app_id\": \"" + jsonEscape(appId.trim()) + "\",\n"
                + "  \"app_secret\": \"" + jsonEscape(secret.trim()) + "\",\n"
                + "  \"allowed_open_ids\": [" + openIdList(openIds) + "],\n"
                + "  \"dashcam_addr\": \"http://127.0.0.1:8765\",\n"
                + "  \"token_file\": \"/data/local/tmp/dashcam.token\",\n"
                + "  \"log_file\": \"" + LOG + "\",\n"
                + "  \"max_file_mb\": 30,\n"
                + "  \"dns\": \"\",\n"
                + "  \"push_interval_min\": " + pushMin + ",\n"
                + "  \"alerts_enabled\": " + (alerts ? "true" : "false") + ",\n"
                + "  \"push_to\": \"\"\n"
                + "}\n";
        if (lastCtx == null) return "失败：请重新打开设置页再试";
        java.io.File dir = botPayloadDir(lastCtx);
        if (dir == null) return "失败：拿不到 App 文件目录";
        try {
            writeFile(new java.io.File(dir, "bot.json"), json.getBytes(StandardCharsets.UTF_8));
        } catch (Exception e) {
            return "写入失败：" + e.getMessage();
        }
        String r = Remote.ctl(lastCtx, "bot_config");
        Log.i(TAG, "bot_config -> " + r);
        if (r != null && r.startsWith("OK")) return null;
        return "写入失败：" + r;
    }

    /** 读回配置：只读 App 偏好（不碰 adb，保证对话框秒开）。
     *  设备上的 bot.json 由 saveConfig 写入，两处内容一致。 */
    static String[] loadConfig(Context ctx) {
        String[] out = {"", "", ""};
        if (ctx == null) return out;
        android.content.SharedPreferences sp =
                ctx.getSharedPreferences("bot", Context.MODE_PRIVATE);
        out[0] = sp.getString("app_id", "");
        out[1] = sp.getString("app_secret", "");
        out[2] = sp.getString("open_ids", "");

        // 车机上已经有 bot.json（可能是手动放的/旧版写的）：以它为准补全，
        // 否则对话框会显示空白，用户以为配置丢了。
        if (out[0].isEmpty() || out[1].isEmpty()) {
            String json = readDeviceJson();
            if (!json.isEmpty()) {
                String id = jsonField(json, "app_id");
                String sec = jsonField(json, "app_secret");
                String open = jsonOpenIds(json);
                if (!id.isEmpty()) out[0] = id;
                if (!sec.isEmpty()) out[1] = sec;
                if (!open.isEmpty()) out[2] = open;
                // 回写偏好，下次直接读
                sp.edit().putString("app_id", out[0]).putString("app_secret", out[1])
                        .putString("open_ids", out[2]).apply();
            }
        }
        return out;
    }

    /** 读车机上的 bot.json（走 daemon，失败返回空串） */
    private static String readDeviceJson() {
        if (lastCtx == null) return "";
        String r = Remote.ctl(lastCtx, "bot_json");
        return (r == null || r.startsWith("ERR")) ? "" : r;
    }

    static String tailLog(int lines) {
        if (lastCtx == null) return "";
        String r = Remote.ctl(lastCtx, "bot_log");
        return (r == null || r.startsWith("ERR")) ? "" : r;
    }

    private static String jsonField(String json, String key) {
        java.util.regex.Matcher m = java.util.regex.Pattern
                .compile("\"" + key + "\"\\s*:\\s*\"([^\"]*)\"")
                .matcher(json);
        return m.find() ? m.group(1) : "";
    }

    private static String jsonOpenIds(String json) {
        java.util.regex.Matcher m = java.util.regex.Pattern
                .compile("\"allowed_open_ids\"\\s*:\\s*\\[([^\\]]*)\\]")
                .matcher(json);
        if (!m.find()) return "";
        String[] parts = m.group(1).split(",");
        StringBuilder sb = new StringBuilder();
        for (String p : parts) {
            String v = p.trim().replace("\"", "");
            if (v.isEmpty()) continue;
            if (sb.length() > 0) sb.append(",");
            sb.append(v);
        }
        return sb.toString();
    }

    private static String openIdList(String csv) {
        StringBuilder sb = new StringBuilder();
        for (String s : csv.split("[,，\\s]+")) {
            String v = s.trim();
            if (v.isEmpty()) continue;
            if (sb.length() > 0) sb.append(", ");
            sb.append('"').append(jsonEscape(v)).append('"');
        }
        return sb.toString();
    }

    private static String jsonEscape(String s) {
        return s.replace("\\", "\\\\").replace("\"", "\\\"");
    }

    static byte[] readAsset(Context ctx, String name) {
        try (java.io.InputStream in = ctx.getAssets().open(name)) {
            java.io.ByteArrayOutputStream bos = new java.io.ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
            return bos.toByteArray();
        } catch (Exception e) {
            Log.e(TAG, "readAsset " + name + " failed", e);
            return null;
        }
    }

    static File localJson() {
        return new File(DIR, "bot.json");
    }
}
