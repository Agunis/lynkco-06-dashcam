package com.dashcam.viewer;

import android.app.Activity;
import android.graphics.Bitmap;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.widget.TextView;

import java.io.FileInputStream;
import java.io.InputStream;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * 高清实时预览：直接映射引擎的共享内存（memfd），零拷贝拿 1280x800 的
 * 2x2 马赛克（前/右/左/后），不再走网络/HLS，也不在 Java 里做逐像素转换。
 *
 * 协议：abstract socket "dashcam_preview_hd" → 收一个 memfd；
 *       内存布局 [Header 32B][slot0 RGBA][slot1 RGBA]，双缓冲，读 header.slot。
 */
public class LivePreviewPage extends android.content.ContextWrapper {
    private final android.app.Activity host;
    private final android.view.View root;
    private final Runnable onClose;
    private static final String TAG = "DashCamLive";
    private static final String SOCKET = "dashcam_preview_hd";
    private static final int MAGIC = 0x31504844;   // "DHP1"
    private static final int HDR = 40;

    private MosaicView mosaic;
    private TextView status;
    private android.view.View recOverlay;
    private TextView recOverlayHint;
    private volatile boolean running = true;
    private volatile boolean recording = true;     // 由 /status 的 rec= 同步
    private Thread worker;
    private Thread recPoll;
    private final Handler ui = new Handler(Looper.getMainLooper());
    private Bitmap bitmap;

    LivePreviewPage(android.app.Activity host, android.view.View root, Runnable onClose) {
        super(host);
        this.host = host;
        this.root = root;
        this.onClose = onClose;
        if (!Integrity.isValid(host)) {
            Integrity.block(host);
            return;
        }
        mosaic = root.findViewById(R.id.mosaic);
        status = root.findViewById(R.id.preview_status);
        recOverlay = root.findViewById(R.id.recOverlay);
        recOverlayHint = root.findViewById(R.id.recOverlayHint);
        root.findViewById(R.id.back).setOnClickListener(v -> { if (onClose != null) onClose.run(); });
        recOverlay.setOnClickListener(v -> startRecording());
        worker = new Thread(this::loop, "live-share");
        worker.start();
        recPoll = new Thread(this::pollRecording, "preview-rec");
        recPoll.start();
    }

    private void loop() {
        boolean everOk = false;
        while (running) {
            LocalSocket s = null;
            try {
                s = new LocalSocket();
                s.connect(new LocalSocketAddress(SOCKET, LocalSocketAddress.Namespace.ABSTRACT));
                InputStream in = s.getInputStream();
                byte[] one = new byte[1];
                int n = in.read(one);
                java.io.FileDescriptor[] fds = s.getAncillaryFileDescriptors();
                if (n <= 0 || fds == null || fds.length == 0) {
                    throw new Exception("no fd received");
                }
                ParcelFileDescriptor pfd = ParcelFileDescriptor.dup(fds[0]);
                // 用 FileChannel.map 映射 memfd（SharedMemory.fromFileDescriptor 在本机不可用）
                FileChannel ch = new FileInputStream(pfd.getFileDescriptor()).getChannel();
                java.nio.ByteBuffer hdr = ch.map(FileChannel.MapMode.READ_ONLY, 0, HDR);
                hdr.order(ByteOrder.LITTLE_ENDIAN);
                int magic = hdr.getInt(0);
                if (magic != MAGIC) throw new IllegalStateException("bad magic " + Integer.toHexString(magic));
                int w = hdr.getInt(12), h = hdr.getInt(16);
                long size = HDR + (long) w * h * 4 * 2;
                MappedByteBuffer map = ch.map(FileChannel.MapMode.READ_ONLY, 0, size);
                map.order(ByteOrder.LITTLE_ENDIAN);
                everOk = true;
                ui.post(() -> setStatus("1280×800"));
                pollFrames(map);
            } catch (Throwable e) {
                Log.w(TAG, "share: " + e);
            } finally {
                try {
                    if (s != null) s.close();
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            }
            if (!running) break;
            if (!everOk && recording) {
                ui.post(() -> {
                    setStatus("退回低清预览");
                    try {
                        if (host instanceof MainActivity) {
                            ((MainActivity) host).showPreviewPage();
                        }
                    } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                    if (onClose != null) onClose.run();
                });
                return;
            }
            try {
                Thread.sleep(1000);
            } catch (InterruptedException ignored) {
            }
        }
    }

    private void pollFrames(java.nio.ByteBuffer map) throws InterruptedException {
        int lastSeq = -1;
        while (running) {
            int magic = map.getInt(0);
            if (magic != MAGIC) throw new IllegalStateException("bad magic");
            // seqlock：写前 seq 为奇数；读完再验一次，不一致就丢弃重读
            int s1 = map.getInt(4);
            if ((s1 & 1) == 0 && s1 != lastSeq) {
                int slot = map.getInt(8);
                int w = map.getInt(12);
                int h = map.getInt(16);
                int frameBytes = w * h * 4;
                int off = HDR + slot * frameBytes;
                if (bitmap == null || bitmap.getWidth() != w || bitmap.getHeight() != h) {
                    bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
                    final Bitmap b = bitmap;
                    ui.post(() -> mosaic.setBitmap(b));
                }
                map.position(off);
                map.limit(off + frameBytes);
                bitmap.copyPixelsFromBuffer(map);
                map.limit(map.capacity());
                int s2 = map.getInt(4);
                if (s1 == s2) {
                    lastSeq = s1;
                    long ptsUs = map.getLong(24);
                    ui.post(() -> mosaic.invalidate());
                }
            }
            Thread.sleep(15);   // ~60Hz 轮询 header，出帧 8fps
        }
    }

    /** 每 2 秒看一次是否在录：没在录就把「开始录制」盖上来 */
    private void pollRecording() {
        while (running) {
            boolean on = Remote.isRecording(this);
            if (on != recording) {
                recording = on;
                ui.post(() -> applyRecordingState(on));
            }
            try {
                Thread.sleep(2000);
            } catch (InterruptedException ignored) {
                return;
            }
        }
    }

    private void applyRecordingState(boolean on) {
        if (recOverlay == null) return;
        recOverlay.setVisibility(on ? android.view.View.GONE : android.view.View.VISIBLE);
        setStatus(on ? "录制中" : "未录制");
    }

    /** 点中间的大图标：开始录制（自动/手动模式由 daemon 判断） */
    private void startRecording() {
        if (recOverlayHint != null) recOverlayHint.setText("正在开始录制…");
        new Thread(() -> {
            boolean ok = Remote.setRecording(this, true);
            boolean on = false;
            for (int i = 0; i < 12; i++) {
                try {
                    Thread.sleep(400);
                } catch (InterruptedException ignored) {
                    break;
                }
                if (Remote.isRecording(this)) {
                    on = true;
                    break;
                }
            }
            final boolean fon = on;
            recording = on;
            ui.post(() -> {
                if (recOverlayHint != null) {
                    recOverlayHint.setText(fon ? "当前没有在录制"
                            : (ok ? "没起来，再点一次试试" : "录制进程没在跑？"));
                }
                applyRecordingState(fon);
            });
        }, "preview-start-rec").start();
    }

    private void setStatus(String s) {
        if (status != null) status.setText(s);
    }

    void onDestroy() {
        running = false;
        if (worker != null) worker.interrupt();
        if (recPoll != null) recPoll.interrupt();
    }
}
