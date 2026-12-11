package com.dashcam.viewer;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.SurfaceView;
import android.widget.Button;
import android.widget.SeekBar;
import android.widget.TextView;
import android.widget.Toast;

import androidx.media3.common.MediaItem;
import androidx.media3.common.PlaybackException;
import androidx.media3.common.Player;
import androidx.media3.exoplayer.ExoPlayer;

import java.util.List;

/**
 * 四路同屏回放：4 个 ExoPlayer 实例，各占一个 SurfaceView，按主时钟对齐播放。
 *
 * 优点（相比原先手写的裸流解码线程）：
 *  - Media3 自带 MP4 / H.264 Annex-B 解析，异常会通过 onPlayerError 明确上报
 *  - seek 由容器（MP4 索引）完成，精确到帧
 *  - 硬件解码走 MediaCodec，4 路和以前一样
 */
public class PlayerPage extends android.content.ContextWrapper {
    private final android.app.Activity host;
    private final android.view.View root;
    private final Runnable onClose;
    private final Navigator nav;
    private static final String TAG = "DashCamPlayer";
    // 四宫格顺序，必须和 player.xml 里 v0..v3 的标签（前/左/右/后）一致
    private static final String[] CHANNEL = {"front", "left", "right", "rear"};
    /** 每通道上次"纠偏 seek"的时间，避免旧片段 seek 不齐时反复 seek */
    private final long[] lastAlignSeekAt = new long[4];
    /** 允许的通道间进度偏差（毫秒），超过就用主通道校正 */
    private static final long SYNC_TOLERANCE_MS = 400;

    private final SurfaceView[] views = new SurfaceView[4];
    private final ExoPlayer[] players = new ExoPlayer[4];
    /** 每个画面外层的 FrameLayout：点一下进单路全屏，再点回四路 */
    private final android.view.View[] tiles = new android.view.View[4];
    /** 进单路前各格在 GridLayout 里的原始参数（span/权重/边距），回四路时还原 */
    private final android.widget.GridLayout.LayoutParams[] tileLp =
            new android.widget.GridLayout.LayoutParams[4];
    private final Handler ui = new Handler(Looper.getMainLooper());

    private String prefix;
    private String kind = "normal";
    /** ≥0 = 正在单路全屏（画面索引）；-1 = 四路 */
    private int soloIdx = -1;
    /** 驱动进度条/对齐的主通道；四路时是 0（前视），单路时是被点开那一路 */
    private volatile int masterIdx = 0;
    /** 当前分段，回四路时用来惰性创建缺的三路 */
    private Remote.Seg segRef = null;
    private TextView hintView;
    private volatile boolean paused = false;
    private volatile boolean dragging = false;
    private volatile long seekGuardUntil = 0;
    private volatile boolean closing = false;
    private volatile boolean started = false;
    private boolean errorShown = false;

    private Button playPause;
    private SeekBar progress;
    private TextView curTime, totalTime;

    interface Navigator { void go(String prefix, String kind); }

    PlayerPage(android.app.Activity host, android.view.View root,
               String prefix, String kind, String ch, Runnable onClose, Navigator nav) {
        super(host);
        this.host = host;
        this.root = root;
        this.onClose = onClose;
        this.nav = nav;
        this.prefix = prefix;
        this.kind = kind == null ? "normal" : kind;
        // 从相册点进来时 ch 有值：直接前视单路全屏，点一下画面回四路
        this.soloIdx = channelIndex(ch);
        this.masterIdx = soloIdx >= 0 ? soloIdx : 0;
        if (!Integrity.isValid(host)) {
            Integrity.block(host);
            return;
        }
        TextView title = root.findViewById(R.id.player_title);
        title.setText(prefix == null ? "四路回放" : prefix);

        playPause = root.findViewById(R.id.play_pause);
        progress = root.findViewById(R.id.progress);
        curTime = root.findViewById(R.id.cur_time);
        totalTime = root.findViewById(R.id.total_time);

        root.findViewById(R.id.back).setOnClickListener(v -> backToMain());
        android.view.View prevBtn = root.findViewById(R.id.prev_seg);
        if (prevBtn != null) prevBtn.setOnClickListener(v -> jumpSegment(-1));
        android.view.View nextBtn = root.findViewById(R.id.next_seg);
        if (nextBtn != null) nextBtn.setOnClickListener(v -> jumpSegment(+1));
        playPause.setOnClickListener(v -> {
            paused = !paused;
            playPause.setText(paused ? "播放" : "暂停");
            for (ExoPlayer p : players) {
                if (p != null) p.setPlayWhenReady(!paused);
            }
        });
        root.findViewById(R.id.replay).setOnClickListener(v -> seekAll(0));

        progress.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar sb, int value, boolean fromUser) {
                if (fromUser) curTime.setText(mmss(value));
            }

