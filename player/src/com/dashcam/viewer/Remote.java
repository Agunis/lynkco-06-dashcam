package com.dashcam.viewer;

import android.content.Context;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * 通过录制进程内置的本地 HTTP 服务访问录像（U 盘录像 App 无权限，必须走这里）。
 * 服务地址：127.0.0.1:8765，接口 /list 与 /get?kind=&name=
 */
final class Remote {
    private static final String TAG = "DashCamRemote";
    static final int DEFAULT_PORT = 8765;
    private static int cachedPort = DEFAULT_PORT;
    private static long cachedAt = 0;
    static volatile String lastError = "";

    /** 录制进程实际监听的端口（写在 status.txt 里，可能因端口占用回退） */
    static int port(Context ctx) {
        long now = System.currentTimeMillis();
        if (now - cachedAt < 5000) return cachedPort;
        cachedAt = now;
        File status = ctx == null ? null : new File(ctx.getExternalFilesDir(null), "status.txt");
        if (status != null && status.exists()) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(status))) {
                String line;
                while ((line = r.readLine()) != null) {
                    if (line.startsWith("httpport=")) {
                        int v = Integer.parseInt(line.substring(9).trim());
                        if (v > 0) {
                            cachedPort = v;
                            return v;
                        }
                    }
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        return cachedPort;
    }

    static String base(Context ctx) {
        return "http://127.0.0.1:" + port(ctx);
    }

    static final class FileInfo {
        String name;
        long size;
    }

    static final class Seg {
        String prefix;
        String kind;      // normal | emergency
        long bytes;
        long durMs;
        Map<String, FileInfo> files = new LinkedHashMap<>();
    }

    private Remote() {}

    /** 服务是否可用 */
    static boolean available(Context ctx) {
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(base(ctx) + "/list").openConnection();
            c.setConnectTimeout(800);
            c.setReadTimeout(1500);
            int code = c.getResponseCode();
            c.disconnect();
            return code == 200;
        } catch (Exception e) {
            return false;
        }
    }

    /** /list 的完整快照（存储、容量、分段一次拿到，避免标题与列表不同步） */
    static final class Snapshot {
        final List<Seg> segs = new ArrayList<>();
        String storage = "";
        long usbTotal = 0, usbFree = 0;
        String error = "";
    }

    /** 删除一段录像（daemon 端执行，App 不需要文件权限） */
    static int delete(Context ctx, String kind, String prefix) {
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(base(ctx)
                    + "/delete?kind=" + kind + "&prefix=" + prefix).openConnection();
            c.setConnectTimeout(1500);
            c.setReadTimeout(5000);
            String body = readAll(c.getInputStream());
            c.disconnect();
            org.json.JSONObject o = new org.json.JSONObject(body);
            return o.optInt("deleted", 0);
        } catch (Exception e) {
            Log.w(TAG, "delete failed " + prefix + ": " + e);
            return -1;
        }
    }

    /** /status 里的 token（/ctl 必须带上） */
    static String token(Context ctx) {
        String st = statusText(ctx);
        if (st == null) return "";
        for (String line : st.split("\n")) {
            if (line.startsWith("token=")) return line.substring(6).trim();
        }
        return "";
    }

    /**
     * 调录制进程的 root 控制接口：/ctl?cmd=adb_on|adb_off|tether_on|tether_off
     * 走 loopback，不受 adb 影响 —— 关掉 ADB 之后仍然能把它打开。
     */
    static String ctl(Context ctx, String cmd) {
        return ctl(ctx, cmd, 10000);
    }

    /** 带自定义超时：install/uninstall 要走 remount + 拷贝 + 重启引擎，10 秒不够 */
    static String ctl(Context ctx, String cmd, int readTimeoutMs) {
        try {
            String t = token(ctx);
            if (t.isEmpty()) return "ERR no token（录制进程没在跑？）";
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/ctl?cmd=" + cmd + "&k=" + t).openConnection();
            c.setConnectTimeout(2000);
            c.setReadTimeout(readTimeoutMs);
            String body = readAll(c.getInputStream());
            c.disconnect();
            return body.trim();
        } catch (Exception e) {
            lastError = String.valueOf(e);
            Log.w(TAG, "ctl " + cmd + " failed: " + e);
            return "ERR " + e;
        }
    }

    /**
     * 带重试的只读 GET：失败重试 3 次（每次间隔 300ms）。
     * daemon 重启/开机时 8765 会短暂关闭，一次性失败不该直接报给用户。
     * 注意：只给只读接口（/status /list）用，/ctl 和 /delete 这类有副作用的不要重试。
     */
    private static String httpGetRetry(String url, int connectMs, int readMs) throws Exception {
        Exception last = null;
        for (int i = 0; i < 4; i++) {          // 第 1 次 + 3 次重试
            try {
                HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
                c.setConnectTimeout(connectMs);
                c.setReadTimeout(readMs);
                String body = readAll(c.getInputStream());
                c.disconnect();
                return body;
            } catch (Exception e) {
                last = e;
                if (i < 3) {
                    try {
                        Thread.sleep(300);
                    } catch (InterruptedException ie) {
                        break;
                    }
                }
            }
        }
        throw (last != null) ? last : new Exception("request failed");
    }

    /** 心跳文本：优先走 HTTP（文件可能写不进 App 目录） */
    static String statusText(Context ctx) {
        try {
            return httpGetRetry(base(ctx) + "/status", 1200, 2500);
        } catch (Exception e) {
            lastError = e.toString();
            return null;
        }
    }

    static Snapshot snapshot(Context ctx) {
        Snapshot snap = new Snapshot();
        lastError = "";
        try {
            String body = httpGetRetry(base(ctx) + "/list", 1500, 5000);
            JSONObject root = new JSONObject(body);
            snap.storage = root.optString("storage", "");
            snap.usbTotal = root.optLong("usbtotal");
            snap.usbFree = root.optLong("usbfree");
            parseSegments(root, snap.segs);
            return snap;
        } catch (Exception e) {
            lastError = e.toString();
            snap.error = lastError;
            Log.w(TAG, "snapshot failed: " + e);
            return snap;
        }
    }

    static List<Seg> list(Context ctx) {
        List<Seg> out = new ArrayList<>();
        lastError = "";
        try {
            String body = httpGetRetry(base(ctx) + "/list", 1500, 5000);
            JSONObject root = new JSONObject(body);
            parseSegments(root, out);
        } catch (Exception e) {
            lastError = e.toString();
            Log.w(TAG, "list failed: " + e);
        }
        return out;
    }

    /** 按前缀查一段（找不到返回 null，用于判断文件是否已被清理） */
    static Seg find(Context ctx, String prefix) {
        try {
            for (Seg s : list(ctx)) {
                if (prefix.equals(s.prefix)) return s;
            }
        } catch (Exception e) {
            android.util.Log.w("Remote", "find: " + e);
        }
        return null;
    }

    private static void parseSegments(JSONObject root, List<Seg> out) throws Exception {
        {
            for (String kind : new String[]{"normal", "emergency"}) {
                JSONObject o = root.optJSONObject(kind);
                if (o == null) continue;
                JSONArray arr = o.optJSONArray("segments");
                if (arr == null) continue;
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject s = arr.getJSONObject(i);
                    Seg seg = new Seg();
                    seg.prefix = s.optString("prefix");
                    seg.kind = kind;
                    seg.bytes = s.optLong("bytes");
                    seg.durMs = s.optLong("dur", 0) * 1000L;
                    JSONObject files = s.optJSONObject("files");
                    if (files != null) {
                        for (String ch : new String[]{"rear", "right", "left", "front"}) {
                            JSONObject f = files.optJSONObject(ch);
                            if (f == null) continue;
                            FileInfo fi = new FileInfo();
                            fi.name = f.optString("name");
                            fi.size = f.optLong("size");
                            if (!fi.name.isEmpty()) seg.files.put(ch, fi);
                        }
                    }
                    out.add(seg);
                }
            }
        }
    }

    /** 下载整个文件到缓存目录；已存在且大小一致则复用 */
    static File fetch(Context ctx, Seg seg, String channel) {
        FileInfo fi = seg.files.get(channel);
        if (fi == null) return null;
        File dir = new File(ctx.getCacheDir(), "remote");
        dir.mkdirs();
        File out = new File(dir, fi.name);
        if (out.exists() && out.length() == fi.size) return out;
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/get?kind=" + seg.kind + "&name=" + fi.name).openConnection();
            c.setConnectTimeout(3000);
            c.setReadTimeout(15000);
            try (InputStream in = c.getInputStream(); FileOutputStream fos = new FileOutputStream(out)) {
                byte[] buf = new byte[1 << 16];
                int n;
                while ((n = in.read(buf)) > 0) fos.write(buf, 0, n);
            }
            c.disconnect();
            return out;
        } catch (Exception e) {
            Log.w(TAG, "fetch failed " + fi.name + ": " + e);
            out.delete();
            return null;
        }
    }

    /** 只取文件开头一段（做缩略图用，SPS/PPS + 首个 I 帧都在前面） */
    static byte[] fetchHead(Context ctx, Seg seg, String channel, int length) {
        FileInfo fi = seg.files.get(channel);
        if (fi == null) return null;
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/get?kind=" + seg.kind + "&name=" + fi.name).openConnection();
            c.setConnectTimeout(1500);
            c.setReadTimeout(5000);
            c.setRequestProperty("Range", "bytes=0-" + (length - 1));
            try (InputStream in = c.getInputStream()) {
                ByteArrayOutputStream bos = new ByteArrayOutputStream();
                byte[] buf = new byte[1 << 15];
                int n;
                while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
                return bos.toByteArray();
            } finally {
                c.disconnect();
            }
        } catch (Exception e) {
            return null;
        }
    }

    /** 取该分段的四路缩略图（320x200 NV12 x4） */
    static File fetchThumb(Context ctx, Seg seg) {
        File dir = new File(ctx.getCacheDir(), "thumb");
        dir.mkdirs();
        File out = new File(dir, seg.prefix + ".thumb");
        if (out.exists() && out.length() > 10000) return out;
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/thumb?kind=" + seg.kind + "&prefix=" + seg.prefix).openConnection();
            c.setConnectTimeout(1500);
            c.setReadTimeout(5000);
            if (c.getResponseCode() != 200) return null;
            try (InputStream in = c.getInputStream(); FileOutputStream fos = new FileOutputStream(out)) {
                byte[] buf = new byte[1 << 15];
                int n;
                while ((n = in.read(buf)) > 0) fos.write(buf, 0, n);
            }
            c.disconnect();
            return out.length() > 10000 ? out : null;
        } catch (Exception e) {
            return null;
        }
    }

    /** 现在是否在录（/status 的 rec=1） */
    static boolean isRecording(Context ctx) {
        String st = statusText(ctx);
        if (st == null) return false;
        for (String line : st.split("\n")) {
            if (line.startsWith("rec=")) return "1".equals(line.substring(4).trim());
        }
        return false;
    }

    /** 开始/暂停录制（daemon 会按「自动/手动」模式分别处理） */
    static boolean setRecording(Context ctx, boolean record) {
        String r = ctl(ctx, record ? "resume" : "pause");
        return r != null && r.startsWith("OK");
    }

    // ==================== 导出 MP4（扫码存相册） ====================

    /** /export 的任务状态 */
    static final class ExportJob {
        String id = "";
        String state = "";      // running | done | failed
        String url = "";        // 完成后才有：手机可直接下载的绝对地址
        String name = "";       // dashcam_YYYYMMDD_HHMMSS.mp4
        String error = "";
        int progress = 0;
        long bytes = 0;
        long durSec = 0;

        boolean done() { return "done".equals(state); }
        boolean failed() { return "failed".equals(state); }
    }

    private static String readResponse(HttpURLConnection c) throws Exception {
        int code = c.getResponseCode();
        InputStream in = code >= 400 ? c.getErrorStream() : c.getInputStream();
        if (in == null) return "";
        return readAll(in);
    }

    private static ExportJob parseJob(String body) {
        try {
            JSONObject o = new JSONObject(body);
            ExportJob j = new ExportJob();
            j.id = o.optString("id", "");
            j.state = o.optString("state", "");
            j.url = o.optString("url", "");
            j.name = o.optString("name", "");
            j.error = o.optString("error", "");
            j.progress = o.optInt("progress", 0);
            j.bytes = o.optLong("bytes", 0);
            j.durSec = o.optLong("dur", 0);
            return j;
        } catch (Exception e) {
            lastError = "返回格式不对：" + body;
            return null;
        }
    }

    /** 开始合成：prefixes 用逗号分隔（≤5 段） */
    static ExportJob exportStart(Context ctx, String prefixes) {
        lastError = "";
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/export?prefixes=" + prefixes).openConnection();
            c.setConnectTimeout(2500);
            c.setReadTimeout(8000);
            c.setRequestMethod("POST");
            c.setDoOutput(true);          // 无 body，发 Content-Length: 0
            c.getOutputStream().close();
            String body = readResponse(c);
            c.disconnect();
            ExportJob j = parseJob(body);
            if (j == null) return null;
            if (j.id.isEmpty()) {
                lastError = j.error.isEmpty() ? "启动失败" : j.error;
                return null;
            }
            return j;
        } catch (Exception e) {
            lastError = String.valueOf(e);
            Log.w(TAG, "exportStart failed: " + e);
            return null;
        }
    }

    /** 查合成进度 */
    static ExportJob exportStatus(Context ctx, String id) {
        try {
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/export/" + id).openConnection();
            c.setConnectTimeout(1500);
            c.setReadTimeout(4000);
            String body = readResponse(c);
            c.disconnect();
            return parseJob(body);
        } catch (Exception e) {
            lastError = String.valueOf(e);
            return null;
        }
    }

    /** 让 daemon 给任意文本画二维码（导出下载地址用它） */
    static byte[] qrPng(Context ctx, String text) {
        try {
            String enc = java.net.URLEncoder.encode(text, "UTF-8");
            HttpURLConnection c = (HttpURLConnection) new URL(
                    base(ctx) + "/qr.png?u=" + enc).openConnection();
            c.setConnectTimeout(1500);
            c.setReadTimeout(4000);
            if (c.getResponseCode() != 200) return null;
            try (InputStream in = c.getInputStream()) {
                ByteArrayOutputStream bos = new ByteArrayOutputStream();
                byte[] buf = new byte[1 << 14];
                int n;
                while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
                return bos.toByteArray();
            } finally {
                c.disconnect();
            }
        } catch (Exception e) {
            Log.w(TAG, "qrPng failed: " + e);
            return null;
        }
    }

    private static String readAll(InputStream in) throws Exception {
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        byte[] buf = new byte[1 << 13];
        int n;
        while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
        in.close();
        return bos.toString("UTF-8");
    }
}
