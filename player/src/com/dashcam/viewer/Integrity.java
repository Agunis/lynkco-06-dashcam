package com.dashcam.viewer;

import android.content.Context;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.util.Log;

import java.io.InputStream;
import java.security.MessageDigest;

/**
 * 防篡改自检：
 * - 检查自身签名是否被替换（重打包后签名会变）
 * - 检查内置打赏码图片是否被换掉
 *
 * 说明：这是提高门槛，不是绝对防护——有人改代码把校验删掉就没用了。
 * 真正的防线是公开 APK 的 SHA-256，让用户核对。
 */
final class Integrity {
    private static final String TAG = "DashCamIntegrity";

    /**
     * 允许的签名证书 SHA-256（小写十六进制）：只有自带的 release.keystore。
     *
     * 3.6 曾试过用 AOSP 平台测试证书重签（想拿 WRITE_SECURE_SETTINGS 等 signature 权限），
     * 实车验证这台车机的 platform 证书**不是** AOSP 那张，权限没授予，3.6.1 已回退。
     * 平台签名的结论见 docs/platform-signing.md。
     */
    static final String[] CERT_SHA256 = {
            "67da5ecbfdcf9dce9e0675ebe7a8a3018ac8013e05fb765320dd98347a895848",
    };
    /** 内置打赏码（打包后）的 SHA-256 */
    static final String QR_SHA256 =
            "558fc6c95453943ae42ab9d46c4231bf093a9454470ce89faa38b84b133a59cd";

    private Integrity() {}

    /** 整体校验：签名 + 打赏码 */
    static boolean isValid(Context ctx) {
        return signatureOk(ctx) && tipQrOk(ctx);
    }

    /** 被篡改时的阻断页（清掉一切后台行为） */
    static void block(Context ctx) {
        Log.w(TAG, "tampered build detected, disabling everything");
        try {
            ctx.stopService(new android.content.Intent(ctx, OverlayService.class));
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        if (ctx instanceof android.app.Activity) {
            android.app.Activity a = (android.app.Activity) ctx;
            a.setContentView(R.layout.blocked);
            a.findViewById(R.id.blocked_exit).setOnClickListener(v -> a.finishAffinity());
        }
    }

    /** APK 签名是否与官方一致 */
    static boolean signatureOk(Context ctx) {
        try {
            PackageManager pm = ctx.getPackageManager();
            PackageInfo pi;
            if (android.os.Build.VERSION.SDK_INT >= 28) {
                pi = pm.getPackageInfo(ctx.getPackageName(), PackageManager.GET_SIGNING_CERTIFICATES);
                Signature[] sigs = pi.signingInfo == null ? null
                        : pi.signingInfo.getApkContentsSigners();
                if (sigs == null || sigs.length == 0) return false;
                return knownCert(sha256(sigs[0].toByteArray()));
            }
            pi = pm.getPackageInfo(ctx.getPackageName(), PackageManager.GET_SIGNATURES);
            if (pi.signatures == null || pi.signatures.length == 0) return false;
            return knownCert(sha256(pi.signatures[0].toByteArray()));
        } catch (Exception e) {
            Log.w(TAG, "signature check failed", e);
            return false;
        }
    }

    /** 打赏码图片是否被替换 */
    static boolean tipQrOk(Context ctx) {
        try (InputStream in = ctx.getResources().openRawResource(R.drawable.tip_qr)) {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
            return QR_SHA256.equals(hex(md.digest()));
        } catch (Exception e) {
            Log.w(TAG, "qr check failed", e);
            return false;
        }
    }

    private static boolean knownCert(String sha256) {
        for (String s : CERT_SHA256) {
            if (s.equals(sha256)) return true;
        }
        return false;
    }

    private static String sha256(byte[] data) throws Exception {
        return hex(MessageDigest.getInstance("SHA-256").digest(data));
    }

    private static String hex(byte[] b) {
        StringBuilder sb = new StringBuilder(b.length * 2);
        for (byte x : b) sb.append(String.format("%02x", x));
        return sb.toString();
    }
}