            @Override
            public void onStartTrackingTouch(SeekBar sb) {
                dragging = true;
            }

            @Override
            public void onStopTrackingTouch(SeekBar sb) {
                dragging = false;
                seekAll(sb.getProgress());
            }
        });

        int[] ids = {R.id.sv0, R.id.sv1, R.id.sv2, R.id.sv3};
        int[] tileIds = {R.id.tile0, R.id.tile1, R.id.tile2, R.id.tile3};
        for (int i = 0; i < 4; i++) {
            views[i] = root.findViewById(ids[i]);
            final int idx = i;
            tiles[i] = root.findViewById(tileIds[i]);
            if (tiles[i] != null) {
                if (tiles[i].getLayoutParams() instanceof android.widget.GridLayout.LayoutParams) {
                    tileLp[i] = copyLp((android.widget.GridLayout.LayoutParams) tiles[i].getLayoutParams());
                }
                tiles[i].setOnClickListener(v -> onTileTap(idx));
            }
        }
        hintView = root.findViewById(R.id.player_hint);
        applySoloLayout();

        new Thread(this::startAll, "PlayerStarter").start();
        ui.postDelayed(tick, 300);
    }

    /** 通道名 → 画面索引（CHANNEL 顺序：前/左/右/后），未知返回 -1 */
    private static int channelIndex(String ch) {
        if (ch == null) return -1;
        for (int i = 0; i < CHANNEL.length; i++) {
            if (CHANNEL[i].equals(ch)) return i;
        }
        return -1;
    }

    /** 点画面：四路时把这一路铺满，单路时还原四路 */
    private void onTileTap(int idx) {
        long pos = 0;
        ExoPlayer m = players[masterIdx];
        if (m == null) {
            for (ExoPlayer p : players) if (p != null) { m = p; break; }
        }
        if (m != null) pos = Math.max(0, m.getCurrentPosition());
        if (soloIdx < 0) {
            soloIdx = idx;
            masterIdx = idx;
            applySoloLayout();
        } else {
            soloIdx = -1;
            masterIdx = 0;
            applySoloLayout();
            // 从相册直接单路进来时只建了一路：回四路要补上其余三路，并对齐到当前位置
            ensurePlayersAt(pos);
        }
        updateHint();
    }

    /** 按 soloIdx 改 GridLayout：单路时那一格跨 2×2 且其余隐藏；四路时还原原始参数 */
    private void applySoloLayout() {
        if (tiles[0] == null) return;
        for (int i = 0; i < 4; i++) {
            android.view.View t = tiles[i];
            if (t == null) continue;
            if (soloIdx < 0) {
                t.setVisibility(android.view.View.VISIBLE);
                if (tileLp[i] != null) t.setLayoutParams(copyLp(tileLp[i]));
            } else if (i == soloIdx) {
                t.setVisibility(android.view.View.VISIBLE);
                if (t.getLayoutParams() instanceof android.widget.GridLayout.LayoutParams) {
                    android.widget.GridLayout.LayoutParams g =
                            (android.widget.GridLayout.LayoutParams) t.getLayoutParams();
                    g.rowSpec = android.widget.GridLayout.spec(0, 2, 1f);
                    g.columnSpec = android.widget.GridLayout.spec(0, 2, 1f);
                    g.width = 0;
                    g.height = 0;
                    t.setLayoutParams(g);
                }
            } else {
                t.setVisibility(android.view.View.GONE);
            }
        }
        updateHint();
    }

    private static android.widget.GridLayout.LayoutParams copyLp(
            android.widget.GridLayout.LayoutParams src) {
        android.widget.GridLayout.LayoutParams d = new android.widget.GridLayout.LayoutParams();
        d.rowSpec = src.rowSpec;
        d.columnSpec = src.columnSpec;
        d.width = src.width;
        d.height = src.height;
        d.setMargins(src.leftMargin, src.topMargin, src.rightMargin, src.bottomMargin);
        return d;
    }

    private void updateHint() {
        if (hintView == null) return;
        hintView.setText(soloIdx < 0 ? "点画面看单路" : "单路全屏 · 点画面回四路");
    }

    private void startAll() {
        List<Remote.Seg> segs = Remote.list(this);
        Remote.Seg seg = null;
        for (Remote.Seg s : segs) {
            if (s.prefix.equals(prefix) && s.kind.equals(kind)) {
                seg = s;
                break;
            }
        }
        if (seg == null) {
            ui.post(() -> toast("找不到这段录像（可能已被循环覆盖）"));
            return;
        }
        final Remote.Seg fs = seg;
        // 单路进来时只开那一路（省解码器），点画面回四路时再惰性补其余三路
        ui.post(() -> {
            if (closing) return;
            segRef = fs;
            final int only = soloIdx;
            for (int i = 0; i < 4; i++) {
                if (only >= 0 && i != only) continue;
                if (players[i] != null) continue;
                if (fs.files.get(CHANNEL[i]) == null) continue;
                createPlayer(i, mp4Url(CHANNEL[i], fs), rawUrl(CHANNEL[i], fs), 0);
            }
            started = false;   // 等主通道 READY 再开始刷进度
        });
    }

    private String mp4Url(String ch, Remote.Seg s) {
        Remote.FileInfo fi = s.files.get(ch);
        if (fi == null) return null;
        return Remote.base(this) + "/mp4?kind=" + kind + "&name=" + android.net.Uri.encode(fi.name);
    }

    private String rawUrl(String ch, Remote.Seg s) {
        Remote.FileInfo fi = s.files.get(ch);
        if (fi == null) return null;
        return Remote.base(this) + "/dl?kind=" + kind + "&name=" + android.net.Uri.encode(fi.name);
    }

    /** 回四路：把还没建的通道按当前位置补起来（相册单路进来时走这条） */
    private void ensurePlayersAt(long pos) {
        Remote.Seg s = segRef;
        if (s == null) return;
        boolean made = false;
        for (int i = 0; i < 4; i++) {
            if (players[i] != null) continue;
            if (tiles[i] != null && tiles[i].getVisibility() != android.view.View.VISIBLE) continue;
            if (s.files.get(CHANNEL[i]) == null) continue;
            createPlayer(i, mp4Url(CHANNEL[i], s), rawUrl(CHANNEL[i], s), pos);
            made = true;
        }
        if (made) seekGuardUntil = android.os.SystemClock.elapsedRealtime() + 1500;
    }

    /** 先播 MP4（可精确 seek）；失败自动退回裸流。startAtMs>0 时从该位置起播（回四路时对齐） */
    private void createPlayer(int idx, String mp4Url, String rawUrl, long startAtMs) {
        if (closing || mp4Url == null) return;
        ExoPlayer p = new ExoPlayer.Builder(this).build();
        p.setVideoSurfaceView(views[idx]);
        p.setRepeatMode(Player.REPEAT_MODE_OFF);
        p.addListener(new Player.Listener() {
            @Override
            public void onPlayerError(PlaybackException e) {
                Log.w(TAG, "channel " + CHANNEL[idx] + " mp4 failed: " + e.getMessage());
                if (p.getMediaItemCount() > 0 && rawUrl != null
                        && p.getCurrentMediaItem().localConfiguration != null
                        && rawUrl.equals(p.getCurrentMediaItem().localConfiguration.uri.toString())) {
                    showErrorOnce(e);
                    return;
                }
                // MP4 失败 → 直接播裸流（录制中的分段只有裸流可用）
                ui.post(() -> {
                    if (closing || rawUrl == null) return;
                    p.setMediaItem(MediaItem.fromUri(rawUrl));
                    if (startAtMs > 0) p.seekTo(startAtMs);
                    p.prepare();
                });
            }

            @Override
            public void onPlaybackStateChanged(int state) {
                if (state == Player.STATE_READY && idx == masterIdx) started = true;
            }
        });
        p.setMediaItem(MediaItem.fromUri(mp4Url));
        if (startAtMs > 0) p.seekTo(startAtMs);   // prepare 前 seek 会被记住，省一次校正
        p.prepare();
        p.setPlayWhenReady(!paused);
        players[idx] = p;
    }

    private void showErrorOnce(PlaybackException e) {
        if (errorShown) return;
        errorShown = true;
        // 文件被存储上限清理掉时，服务端是 404，ExoPlayer 只会报 Source error ——
        // 去列表里确认一下，给个说得清楚的提示（2026-11-21 用户反馈"点了不回放"就是这个）
        if (segmentGone()) {
            toast("这段录像已经被存储上限清理掉了，换一段再试");
            return;
        }
        String msg;
        switch (e.errorCode) {
            case PlaybackException.ERROR_CODE_IO_NETWORK_CONNECTION_FAILED:
            case PlaybackException.ERROR_CODE_IO_NETWORK_CONNECTION_TIMEOUT:
                msg = "录制进程暂时没响应，请稍后";
                break;
            case PlaybackException.ERROR_CODE_DECODING_FORMAT_UNSUPPORTED:
            case PlaybackException.ERROR_CODE_DECODER_INIT_FAILED:
                msg = "解码器初始化失败";
                break;
            default:
                msg = "回放失败：" + e.getErrorCodeName();
        }
        toast(msg);
    }

    /** 该分段是否已经不在列表里（被配额清理） */
    private boolean segmentGone() {
        try {
            if (prefix == null) return false;
            Remote.Seg s = Remote.find(this, prefix);
            return s == null;
        } catch (Exception e) {
            Log.w(TAG, "segmentGone: " + e);
            return false;
        }
    }

    private void toast(String msg) {
        Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
        Log.w(TAG, msg);
    }

    private void seekAll(long ms) {
        seekGuardUntil = android.os.SystemClock.elapsedRealtime() + 600;   // 防止 tick 把进度条拉回去
        for (ExoPlayer p : players) {
            if (p != null) p.seekTo(ms);
        }
    }

    /** 上一个 / 下一个：同类型（normal/emergency）分段按时间顺序切换 */
    private void jumpSegment(int dir) {
        new Thread(() -> {
            try {
                java.util.List<Remote.Seg> all = Remote.list(host);
                java.util.List<Remote.Seg> list = new java.util.ArrayList<>();
                for (Remote.Seg sg : all) if (kind.equals(sg.kind)) list.add(sg);
                list.sort((a, b) -> a.prefix.compareTo(b.prefix));
                int idx = -1;
                for (int i = 0; i < list.size(); i++)
                    if (list.get(i).prefix.equals(prefix)) { idx = i; break; }
                if (idx < 0) { Log.w(TAG, "jump: not found " + prefix); return; }
                int ni = idx + dir;
                if (ni < 0 || ni >= list.size()) { Log.i(TAG, "jump: boundary"); return; }
                final String np = list.get(ni).prefix;
                Log.i(TAG, "jump " + dir + ": " + prefix + " -> " + np);
                host.runOnUiThread(() -> { if (nav != null) nav.go(np, kind); });
            } catch (Throwable e) {
                Log.w(TAG, "jump failed: " + e);
            }
        }, "player-jump").start();
    }

    private final Runnable tick = new Runnable() {
        @Override
        public void run() {
            if (closing) return;
            ExoPlayer master = players[masterIdx];
            if (master == null) {                      // 主通道还没建（单路进来后回四路的瞬间）
                for (ExoPlayer p : players) if (p != null) { master = p; break; }
            }
            if (master != null && started) {
                long dur = master.getDuration();
                long pos = master.getCurrentPosition();
                if (dur > 0 && !dragging
                        && android.os.SystemClock.elapsedRealtime() > seekGuardUntil) {
                    progress.setMax((int) dur);
                    progress.setProgress((int) pos);
                }
                curTime.setText(mmss(pos));
                totalTime.setText(dur > 0 ? mmss(dur) : "--:--");
                // 通道间对齐（只对齐已就绪的，正在 prepare 的等它自己 seekTo 生效）
                for (int i = 0; i < 4; i++) {
                    ExoPlayer p = players[i];
                    if (p == null || p == master) continue;
                    if (p.getPlaybackState() != Player.STATE_READY) continue;
                    long diff = Math.abs(p.getCurrentPosition() - pos);
                    // 旧 fMP4（sidx 有问题）可能 seek 不到位：每个通道最多 1.2 秒纠一次，
                    // 否则会变成每 500ms 一次 seek，画面上看就是这一路一直卡
                    long nowMs = android.os.SystemClock.elapsedRealtime();
                    if (diff > SYNC_TOLERANCE_MS && nowMs - lastAlignSeekAt[i] > 1200) {
                        lastAlignSeekAt[i] = nowMs;
                        p.seekTo(pos);
                    }
                }
            }
            ui.postDelayed(this, 500);
        }
    };

    private static String mmss(long ms) {
        if (ms < 0) ms = 0;
        long s = ms / 1000;
        return String.format(java.util.Locale.US, "%02d:%02d", s / 60, s % 60);
    }

    private void backToMain() {
        closing = true;
        if (onClose != null) onClose.run();
    }

    void onStop() {
        if (host.isFinishing()) release();
    }

    /** 页面关闭：停掉所有播放器（不管 host 是否 finishing） */
    void release() {
        closing = true;
        ui.removeCallbacksAndMessages(null);
        for (int i = 0; i < 4; i++) {
            if (players[i] != null) {
                try {
                    players[i].release();
                } catch (Exception ignored) {
                }
                players[i] = null;
            }
        }
    }

    void onBackPressed() {
        backToMain();
    }
}
