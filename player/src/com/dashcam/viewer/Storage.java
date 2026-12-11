package com.dashcam.viewer;

import android.os.Environment;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileReader;
import java.util.Properties;

/** 录像存储位置：内置 / U 盘 */
final class Storage {
    private static final String TAG = "Storage";

    private Storage() {}

    static File internal() {
        return new File(Environment.getExternalStorageDirectory(), "DashCam");
    }

    /** 扫描外接存储卷（/storage/<UUID>），返回其中的 DashCam 目录 */
    static File usb() {
        File root = new File("/storage");
        File[] vols = root.listFiles();
        if (vols == null) return null;
        for (File vol : vols) {
            String n = vol.getName();
            if (n.equals("emulated") || n.equals("self") || n.startsWith("emulated")) continue;
            File dir = new File(vol, "DashCam");
            if (dir.isDirectory()) return dir;
        }
        return null;
    }

    /** 读取用户偏好：internal / usb（配置固定在内置存储） */
    static String preference() {
        return preference(null);
    }

    static String preference(android.content.Context ctx) {
        Properties p = new Properties();
        // 先读 daemon 默认，再读用户设置（后者覆盖前者）
        File appDir = ctx != null ? ctx.getExternalFilesDir(null) : null;
        File[] files = {
                new File(internal(), "settings.conf"),
                new File(internal(), "settings_app.conf"),
                appDir == null ? null : new File(appDir, "settings_app.conf"),
        };
        for (File f : files) {
            if (f == null) continue;
            if (!f.exists()) continue;
            try (BufferedReader r = new BufferedReader(new FileReader(f))) {
                String line;
                while ((line = r.readLine()) != null) {
                    int i = line.indexOf('=');
                    if (i > 0) p.setProperty(line.substring(0, i).trim(), line.substring(i + 1).trim());
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        return p.getProperty("storage", "internal");
    }

    /** 紧急录像目录（与 DashCam 同级） */
    static File internalEmergency() {
        return new File(internal().getParentFile(), "DashCam_Emergency");
    }

    static File emergencyDir() {
        if (usbPreferred()) {
            File u = usb();
            if (u != null && u.getParentFile() != null) {
                return new File(u.getParentFile(), "DashCam_Emergency");
            }
        }
        return internalEmergency();
    }

    /** U 盘实际名称（卷 UUID），读 daemon 心跳；取不到再试 StorageManager */
    static String usbName(android.content.Context ctx) {
        if (ctx != null) {
            File status = new File(ctx.getExternalFilesDir(null), "status.txt");
            if (status.exists()) {
                try (BufferedReader r = new BufferedReader(new FileReader(status))) {
                    String line;
                    while ((line = r.readLine()) != null) {
                        if (line.startsWith("usbname=")) {
                            String v = line.substring(8).trim();
                            if (!v.isEmpty()) return v;
                        }
                    }
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            }
            try {
                android.os.storage.StorageManager sm =
                        (android.os.storage.StorageManager) ctx.getSystemService(
                                android.content.Context.STORAGE_SERVICE);
                for (android.os.storage.StorageVolume v : sm.getStorageVolumes()) {
                    String uuid = v.getUuid();
                    if (uuid != null && !uuid.isEmpty() && v.isRemovable()) return uuid;
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        return null;
    }

    static boolean usbPreferred() {
        return "usb".equals(preference());
    }

    static boolean usbMissing() {
        return usbPreferred() && usb() == null;
    }

    /** 实际写入/读取的目录：U 盘没插就回落到内置 */
    static File resolve() {
        if (usbPreferred()) {
            File u = usb();
            if (u != null) return u;
        }
        return internal();
    }
}
