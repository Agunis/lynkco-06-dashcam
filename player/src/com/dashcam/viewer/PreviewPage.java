package com.dashcam.viewer;

import android.app.Activity;
import android.graphics.Bitmap;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.widget.ImageView;
import android.widget.TextView;

import java.io.DataInputStream;
import java.io.EOFException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * 实时预览：从录制进程的 abstract unix socket 收 5fps 四路小图（320×200 NV12）。
 * 开销很小：录制端只做抽样缩放，不额外占用编解码器。
 */
public class PreviewPage extends android.content.ContextWrapper {
    private final android.app.Activity host;
    private final android.view.View root;
    private final Runnable onClose;
    private static final String TAG = "DashCamPreview";
    private static final String SOCKET = "dashcam_preview";
    private static final int MAGIC = 0x31505644;

    private final ImageView[] views = new ImageView[4];
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile boolean running = true;
    private Thread worker;
    private TextView status;

    PreviewPage(android.app.Activity host, android.view.View root, Runnable onClose) {
        super(host);
        this.host = host;
        this.root = root;
        this.onClose = onClose;
        if (!Integrity.isValid(host)) {
            Integrity.block(host);
            return;
        }
        views[0] = root.findViewById(R.id.pv0);
        views[1] = root.findViewById(R.id.pv1);
        views[2] = root.findViewById(R.id.pv2);
        views[3] = root.findViewById(R.id.pv3);
        status = root.findViewById(R.id.preview_status);
        root.findViewById(R.id.back).setOnClickListener(v -> { if (onClose != null) onClose.run(); });

        worker = new Thread(this::loop, "preview-client");
        worker.start();
    }

    private void loop() {
        LocalSocket socket = null;
        try {
            socket = new LocalSocket();
            while (running) {
                try {
                    socket.connect(new LocalSocketAddress(SOCKET, LocalSocketAddress.Namespace.ABSTRACT));
                    break;
                } catch (Exception e) {
                    ui.post(() -> status.setText("正在连接录制进程…"));
                    Thread.sleep(2000);
                }
            }
            if (!running) return;
            DataInputStream in = new DataInputStream(socket.getInputStream());
            ui.post(() -> status.setText("已连接"));
            Log.i(TAG, "connected");

            while (running) {
                byte[] head = new byte[16];
                in.readFully(head);
                ByteBuffer hb = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
                int magic = hb.getInt();
                int w = hb.getShort() & 0xffff;
                int h = hb.getShort() & 0xffff;
                int ch = hb.get() & 0xff;
                hb.position(12);
                int size = hb.getInt();
                if (magic != MAGIC || w <= 0 || h <= 0 || ch <= 0 || size <= 0) {
                    Log.w(TAG, "bad header");
                    break;
                }
                byte[][] frames = new byte[ch][size];
                for (int i = 0; i < ch; i++) in.readFully(frames[i]);

                Bitmap[] bmps = new Bitmap[ch];
                for (int i = 0; i < ch; i++) {
                    bmps[i] = nv12ToBitmap(frames[i], w, h);
                }
                ui.post(() -> {
                    // daemon 输出顺序 rear,right,left,front；界面顺序 前,左,右,后
                    // 注意：这里必须和 preview.xml 里 pv0..pv3 的标签顺序一致
                    int[] map = {3, 2, 1, 0};
                    for (int i = 0; i < views.length && i < map.length; i++) {
                        Bitmap b = map[i] < bmps.length ? bmps[map[i]] : null;
                        if (b != null) views[i].setImageBitmap(b);
                    }
                });
            }
        } catch (EOFException eof) {
            ui.post(() -> status.setText("连接已断开"));
        } catch (Exception e) {
            Log.w(TAG, "preview failed: " + e);
            ui.post(() -> status.setText("预览不可用"));
        } finally {
            try {
                if (socket != null) socket.close();
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
    }

    private static Bitmap nv12ToBitmap(byte[] data, int w, int h) {
        int[] px = new int[w * h];
        int uvOffset = w * h;
        for (int y = 0; y < h; y++) {
            int yRow = y * w;
            int uvRow = uvOffset + (y / 2) * w;
            for (int x = 0; x < w; x++) {
                int Y = data[yRow + x] & 0xff;
                int uvIndex = uvRow + (x / 2) * 2;
                int U = data[uvIndex] & 0xff;
                int V = data[uvIndex + 1] & 0xff;
                int c = Y - 16, d = U - 128, e = V - 128;
                int r = (298 * c + 409 * e + 128) >> 8;
                int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
                int bl = (298 * c + 516 * d + 128) >> 8;
                r = r < 0 ? 0 : (r > 255 ? 255 : r);
                g = g < 0 ? 0 : (g > 255 ? 255 : g);
                bl = bl < 0 ? 0 : (bl > 255 ? 255 : bl);
                px[yRow + x] = 0xff000000 | (r << 16) | (g << 8) | bl;
            }
        }
        return Bitmap.createBitmap(px, w, h, Bitmap.Config.ARGB_8888);
    }

    void onDestroy() {
        running = false;
        if (worker != null) worker.interrupt();
    }
}
