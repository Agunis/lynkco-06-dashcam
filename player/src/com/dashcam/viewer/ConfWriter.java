package com.dashcam.viewer;

import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.BufferedReader;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

/**
 * 设置文件的唯一写入者。
 *
 * 之前有两个写入方：设置页 save()（UI 线程，整份重写）和 toggleRecording()（后台线程，
 * 读-改-写 paused 一行）。两边交错时后写的那份会把先写的那份覆盖掉 ——
 * 典型表现是"点了暂停又去改设置，录制自己又开始了"。
 *
 * 现在所有写操作排进同一个单线程队列（FIFO），整份写走临时文件 + rename 原子替换，
 * rename 失败只重试、不再退化成截断写（截断会把文件写坏，daemon 只能整份忽略）。
 */
final class ConfWriter {
    private static final String TAG = "ConfWriter";

    interface Done {
        void onDone(boolean ok);
    }

    private static final ExecutorService EXEC = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "conf-writer");
        t.setDaemon(true);
        return t;
    });

    /** 待写的整份内容：只保留最新一份，避免拖动滑块时堆积 */
    private static final AtomicReference<String> PENDING = new AtomicReference<>();
    private static final AtomicBoolean DRAIN_QUEUED = new AtomicBoolean(false);

    private ConfWriter() {}

    /** 整份重写（body 里不含 #sum，内部会补） */
    static void write(File conf, String body) {
        PENDING.set(body);
        if (!DRAIN_QUEUED.compareAndSet(false, true)) return;
        EXEC.execute(() -> {
            try {
                String b;
                while ((b = PENDING.getAndSet(null)) != null) {
                    writeAtomic(conf, withSum(b));
                }
            } finally {
                DRAIN_QUEUED.set(false);
            }
        });
    }

    /** 只改 paused（和 rec_mode）两行，走同一个队列，保证不和整份写交错 */
    static void patchPaused(File conf, boolean paused, int recMode, Done cb) {
        EXEC.execute(() -> {
            boolean ok = false;
            try {
                StringBuilder sb = new StringBuilder();
                boolean found = false;
                if (conf.exists()) {
                    try (BufferedReader r = new BufferedReader(new FileReader(conf))) {
                        String line;
                        while ((line = r.readLine()) != null) {
                            if (line.startsWith("paused=")) {
                                sb.append("paused=").append(paused ? 1 : 0).append('\n');
                                found = true;
                            } else if (line.startsWith("rec_mode=")) {
                                sb.append("rec_mode=").append(recMode).append('\n');
                            } else if (line.startsWith("#sum=")) {
                                // 丢掉旧校验行
                            } else {
                                sb.append(line).append('\n');
                            }
                        }
                    }
                }
                if (!found) sb.append("paused=").append(paused ? 1 : 0).append('\n');
                ok = writeAtomic(conf, withSum(sb.toString()));
            } catch (Exception e) {
                android.util.Log.w("DashCamSettings", "patchPaused failed", e);
            }
            final boolean okf = ok;
            if (cb != null) cb.onDone(okf);
        });
    }

    private static String withSum(String body) {
        StringBuilder clean = new StringBuilder();
        for (String line : body.split("\n")) {
            if (line.startsWith("#sum=")) continue;
            clean.append(line).append('\n');
        }
        String b = clean.toString();
        return b + String.format(Locale.US, "#sum=%08x\n", crcOf(b));
    }

    private static boolean writeAtomic(File conf, String full) {
        byte[] bytes = full.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        File dir = conf.getParentFile();
        if (dir != null) dir.mkdirs();
        File tmp = new File(dir, conf.getName() + ".tmp");
        try {
            try (FileOutputStream out = new FileOutputStream(tmp, false)) {
                out.write(bytes);
                out.flush();
                try {
                    out.getFD().sync();
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            }
            chmod666(tmp);
            for (int i = 0; i < 3; i++) {
                if (tmp.renameTo(conf)) {
                    chmod666(conf);
                    return true;
                }
                try {
                    Thread.sleep(30);
                } catch (InterruptedException ignored) {
                }
            }
            android.util.Log.w("DashCamSettings", "rename failed for " + conf);
            return false;
        } catch (Exception e) {
            android.util.Log.w("DashCamSettings", "write conf failed", e);
            return false;
        } finally {
            if (tmp.exists()) tmp.delete();
        }
    }

    private static void chmod666(File f) {
        try {
            java.lang.reflect.Method m = File.class.getMethod("setReadable", boolean.class, boolean.class);
            m.invoke(f, true, false);
            m.invoke(f, false, false);
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        try {
            Runtime.getRuntime().exec(new String[]{"chmod", "666", f.getAbsolutePath()}).waitFor();
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
    }

    /** 与 daemon 一致的 CRC32（标准 zlib 多项式） */
    static long crcOf(String s) {
        java.util.zip.CRC32 crc = new java.util.zip.CRC32();
        byte[] b = s.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        crc.update(b, 0, b.length);
        return crc.getValue();
    }
}
