package com.dashcam.viewer;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.security.MessageDigest;

/**
 * 从自己的服务器（群晖 NAS）检查更新并静默安装。
 *
 * 约定的 manifest（version.json）：
 * {
 *   "versionName": "1.1.1",
 *   "versionCode": 1234,
 *   "apk": "dashcam_1.1.1.apk",     // 相对 manifest 所在目录，也可以写绝对 URL
 *   "sha256": "....",               // APK 的 SHA-256（小写 hex）
 *   "notes": "更新说明"
 * }
 *
 * 安装走 root：adb push 到 /data/local/tmp 再 `pm install -r`（不弹系统安装界面）。
 * 安装前后都会校验：SHA-256 + APK 签名证书必须等于 Integrity.CERT_SHA256。
 */
final class Updater {
    private static final String TAG = "DashCamUpdate";
    private static final String REMOTE = "/data/local/tmp/dashcam_update.apk";

    static final class Info {
        String versionName = "";
        int versionCode = 0;
        String apk = "";
        String sha256 = "";
        String notes = "";
        long size;
    }

    interface Cb {
        void done(String err, Info info);
    }

    private Updater() {}

    /** 读版本号 */
    static int currentCode(Context c) {
        try {
            return c.getPackageManager().getPackageInfo(c.getPackageName(), 0).versionCode;
        } catch (Exception e) {
            return 0;
        }
    }

    /** 拉 version.json 并解析（不判断"是不是更新"，调用方自己比版本号） */
    static Info fetch(String manifestUrl) throws Exception {
        String json = httpGet(manifestUrl);
        Info i = new Info();
        i.versionName = str(json, "versionName");
        i.versionCode = (int) num(json, "versionCode");
        i.apk = str(json, "apk");
        i.sha256 = str(json, "sha256").toLowerCase();
        i.notes = str(json, "notes");
        if (i.apk.isEmpty()) throw new Exception("manifest 里没有 apk 字段");
        if (!i.apk.startsWith("http")) {
            int cut = manifestUrl.lastIndexOf('/');
            i.apk = (cut > 0 ? manifestUrl.substring(0, cut + 1) : "") + i.apk;
        }
        return i;
    }

    /** 下载 + 校验 + 安装。返回 null 表示成功，否则是错误说明 */
    static String install(Context ctx, Info info) {
        try {
            byte[] apk = downloadApk(info.apk);
            info.size = apk.length;
            if (apk.length < 1024 * 1024) {
                return "下载不完整（只有 " + apk.length + " 字节），请重试";
            }
            if (!(apk.length > 4 && apk[0] == 'P' && apk[1] == 'K' && apk[2] == 3 && apk[3] == 4)) {
                return "更新地址返回的不是 APK（可能是网页或错误页），请检查更新地址";
            }
            String sha = sha256(apk);
            if (!info.sha256.isEmpty() && !sha.equalsIgnoreCase(info.sha256)) {
                return "校验失败：sha256 不一致（文件不完整或服务器上换了包），请重试";
            }
            // 写到自己的目录，做签名校验
            File f = new File(ctx.getExternalFilesDir(null), "update.apk");
            FileOutputStream out = new FileOutputStream(f);
            out.write(apk);
            out.close();
            String sigErr = verifySignature(ctx, f.getAbsolutePath());
            if (sigErr != null) return sigErr;
            String verErr = verifyPackage(ctx, f.getAbsolutePath());
            if (verErr != null) return verErr;

            Adb adb = new Adb();
            try {
                adb.connect();
                adb.ensureRoot();
                // 首选：直接让 root 的 pm 读 App 自己目录里的 APK。
                // 以前是 base64 塞 5MB 到 /data/local/tmp，中途断了就留个坏包，
                // pm install 报 "Failed to parse APK file"（车友就是这么中的）。
                String local = f.getAbsolutePath();
                try {
                    adb.exec("chmod 666 " + local + " 2>/dev/null");
                } catch (Exception ignored) {
                }
                String direct = adb.exec("pm install -r '" + local + "' 2>&1");
                Log.i(TAG, "pm install (local) -> " + direct);
                if (direct != null && direct.contains("Success")) {
                    f.delete();
                    return null;
                }
                Log.w(TAG, "direct install failed, fallback to push: " + direct);
                adb.removeRemote(REMOTE);          // 先清掉可能残留的旧坏包
                adb.push(REMOTE, apk);             // push 内部会核对远端字节数
                long remote = adb.remoteSize(REMOTE);
                if (remote != apk.length) {
                    adb.removeRemote(REMOTE);
                    return "写入车机失败（" + remote + "/" + apk.length + " 字节），请重试";
                }
                String r = adb.exec("pm install -r " + REMOTE + " 2>&1");
                Log.i(TAG, "pm install -> " + r);
                if (r != null && r.contains("Success")) {
                    adb.removeRemote(REMOTE);
                    return null;
                }
                adb.removeRemote(REMOTE);          // 别把坏包留给下次
                return "安装失败：" + r;
            } finally {
                adb.close();
            }
        } catch (Exception e) {
            Log.w(TAG, "install: " + e);
            return e.toString();
        }
    }

