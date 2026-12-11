package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.LruCache;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.net.URL;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * 缩略图加载：内存 LRU + **磁盘缓存** + 后台解码（前视摄像头）。
 *
 * 磁盘缓存的意义：时间轴的缩略图以前每次退出 App 都要重新从 daemon 拉一遍
 * （200KB/张 × 几十上百张），所以打开 App 总要先"一片黑→慢慢亮"。
 * 现在第一次拉到的会以 JPEG 存到 App 私有目录（thumbs/），下次直接读本地文件。
 */
class ThumbLoader {
    private static final String TAG = "ThumbLoader";
    /** 默认磁盘缓存上限：500MB（一张约 15~25KB，够存几万张） */
    static final long DEFAULT_MAX_BYTES = 500L * 1024 * 1024;

    /** 读设置里的容量上限（MB），没设置就用默认 500MB */
    static long limitBytes(Context ctx) {
        if (ctx == null) return DEFAULT_MAX_BYTES;
        int mb = ctx.getSharedPreferences("ui", Context.MODE_PRIVATE)
                .getInt("thumb_cache_mb", 500);
        if (mb < 50) mb = 50;
        if (mb > 20000) mb = 20000;
        return mb * 1024L * 1024L;
    }

    /** 当前磁盘缓存占用（字节） */
    static long diskUsage(Context ctx) {
        File dir = dirOf(ctx);
        if (dir == null) return 0;
        long sum = 0;
        File[] all = dir.listFiles();
        if (all != null) for (File f : all) sum += f.length();
        return sum;
    }

    /** 清空缩略图缓存 */
    static int clearDisk(Context ctx) {
        File dir = dirOf(ctx);
        if (dir == null) return 0;
        int n = 0;
        File[] all = dir.listFiles();
        if (all != null) {
            for (File f : all) {
                if (f.delete()) n++;
            }
        }
        return n;
    }

    private static File dirOf(Context ctx) {
        if (ctx == null) return null;
        File base = ctx.getExternalFilesDir(null);
        if (base == null) base = ctx.getFilesDir();
        return base == null ? null : new File(base, "thumbs");
    }

    interface Listener {
        void onLoaded();
    }

    private final LruCache<String, Bitmap> cache = new LruCache<String, Bitmap>(CACHE_BYTES) {
        @Override
        protected int sizeOf(String key, Bitmap value) {
            return value.getAllocationByteCount();
        }
    };
    /** 内存缓存按字节限容：相册一屏 200 格（约 64KB/张）+ 首页时间轴（约 256KB/张）都要装得下 */
    private static final int CACHE_BYTES = 24 * 1024 * 1024;
    private final ExecutorService pool = Executors.newFixedThreadPool(4);
    /** 写盘单独一条线程，避免和下载抢线程池 */
    private final ExecutorService ioPool = Executors.newSingleThreadExecutor();
    private final Set<String> loading = Collections.synchronizedSet(new HashSet<>());
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final File diskDir;
    private final long maxDiskBytes;

    ThumbLoader() {
        this(null);
    }

    ThumbLoader(Context ctx) {
        diskDir = dirOf(ctx);
        maxDiskBytes = limitBytes(ctx);
        if (diskDir != null) diskDir.mkdirs();
    }

    /** 磁盘里有没有这张（有的话就不用再拉低清占位） */
    boolean hasDisk(String key) {
        if (diskDir == null) return false;
        File f = fileFor(key);
        return f.exists() && f.length() > 0;
    }

    Bitmap cached(String key) {
        return cache.get(key);
    }

    void request(String key, String url, Listener l) {
        request(key, key, url, l);
    }

    /** fetchKey 用于去重/重试，storeKey 是实际缓存键（低清先占位、高清再覆盖同一个 key） */
    void request(final String fetchKey, final String storeKey, final String url, final Listener l) {
        if (cache.get(storeKey) != null) return;
        final String key = fetchKey;
        if (!loading.add(key)) return;
        final boolean diskable = diskDir != null && fetchKey.equals(storeKey);   // 只给高清那一路落盘
        pool.execute(() -> {
            Bitmap bmp = null;
            // 1) 先看磁盘缓存
            if (diskable) {
                bmp = readDisk(storeKey);
            }
            // 2) 没有再走网络
            if (bmp == null) {
                try {
                    InputStream in = new URL(url).openStream();
                    BitmapFactory.Options o = new BitmapFactory.Options();
                    o.inSampleSize = 2;
                    bmp = BitmapFactory.decodeStream(in, null, o);
                    in.close();
                } catch (Exception e) {
                    Log.w(TAG, e.toString(), e);
                }
                if (bmp != null && diskable) writeDisk(storeKey, bmp);
            }
            loading.remove(key);
            if (bmp != null) cache.put(storeKey, bmp);   // 低清/高清都写同一个显示 key
            final Bitmap b = bmp;
            if (b != null && l != null) ui.post(l::onLoaded);
        });
    }

    /** 外部已经解码好的图（例如从 MP4 抓的帧）也走同一套缓存/落盘 */
    void put(String key, Bitmap bmp) {
        if (bmp == null) return;
        cache.put(key, bmp);
        if (diskDir != null) writeDisk(key, bmp);
    }

    // ---------------- 磁盘缓存 ----------------

    private File fileFor(String key) {
        // key 形如 "front:20261121_004859"
        String name = key.replace(':', '_').replace('/', '_');
        return new File(diskDir, name + ".jpg");
    }

    private Bitmap readDisk(String key) {
        try {
            File f = fileFor(key);
            if (!f.exists() || f.length() == 0) return null;
            f.setLastModified(System.currentTimeMillis());   // LRU 用
            return BitmapFactory.decodeFile(f.getAbsolutePath());
        } catch (Exception e) {
            Log.w(TAG, "readDisk: " + e);
            return null;
        }
    }

    private void writeDisk(String key, Bitmap bmp) {
        if (diskDir == null) return;
        final String k = key;
        final Bitmap b = bmp;
        ioPool.execute(() -> {
            try {
                File f = fileFor(k);
                FileOutputStream out = new FileOutputStream(f, false);
                b.compress(Bitmap.CompressFormat.JPEG, 88, out);
                out.flush();
                out.close();
                f.setLastModified(System.currentTimeMillis());
                trimDisk();
            } catch (Exception e) {
                Log.w(TAG, "writeDisk: " + e);
            }
        });
    }

    /** 超过容量上限就按最后访问时间删最旧的一批，直到降到 90% 以下 */
    private void trimDisk() {
        try {
            File[] all = diskDir.listFiles();
            if (all == null || all.length == 0) return;
            long total = 0;
            List<File> files = new ArrayList<>();
            Collections.addAll(files, all);
            for (File f : files) total += f.length();
            if (total <= maxDiskBytes) return;
            files.sort((a, b) -> Long.compare(a.lastModified(), b.lastModified()));
            long target = (long) (maxDiskBytes * 0.9);
            int dropped = 0;
            for (File f : files) {
                if (total <= target) break;
                long len = f.length();
                if (f.delete()) {
                    total -= len;
                    dropped++;
                }
            }
            Log.i(TAG, "trimDisk: deleted " + dropped + " files, now " + (total >> 20) + "MB");
        } catch (Exception e) {
            Log.w(TAG, "trimDisk: " + e);
        }
    }
}
