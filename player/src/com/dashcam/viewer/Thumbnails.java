package com.dashcam.viewer;

import android.graphics.Bitmap;
import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.SystemClock;
import android.util.Log;
import android.util.LruCache;

import java.io.File;
import java.io.FileInputStream;
import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * 从 Annex-B 裸流里解出第一帧，作为列表缩略图。
 * 用 MediaCodec + ImageReader 解码，结果做内存缓存。
 */
final class Thumbnails {
    private static final String TAG = "DashCamThumb";
    private static final LruCache<String, Bitmap> CACHE = new LruCache<String, Bitmap>(80) {
        @Override
        protected int sizeOf(String key, Bitmap value) {
            return value.getAllocationByteCount() / 1024;
        }
    };

    private Thumbnails() {}

    static synchronized Bitmap get(File file, int targetW) {
        String key = file.getAbsolutePath() + "@" + targetW;
        Bitmap cached = CACHE.get(key);
        if (cached != null) return cached;
        Bitmap bmp = decode(file, targetW);
        Log.i(TAG, "thumb " + file.getName() + " -> " + (bmp == null ? "null" : bmp.getWidth() + "x" + bmp.getHeight()));
        if (bmp != null) CACHE.put(key, bmp);
        return bmp;
    }

    private static Bitmap decode(File file, int targetW) {
        MediaCodec codec = null;
        try {
            List<byte[]> nals = extractNals(readAll(file));
            if (nals.isEmpty()) return null;

            // 不走 Surface（hantro 解码器对 RGBA 的 ImageReader 不兼容），
            // 直接解到 ByteBuffer，按 NV12 自己转 RGB
            MediaFormat fmt = MediaFormat.createVideoFormat("video/avc", 1280, 800);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, 0x15);  // COLOR_FormatYUV420SemiPlanar
            codec = MediaCodec.createDecoderByType("video/avc");
            codec.configure(fmt, null, null, 0);
            codec.start();

            boolean fedIdr = false;
            for (byte[] nal : nals) {
                int type = nal[0] & 0x1f;
                if (type == 7 || type == 8) {
                    feed(codec, nal, 0);
                } else if (type == 5) {
                    feed(codec, nal, 0);
                    fedIdr = true;
                    break;
                }
            }
            if (!fedIdr) return null;

            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            long deadline = SystemClock.uptimeMillis() + 2000;
            int stride = 1280, sliceHeight = 800;
            while (SystemClock.uptimeMillis() < deadline) {
                int out = codec.dequeueOutputBuffer(info, 100);
                if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    MediaFormat of = codec.getOutputFormat();
                    if (of.containsKey(MediaFormat.KEY_STRIDE)) {
                        stride = of.getInteger(MediaFormat.KEY_STRIDE);
                    }
                    if (of.containsKey("slice-height")) {
                        sliceHeight = of.getInteger("slice-height");
                    }
                    continue;
                }
                if (out < 0) continue;
                if (info.size > 0) {
                    ByteBuffer buf = codec.getOutputBuffer(out);
                    if (buf != null) {
                        buf.position(info.offset);
                        buf.limit(info.offset + info.size);
                        Bitmap bmp = nv12ToBitmap(buf, stride, sliceHeight, 1280, 800, targetW);
                        codec.releaseOutputBuffer(out, false);
                        return bmp;
                    }
                }
                codec.releaseOutputBuffer(out, false);
                break;
            }
            return null;
        } catch (Exception e) {
            Log.w(TAG, "decode thumb failed: " + file.getName() + " " + e);
            return null;
        } finally {
            try {
                if (codec != null) {
                    codec.stop();
                    codec.release();
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
    }

    /** NV12 (Y + interleaved UV) -> ARGB Bitmap，按步长抽样缩小 */
    private static Bitmap nv12ToBitmap(ByteBuffer buf, int stride, int sliceHeight,
                                       int width, int height, int targetW) {
        int step = Math.max(1, width / Math.max(1, targetW));
        int outW = width / step;
        int outH = height / step;
        int[] pixels = new int[outW * outH];
        int uvOffset = stride * sliceHeight;

        for (int y = 0; y < outH; y++) {
            int sy = y * step;
            int yRow = sy * stride;
            int uvRow = uvOffset + (sy / 2) * stride;
            for (int x = 0; x < outW; x++) {
                int sx = x * step;
                int Y = buf.get(yRow + sx) & 0xff;
                int uvIndex = uvRow + (sx / 2) * 2;
                int U = buf.get(uvIndex) & 0xff;
                int V = buf.get(uvIndex + 1) & 0xff;
                // BT.601 有限范围
                int c = Y - 16, d = U - 128, e = V - 128;
                int r = (298 * c + 409 * e + 128) >> 8;
                int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                int b = (298 * c + 516 * d + 128) >> 8;
                r = Math.max(0, Math.min(255, r));
                g = Math.max(0, Math.min(255, g));
                b = Math.max(0, Math.min(255, b));
                pixels[y * outW + x] = 0xff000000 | (r << 16) | (g << 8) | b;
            }
        }
        return Bitmap.createBitmap(pixels, outW, outH, Bitmap.Config.ARGB_8888);
    }

    private static void feed(MediaCodec codec, byte[] nal, long pts) {
        int idx = codec.dequeueInputBuffer(20000);
        if (idx < 0) return;
        ByteBuffer buf = codec.getInputBuffer(idx);
        if (buf == null) return;
        buf.clear();
        buf.put(nal);
        codec.queueInputBuffer(idx, 0, nal.length, pts, 0);
    }

    private static List<byte[]> extractNals(byte[] data) {
        List<byte[]> nals = new ArrayList<>();
        List<Integer> starts = new ArrayList<>();
        int i = 0;
        while (i < data.length - 3) {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                starts.add(i);
                i += 3;
            } else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && i + 3 < data.length
                    && data[i + 3] == 1) {
                starts.add(i);
                i += 4;
            } else {
                i++;
            }
        }
        for (int k = 0; k < starts.size(); k++) {
            int s = starts.get(k);
            int e = (k + 1 < starts.size()) ? starts.get(k + 1) : data.length;
            int hdr = (data[s] == 0 && data[s + 2] == 0) ? 4 : 3;
            byte[] nal = new byte[e - s - hdr];
            System.arraycopy(data, s + hdr, nal, 0, nal.length);
            if (nal.length > 0) nals.add(nal);
        }
        return nals;
    }

    private static byte[] readAll(File f) throws Exception {
        // 只读前 2MB 足够拿到 SPS/PPS + 首个 IDR
        long len = Math.min(f.length(), 2 * 1024 * 1024L);
        byte[] buf = new byte[(int) len];
        try (FileInputStream in = new FileInputStream(f)) {
            int off = 0;
            while (off < len) {
                int n = in.read(buf, off, (int) (len - off));
                if (n <= 0) break;
                off += n;
            }
        }
        return buf;
    }
}
