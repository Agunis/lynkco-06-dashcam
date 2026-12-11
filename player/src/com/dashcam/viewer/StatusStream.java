package com.dashcam.viewer;

import android.content.Context;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.ArrayList;
import java.util.List;

/**
 * 录制进程的状态推送（@dashcam_evt）。
 *
 * <p>以前是 App 每 2~5 秒轮询一次 /status：在挂起式车机上那是实打实的唤醒源（车友反馈「阻止休眠」）。
 * 现在改成 daemon 主动推：**状态一变就推一行**，没变化 30 秒一个 keepalive；静止时零唤醒。
 *
 * <p>协议：一行 `key=value`，空格分隔，例如
 * `v=1.7.22 rec=1 paused=0 cam=ok enc=hw diskfree=1234567 epoch=1733... fps=25`。
 * 连接建立时 daemon 立刻发一条全量快照；连接断开（daemon 挂了/重启）由读取线程感知。
 */
final class StatusStream {

    interface Listener {
        /** line=null 表示断线 */
        void onStatus(String line);
    }

    private static final Object LOCK = new Object();
    private static final List<Listener> LISTENERS = new ArrayList<>();
    private static volatile String last = "";
    private static volatile long lastAt = 0;
    private static volatile boolean connected = false;
    private static Thread thread;

    private StatusStream() {}

    /** 幂等启动 */
    static void start(Context ctx) {
        synchronized (LOCK) {
            if (thread != null) return;
            thread = new Thread(StatusStream::loop, "status-stream");
            thread.setDaemon(true);
            thread.start();
        }
    }

    static void add(Listener l) {
        synchronized (LOCK) {
            if (!LISTENERS.contains(l)) LISTENERS.add(l);
        }
    }

    static void remove(Listener l) {
        synchronized (LOCK) {
            LISTENERS.remove(l);
        }
    }

    static String last() {
        return last;
    }

    /** 推送还活着吗（连上了且最近 60 秒内有数据） */
    static boolean alive() {
        return connected && System.currentTimeMillis() - lastAt < 60000;
    }

    /** 把一行推送转成"每行一个 key=value"的老格式，复用已有解析代码 */
    static String asStatusText() {
        String l = last;
        if (l == null || l.isEmpty()) return null;
        return l.trim().replace(' ', '\n') + "\n";
    }

    /** 从推送行里取一个字段，取不到返回 def */
    static String field(String line, String key, String def) {
        if (line == null) return def;
        for (String kv : line.trim().split(" ")) {
            if (kv.startsWith(key + "=")) return kv.substring(key.length() + 1);
        }
        return def;
    }

    private static void loop() {
        while (true) {
            LocalSocket s = null;
            try {
                s = new LocalSocket();
                s.connect(new LocalSocketAddress("dashcam_evt",
                        LocalSocketAddress.Namespace.ABSTRACT));
                connected = true;
                BufferedReader r = new BufferedReader(new InputStreamReader(s.getInputStream(), "UTF-8"));
                String line;
                while ((line = r.readLine()) != null) {
                    last = line;
                    lastAt = System.currentTimeMillis();
                    deliver(line);
                }
            } catch (Throwable ignored) {
                // daemon 没起来/重启中：静默重试
            } finally {
                connected = false;
                if (s != null) {
                    try {
                        s.close();
                    } catch (Exception ignored) {
                    }
                }
                deliver(null);
            }
            try {
                Thread.sleep(3000);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private static void deliver(String line) {
        List<Listener> copy;
        synchronized (LOCK) {
            copy = new ArrayList<>(LISTENERS);
        }
        for (Listener l : copy) {
            try {
                l.onStatus(line);
            } catch (Throwable ignored) {
            }
        }
    }
}