    /** 下载 APK：2 次重试，并核对 Content-Length（车机网络抖动很常见） */
    private static byte[] downloadApk(String url) throws Exception {
        Exception last = null;
        for (int i = 0; i < 2; i++) {
            try {
                byte[] b = httpGetBytes(url);
                if (b.length > 0) return b;
                last = new Exception("下载到 0 字节");
            } catch (Exception e) {
                last = e;
                Log.w(TAG, "download attempt " + (i + 1) + ": " + e);
                try {
                    Thread.sleep(800);
                } catch (InterruptedException ignored) {
                }
            }
        }
        throw last == null ? new Exception("下载失败") : last;
    }

    /** 包名必须是自己、版本号必须比当前高（服务器上放旧包/别人的包时给个明白话） */
    private static String verifyPackage(Context ctx, String path) {
        try {
            PackageManager pm = ctx.getPackageManager();
            PackageInfo pi = pm.getPackageArchiveInfo(path, 0);
            if (pi == null) return "这个 APK 读不出来（文件损坏），请重试";
            if (!ctx.getPackageName().equals(pi.packageName)) {
                return "包名不匹配（" + pi.packageName + "），不是四路记录仪的更新包";
            }
            int cur = pm.getPackageInfo(ctx.getPackageName(), 0).versionCode;
            if (pi.versionCode <= cur) {
                return "这个包不比当前版本新（vc " + pi.versionCode + "，当前 " + cur
                        + "）：服务器上可能还是旧包";
            }
            return null;
        } catch (Exception e) {
            return "包信息读取失败：" + e;
        }
    }

    /** 签名必须和当前包一致（防中间人替换 APK） */
    private static String verifySignature(Context ctx, String path) {
        try {
            PackageManager pm = ctx.getPackageManager();
            PackageInfo pi = pm.getPackageArchiveInfo(path, PackageManager.GET_SIGNATURES);
            if (pi == null || pi.signatures == null || pi.signatures.length == 0) {
                return "签名校验失败：读不到签名";
            }
            Signature s = pi.signatures[0];
            String sha = sha256(s.toByteArray());
            for (String allow : Integrity.CERT_SHA256) {
                if (allow.equalsIgnoreCase(sha)) return null;
            }
            return "签名校验失败：证书不匹配";
        } catch (Exception e) {
            return "签名校验失败：" + e;
        }
    }

    // ---------------- 工具 ----------------

    private static String httpGet(String url) throws Exception {
        return new String(httpGetBytes(url), "UTF-8");
    }

    private static byte[] httpGetBytes(String url) throws Exception {
        HttpURLConnection c = (HttpURLConnection) new URL(url).openConnection();
        c.setConnectTimeout(8000);
        c.setReadTimeout(30000);
        c.setInstanceFollowRedirects(true);
        try {
            int code = c.getResponseCode();
            if (code / 100 != 2) throw new Exception("HTTP " + code);
            String ct = c.getContentType();
            if (ct != null && ct.toLowerCase().contains("text/html")) {
                throw new Exception("服务器返回的是网页（" + ct + "），不是 APK");
            }
            long declared = c.getContentLength();       // 未知时是 -1
            InputStream in = c.getInputStream();
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[65536];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            in.close();
            if (declared > 0 && out.size() != declared) {
                throw new Exception("下载不完整（" + out.size() + "/" + declared + " 字节）");
            }
            return out.toByteArray();
        } finally {
            c.disconnect();
        }
    }

    static String sha256(byte[] data) {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] d = md.digest(data);
            StringBuilder sb = new StringBuilder();
            for (byte b : d) sb.append(String.format("%02x", b));
            return sb.toString();
        } catch (Exception e) {
            return "";
        }
    }

    private static String str(String json, String key) {
        String pat = "\"" + key + "\"";
        int i = json.indexOf(pat);
        if (i < 0) return "";
        int c = json.indexOf(':', i);
        if (c < 0) return "";
        int q1 = json.indexOf('"', c + 1);
        if (q1 < 0) return "";
        int q2 = json.indexOf('"', q1 + 1);
        if (q2 < 0) return "";
        return json.substring(q1 + 1, q2);
    }

    private static long num(String json, String key) {
        String pat = "\"" + key + "\"";
        int i = json.indexOf(pat);
        if (i < 0) return 0;
        int c = json.indexOf(':', i);
        if (c < 0) return 0;
        int e = c + 1;
        while (e < json.length() && "0123456789".indexOf(json.charAt(e)) < 0) e++;
        int s2 = e;
        while (e < json.length() && "0123456789".indexOf(json.charAt(e)) >= 0) e++;
        try {
            return Long.parseLong(json.substring(s2, e));
        } catch (Exception ex) {
            return 0;
        }
    }
}
