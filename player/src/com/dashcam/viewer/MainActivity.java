package com.dashcam.viewer;

import android.Manifest;
import android.app.Activity;
import android.app.DatePickerDialog;
import android.app.TimePickerDialog;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.Button;
import android.widget.GridView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * 主界面：录制状态 + 存储 + 录像网格（两列，每格四路预览）+ 时间搜索。
 * 列表数据统一通过录制进程的本地 HTTP 服务获取。
 */
public class MainActivity extends BaseActivity {
    private static final String TAG = "DashCamViewer";
    private static final int REQ_PERM = 1;
    /** 显示顺序：前 左 右 后（数据通道顺序仍是 rear,right,left,front） */
    private static final String[] CH = {"front", "left", "right", "rear"};

    private final List<Segment> allSegments = new ArrayList<>();
    private final List<Segment> segments = new ArrayList<>();
    private int filterMode = 0;  // 0=全部 1=普通 2=紧急
    private String searchDay = null;  // null = 未搜索；否则按日期筛选 yyyyMMdd

    private final ExecutorService thumbPool = Executors.newSingleThreadExecutor();
    private final Handler ui = new Handler(Looper.getMainLooper());

    /** Dock 上的暂停/录制图标（随录制状态切换） */
    private ImageView dockPauseIcon;
    private volatile boolean dockRecording = true;

    /** 每 5 秒同步一次 Dock 录制状态（/status 的 rec=） */
    private final Runnable dockRecTick = new Runnable() {
        @Override
        public void run() {
            syncDockRecordState();
            ui.postDelayed(this, 5000);
        }
    };

    /** 首页「最近导出」入口的定时刷新（剩余时间会走） */
    private final Runnable exportChipTick = new Runnable() {
        @Override
        public void run() {
            updateExportChip();
            ui.postDelayed(this, 30000);
        }
    };

    private GridView list;
    private TextView empty;
    private TextView statusText, lastTime, usageText, listTitle;
    private View dot;
    private ProgressBar usageBar;
    private Button clearSearch;
    private SegmentAdapter adapter;
    private long maxBytes = 8L * 1024 * 1024 * 1024;
    private long usbTotal = 0, usbFree = 0;
    private String daemonStorage = "";   // 存储偏好（/list 与 /status 都带）
    private String usbMount = "";        // U 盘挂载点（诊断用）
    private String usbFail = "";         // U 盘不可写的原因（来自录制进程）
    private String daemonActual = "";    // 实际录到哪（storage_actual，3.3+）
    private long daemonEpoch = 0;        // 心跳时间戳
    private boolean blocked = false;               // 被判定篡改时，屏蔽所有后续逻辑
    /** 本次打开 App 已经忽略过"组件旧版"提示（下次启动还会提醒） */
    private boolean staleHintDismissed = false;
    private boolean pendingOverlay = false;
    private android.app.AlertDialog dlgRef;
    private final java.util.Set<String> selected = new java.util.HashSet<>();
    private boolean selecting = false;
    private LinearLayout selBar;
    private TextView selCount;   // 等用户去授权悬浮窗   // U 盘真实容量/剩余（来自录制进程心跳）

    static class Segment {
        String prefix;
        String kind = "normal";
        long bytes;
        long newest;
        boolean event;
        boolean emergency;
        Remote.Seg remote;
    }



    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        DefaultConfig.ensure(this);
        StorageWarnOverlay.maybeShow(this);
        tlLoader = new ThumbLoader(this);
        Adb.appCtx = getApplicationContext();
        new Thread(() -> Adb.ensureKey(getApplicationContext())).start();
        if (!Integrity.isValid(this)) {
            blocked = true;
            Integrity.block(this);
            return;
        }
        setContentView(R.layout.main);                  // 外壳：Dock + pageHost
        getLayoutInflater().inflate(R.layout.page_home,
                findViewById(R.id.pageHost), true);     // 首页内容
        {
            android.view.ViewGroup ph = findViewById(R.id.pageHost);
            if (ph != null && ph.getChildCount() > 0) homeRoot = ph.getChildAt(0);
        }

        list = findViewById(R.id.list);
        empty = findViewById(R.id.empty);
        statusText = findViewById(R.id.status);
        lastTime = findViewById(R.id.last_time);
        usageText = findViewById(R.id.usage_text);
        usageBar = findViewById(R.id.usage);
        listTitle = findViewById(R.id.list_title);
        clearSearch = findViewById(R.id.clear_search);
        dot = findViewById(R.id.dot);

        checkIntegrity();
        maybeShowUpdateHint();

        adapter = new SegmentAdapter();
        list.setAdapter(adapter);
        list.setOnItemClickListener((p, v, pos, id) -> {
            Segment sg = segments.get(pos);
            if (selecting) {
                String k = key(sg);
                if (selected.contains(k)) selected.remove(k); else selected.add(k);
                refreshSelectionUi();
            } else {
                open(sg.prefix, sg.kind);
            }
        });
        list.setOnItemLongClickListener((p, v, pos, id) -> {
            enterSelect(segments.get(pos));
            return true;
        });

        clearSearch.setOnClickListener(v -> {
            searchDay = null;
            applyFilter();
        });
        // 首页的 Dock「主页」：本来就在首页，做成"回到今天"
        findViewById(R.id.dockHome).setOnClickListener(v -> {
            // 在别的页面上：先回首页
            if (onPlayerPage()) {
                closePlayerPage();
                return;
            }
            if (onLivePreviewPage()) {
                closeLivePreviewPage();
                return;
            }
            if (onPreviewPage()) {
                showHomePage();
                return;
            }
            if (onSettingsPage()) {
                showHomePage();
                return;
            }
            if (photoView != null) {
                closePhotoPage();
                return;
            }
            // 已经在首页：回到今天
            initRangeToday();
            tlCompact = false;
            pendingScrollX = -1;
            pendingMsPerPx = -1;
            loadTimeline();
            android.widget.Toast.makeText(this, "已回到今天", android.widget.Toast.LENGTH_SHORT).show();
        });
        // 暂停/开始录制（图标跟着 /status 的 rec= 变）
        dockPauseIcon = findViewById(R.id.dockPauseIcon);
        applyDockRecordIcon(true);      // 先按"录制中"上色，5 秒内会用 /status 纠正
        findViewById(R.id.dockPause).setOnClickListener(v -> toggleRecording());
        // 手机看：二维码（同一个入口回到首页）
        findViewById(R.id.dockPhone).setOnClickListener(v -> showPhoneUrl());
        findViewById(R.id.settings).setOnClickListener(v -> showSettingsPage());

        bindTimeline();
        selBar = findViewById(R.id.sel_bar);
        selCount = findViewById(R.id.sel_count);
        findViewById(R.id.sel_cancel).setOnClickListener(v -> exitSelect());
        findViewById(R.id.sel_all).setOnClickListener(v -> {
            selected.clear();
            for (Segment sg : segments) selected.add(key(sg));
            refreshSelectionUi();
        });
        findViewById(R.id.sel_delete).setOnClickListener(v -> confirmDelete());

        handleReverseIntent();
        try {
            registerReceiver(reverseOff, new android.content.IntentFilter(
                    "com.dashcam.viewer.CLOSE_REVERSE"));
        } catch (Exception ignored) {
        }
        // 从别的界面的 Dock 点「手机看」进来：直接弹二维码
        if (getIntent() != null && getIntent().getBooleanExtra("show_qr", false)) {
            getIntent().removeExtra("show_qr");
            postShowQr();
        }
        if (getIntent() != null && getIntent().getBooleanExtra("status_panel", false)) {
            getIntent().removeExtra("status_panel");
            android.view.View anchor = homeRoot;
            if (anchor != null) anchor.post(this::showStatusPanel);
            else runOnUiThread(this::showStatusPanel);
        }
        // 远程/自动化触发导出（adb am start --es export_prefixes "a,b"）
        if (getIntent() != null && getIntent().hasExtra("export_prefixes")) {
            handleExportIntent(getIntent());
            setIntent(new Intent(this, MainActivity.class));   // 清 extra，防重复触发
        }
    }

    private void postShowQr() {
        findViewById(android.R.id.content).postDelayed(() -> {
            try {
                showPhoneUrl();
            } catch (Exception e) {
                android.util.Log.w(TAG, "showPhoneUrl: " + e);
            }
        }, 700);
    }

    /** 自检：签名被替换时禁用全部功能（打赏码只在校验通过时才在弹窗里展示） */
    // ---------------- 单 Activity：首页 / 设置页 ----------------

    private android.view.View homeRoot;
    private android.view.View settingsRoot;
    private SettingsPage settingsPage;

    @Override
    public void onBackPressed() {
        // 相册：先退回上一层（日→月→年），在最外层再退出相册
        if (photoView != null) {
            if (!photoView.back()) closePhotoPage();
            return;
        }
        if (onPreviewPage()) {
            showHomePage();
            return;
        }
        if (onLivePreviewPage()) {
            closeLivePreviewPage();
            return;
        }
        if (onPlayerPage()) {
            closePlayerPage();
            return;
        }
        if (onSettingsPage()) {
            showHomePage();
            return;
        }
        super.onBackPressed();
    }

    /** 关掉除首页外的所有页面（防重复进入时残留旧页面） */
    private void clearPages() {
        android.view.ViewGroup host = findViewById(R.id.pageHost);
        if (host == null) return;
        if (homeRoot == null || homeRoot.getParent() != host) {
            // 首页视图丢了（极端情况）：先把第一页当作首页，别再往下删
            if (host.getChildCount() == 0) return;
            homeRoot = host.getChildAt(0);
            homeRoot.setVisibility(android.view.View.VISIBLE);
            return;
        }
        if (playerPage != null) {
            playerPage.release();
            playerPage = null;
        }
        if (livePage != null) {
            livePage.onDestroy();
            livePage = null;
        }
        if (settingsPage != null) {
            settingsPage.onDestroy();
            settingsPage = null;
        }
        if (previewPage != null) {
            previewPage.onDestroy();
            previewPage = null;
        }
        playerRoot = null;
        liveRoot = null;
        settingsRoot = null;
        previewRoot = null;
        photoView = null;          // 相册页本身在下面按"非首页子 View"统一移除
        if (host != null) {
            for (int i = host.getChildCount() - 1; i >= 0; i--) {
                if (host.getChildAt(i) != homeRoot) host.removeViewAt(i);
            }
        }
        if (homeRoot != null) homeRoot.setVisibility(android.view.View.VISIBLE);
    }

    private void showSettingsPage() {
        android.view.ViewGroup host = findViewById(R.id.pageHost);
        if (host == null) return;
        if (settingsRoot != null && settingsRoot.getVisibility() == android.view.View.VISIBLE) return;
        clearPages();
        if (homeRoot == null && host.getChildCount() > 0) homeRoot = host.getChildAt(0);
        if (settingsRoot == null) {
            settingsRoot = getLayoutInflater().inflate(R.layout.settings, host, false);
            host.addView(settingsRoot);
            settingsPage = new SettingsPage(this, settingsRoot, this::showHomePage);
        }
        if (homeRoot != null) homeRoot.setVisibility(android.view.View.GONE);
        settingsRoot.setVisibility(android.view.View.VISIBLE);
        if (settingsPage != null) settingsPage.onResume();
    }

    // ---------------- Photos 式层级时间轴 ----------------

    private PhotoTimelineView photoView;

    private void showPhotoPage() {
        android.view.ViewGroup host = findViewById(R.id.pageHost);
        if (host == null) return;
        clearPages();
        final PhotoTimelineView v = new PhotoTimelineView(this);
        host.addView(v, new android.view.ViewGroup.LayoutParams(
                android.view.ViewGroup.LayoutParams.MATCH_PARENT,
                android.view.ViewGroup.LayoutParams.MATCH_PARENT));
        if (homeRoot != null) homeRoot.setVisibility(android.view.View.GONE);
        photoView = v;
        albumThumbAt.clear();
        new Thread(() -> {
            java.util.List<Remote.Seg> segs = Remote.list(this);
            final TimelineBuckets b = TimelineBuckets.build(segs);
            android.util.Log.i("DashCamMain", "photos: " + b.dump());
            runOnUiThread(() -> {
                if (photoView != v) return;          // 加载期间用户已经离开相册
                v.setData(b, new PhotoTimelineView.Callback() {
                    @Override public android.graphics.Bitmap thumb(Remote.Seg seg, String ch) {
                        return albumThumb(seg, ch);
                    }
                    @Override public void onOpenSegment(Remote.Seg seg) {
                        // 点一张缩略图 = 四路回放（进页面后点某一路才是单路全屏）
                        showPlayerPage(seg.prefix, seg.kind, null);
                    }
                });
            });
        }, "photos-buckets").start();
    }

    /**
     * 相册格子缩略图：和首页时间轴共用 ThumbLoader（内存 + 磁盘缓存）。
     *
     * 注意不能"每个 key 只请求一次"：内存缓存按字节淘汰，一屏 200 格里被挤掉的
     * 那些就再也不会回来，表现为顶部整片只剩色块。这里改成按 key 冷却重试，
     * 缺文件的段最多每 3 秒试一次，不会把 daemon 打爆。
     */
    private final java.util.Map<String, Long> albumThumbAt = new java.util.HashMap<>();

    private android.graphics.Bitmap albumThumb(Remote.Seg seg, String ch) {
        if (seg == null || ch == null) return null;
        String key = ch + ":" + seg.prefix;
        android.graphics.Bitmap b = tlLoader.cached(key);
        if (b != null) return b;
        long now = android.os.SystemClock.uptimeMillis();
        Long last = albumThumbAt.get(key);
        if (last != null && now - last < 3000) return null;
        albumThumbAt.put(key, now);
        if (albumThumbAt.size() > 2000) albumThumbAt.clear();   // 防止长时间浏览堆积
        String url = Remote.base(this) + "/thumb1.png?kind=" + seg.kind
                + "&prefix=" + seg.prefix + "&ch=" + ch;
        tlLoader.request(key, url, () -> {
            if (photoView != null) photoView.onThumbLoaded();
        });
        return null;
    }

    /** 退出相册页（返回键/进播放页前都会走） */
    private void closePhotoPage() {
        if (photoView != null) {
            android.view.ViewGroup host = findViewById(R.id.pageHost);
            if (host != null) host.removeView(photoView);
            photoView = null;
        }
        showHomePage();
    }

    private void showHomePage() {
        if (settingsRoot != null) settingsRoot.setVisibility(android.view.View.GONE);
        if (homeRoot != null) homeRoot.setVisibility(android.view.View.VISIBLE);
        // 回首页要把实时预览彻底关掉：只设 GONE 的话 HD socket 还连着，
        // 引擎会一直按 8fps 合成四宫格（白烧 CPU/内存带宽）
        if (livePage != null) closeLivePreviewPage();
    }

    private boolean onSettingsPage() {
        return settingsRoot != null && settingsRoot.getVisibility() == android.view.View.VISIBLE;
    }

    /** 本次启动是否已经弹过"组件需要更新"（避免再叠一条旧组件提示） */
    private boolean updateHintShown = false;

    /** 新装/更新后一次性提醒：系统组件需要重装一次 */
    private void maybeShowUpdateHint() {
        if (blocked) return;
        android.content.SharedPreferences sp = getSharedPreferences("ui", MODE_PRIVATE);
        int shown = sp.getInt("shown_version", -1);
        int now;
        String ver = "";
        try {
            android.content.pm.PackageInfo pi =
                    getPackageManager().getPackageInfo(getPackageName(), 0);
            now = pi.versionCode;
            ver = pi.versionName;
        } catch (Exception e) {
            return;
        }
        // 组件没跟着更新的话，每次启动都提醒，直到真的启用并重启
        if (shown == now) {
            new Thread(() -> {
                if (Installer.componentStale(this)) {
                    runOnUiThread(this::showStaleHint);
                }
            }).start();
            return;
        }
        sp.edit().putInt("shown_version", now).apply();

        String msg = "首次安装需要启用一次系统组件，否则录制、360 和转向补盲都不会生效。\n\n"
                + "去「设置 → 工具」点「一键启用」，完成即生效（不用重启车机）。";
        updateHintShown = true;
        new android.app.AlertDialog.Builder(this)
                .setTitle("还差一步")
                .setMessage(msg)
                .setPositiveButton("去启用", (d, w) -> showSettingsPage())
                .setNegativeButton("稍后", null)
                .show();
    }

    /**
     * 组件还是旧的（装了 APK 但没一键启用）。
     *
     * 这条提示不能"稍后"了事：旧组件是 3.1 的 daemon，被 HAL 拉起、跑在 hal_evs_default 域，
     * 看不到 FUSE 挂载的 U 盘 —— 用户会一直以为"U 盘读不出来"。而重启车机并不会更新 /vendor，
     * 所以只能靠"一键启用"。
     */
    private void showStaleHint() {
        // 启动时已经弹过"组件需要更新"就不再叠一层；首页状态栏本来也会提示
        if (blocked || isFinishing() || staleHintDismissed || updateHintShown) return;
        new android.app.AlertDialog.Builder(this)
                .setTitle("系统组件是旧版")
                .setMessage("系统组件还是旧版，录制可能读不到 U 盘。\n\n"
                        + "去「设置 → 工具」点「一键启用」，完成即生效（不用重启车机）。")
                .setPositiveButton("去启用", (d, w) -> showSettingsPage())
                .setNegativeButton("稍后", (d, w) -> staleHintDismissed = true)
                .show();
    }

    private String versionName() {
        try {
            return getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception e) {
            return "";
        }
    }

    private void checkIntegrity() {
        boolean sigOk = Integrity.signatureOk(this);
        boolean qrOk = Integrity.tipQrOk(this);
        Log.i(TAG, "integrity: signature=" + sigOk + " qr=" + qrOk);
        if (!sigOk || !qrOk) {
            blocked = true;
            Integrity.block(this);
        }
    }

    /**
     * 远程/自动化触发导出（车上没法点屏幕时也能用）：
     *   adb shell am start -n com.dashcam.viewer/.MainActivity \
     *       --es export_prefixes "20261119_161536,20261119_161637"
     * 正常用户当然还是「长按选区 → 导入手机」。
     */
    @Override
    protected void onNewIntent(Intent it) {
        super.onNewIntent(it);
        if (it != null && it.getBooleanExtra("status_panel", false)) {
            it.removeExtra("status_panel");
            showStatusPanel();
            return;
        }
        if (it != null && it.getBooleanExtra("reverse_view", false)) {
            it.removeExtra("reverse_view");
            showLivePreviewPage();
            return;
        }
        handleExportIntent(it);
    }

    /** 倒车时由 BlindSpotService 拉起：直接显示实时预览（盖住原车 360） */
    private void handleReverseIntent() {
        if (getIntent() != null && getIntent().getBooleanExtra("reverse_view", false)) {
            getIntent().removeExtra("reverse_view");
            findViewById(android.R.id.content).postDelayed(this::showLivePreviewPage, 400);
        }
    }

    private final android.content.BroadcastReceiver reverseOff =
            new android.content.BroadcastReceiver() {
                @Override
                public void onReceive(android.content.Context c, Intent i) {
                    if (onLivePreviewPage()) {
                        closeLivePreviewPage();
                    }
                }
            };

    private void handleExportIntent(Intent it) {
        if (it == null) return;
        String p = it.getStringExtra("export_prefixes");
        if (p == null || p.trim().isEmpty()) return;
        java.util.List<TimelineView.Seg> segs = new java.util.ArrayList<>();
        for (String pre : p.split(",")) {
            String v = pre.trim();
            if (v.isEmpty()) continue;
            TimelineView.Seg s = new TimelineView.Seg();
            s.prefix = v;
            s.durMs = 60_000;
            segs.add(s);
        }
        if (!segs.isEmpty()) exportToPhone(segs);
    }

    @Override
    protected void onResume() {
        maybePrefetchDayThumbs();

        super.onResume();
        if (blocked) return;
        // 刚从授权页回来：顺手把悬浮窗开起来
        if (pendingOverlay && Settings.canDrawOverlays(this)) {
            pendingOverlay = false;
            getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("overlay", true).apply();
            try {
                startForegroundService(new Intent(this, OverlayService.class));
                Toast.makeText(this, "悬浮窗已开启", Toast.LENGTH_SHORT).show();
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        // 录制守护：与悬浮窗无关，打开 App 时补一次（服务被系统清掉时自愈）
        if (Integrity.isValid(this)) {
            CoreService.ensure(this);
        }
        // 自愈：用户之前开过悬浮窗，但服务被系统/安装/强停杀掉时，打开 App 就补起来
        if (Integrity.isValid(this)
                && getSharedPreferences("ui", MODE_PRIVATE).getBoolean("overlay", false)
                && Settings.canDrawOverlays(this)) {
            try {
                startForegroundService(new Intent(this, OverlayService.class));
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        if (Integrity.isValid(this) && BlindSpotService.enabled(this)
                && Settings.canDrawOverlays(this)) {
            BlindSpotService.apply(this);
        }
        if (checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE)
                != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.READ_EXTERNAL_STORAGE,
                    Manifest.permission.WRITE_EXTERNAL_STORAGE}, REQ_PERM);
        } else {
            refresh();
        }
        updateExportChip();
        ui.removeCallbacks(exportChipTick);
        ui.postDelayed(exportChipTick, 30000);
        syncDockRecordState();
        ui.removeCallbacks(dockRecTick);
        ui.postDelayed(dockRecTick, 5000);
    }

    @Override
    protected void onPause() {
        saveTimelineState();

        super.onPause();
        ui.removeCallbacks(exportChipTick);
        ui.removeCallbacks(dockRecTick);
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] perms, int[] results) {
        super.onRequestPermissionsResult(code, perms, results);
        if (!blocked) refresh();
    }

    /** 按日期搜索（只到天） */
    private void pickDate() {
        Calendar now = Calendar.getInstance();
        if (searchDay != null) {
            try {
                Date d = new SimpleDateFormat("yyyyMMdd", Locale.US).parse(searchDay);
                if (d != null) now.setTimeInMillis(d.getTime());
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        new DatePickerDialog(this, (dp, y, m, d) -> {
            Calendar c = Calendar.getInstance();
            c.set(Calendar.YEAR, y);
            c.set(Calendar.MONTH, m);
            c.set(Calendar.DAY_OF_MONTH, d);
            searchDay = new SimpleDateFormat("yyyyMMdd", Locale.US).format(c.getTime());
            applyFilter();
            Toast.makeText(this, "已筛选 " + new SimpleDateFormat("MM-dd", Locale.US)
                    .format(c.getTime()) + " 的录像", Toast.LENGTH_SHORT).show();
        }, now.get(Calendar.YEAR), now.get(Calendar.MONTH),
                now.get(Calendar.DAY_OF_MONTH)).show();
    }

    /**
     * 跳转到「显示在其他应用上层」设置页，带三级回退：
     * 1) 悬浮窗权限页  2) 应用详情页  3) 提示手动查找
     */
    private void openOverlaySettings() {
        Uri pkg = Uri.parse("package:" + getPackageName());
        Intent[] candidates = {
                new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION, pkg),
                new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, pkg),
        };
        for (Intent it : candidates) {
            if (getPackageManager().resolveActivity(it, 0) != null) {
                try {
                    startActivity(it);
                    return;
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            }
        }
        pendingOverlay = false;
        Toast.makeText(this,
                "此车机没有悬浮窗权限设置页\n"
                        + "请去 应用管家 → 应用管理 → 四路记录仪 → 打开「悬浮窗权限」",
                Toast.LENGTH_LONG).show();
    }

    /** 悬浮窗开关（需要“显示在其他应用上层”权限） */
    private int dp(int v) {
        return Math.round(getResources().getDisplayMetrics().density * v);
    }

    /** 二维码取不到时重试几次（daemon 可能正在重新生成） */
    private Bitmap fetchQrBitmapWithRetry() {
        for (int i = 0; i < 3; i++) {
            Bitmap b = fetchQrBitmap();
            if (b != null) return b;
            try {
                Thread.sleep(500);
            } catch (InterruptedException ignored) {
            }
        }
        return null;
    }

    /** 从本地 daemon 取二维码图片 */
    private Bitmap fetchQrBitmap() {
        try {
            java.net.HttpURLConnection c = (java.net.HttpURLConnection) new java.net.URL(
                    "http://127.0.0.1:" + Remote.port(this) + "/qr.png").openConnection();
            c.setConnectTimeout(1500);
            c.setReadTimeout(3000);
            return android.graphics.BitmapFactory.decodeStream(c.getInputStream());
        } catch (Exception e) {
            Log.w(TAG, "qr fetch failed: " + e);
            return null;
        }
    }

    private static String key(Segment sg) { return sg.kind + "|" + sg.prefix; }

    private void enterSelect(Segment sg) {
        selecting = true;
        selected.clear();
        if (sg != null) selected.add(key(sg));
        refreshSelectionUi();
    }

    private void exitSelect() {
        selecting = false;
        selected.clear();
        refreshSelectionUi();
    }

    private void refreshSelectionUi() {
        if (selBar == null) return;
        selBar.setVisibility(selecting ? View.VISIBLE : View.GONE);
        if (selCount != null) selCount.setText("已选 " + selected.size() + " 段");
        if (list != null && list.getAdapter() instanceof BaseAdapter) {
            ((BaseAdapter) list.getAdapter()).notifyDataSetChanged();
        }
    }

    private void confirmDelete() {
        int n = selected.size();
        if (n == 0) {
            Toast.makeText(this, "先选择要删除的录像", Toast.LENGTH_SHORT).show();
            return;
        }
        new android.app.AlertDialog.Builder(this)
                .setTitle("删除录像")
                .setMessage("确定删除选中的 " + n + " 段录像？\n删除后无法恢复。")
                .setPositiveButton("删除", (d, w) -> doDelete())
                .setNegativeButton("取消", null)
                .show();
    }

    private void doDelete() {
        final java.util.List<Segment> targets = new java.util.ArrayList<>();
        for (Segment sg : segments) if (selected.contains(key(sg))) targets.add(sg);
        exitSelect();
        new Thread(() -> {
            int ok = 0, fail = 0;
            for (Segment sg : targets) {
                int r = Remote.delete(this, sg.kind, sg.prefix);
                if (r >= 0) ok++; else fail++;
            }
            final int fok = ok, ffail = fail;
            runOnUiThread(() -> {
                Toast.makeText(this, "已删除 " + fok + " 段" + (ffail > 0 ? "，失败 " + ffail : ""),
                        Toast.LENGTH_LONG).show();
                refresh();
            });
        }).start();
    }

    // ==================== Dock：暂停/开始录制 ====================

    /** 拉一次 /status，把 Dock 图标切成「暂停」或「开始」 */
    /** 状态栏状态项：只在状态（绿/橙/红）变化时重发通知，避免每 5 秒刷一次 */
    private int lastStatusBarState = -1;

    private void syncDockRecordState() {
        new Thread(() -> {
            String t = Remote.statusText(this);
            if (t == null) return;
            int rec = -1;
            for (String line : t.split("\n")) {
                if (line.startsWith("rec=")) {
                    try {
                        rec = Integer.parseInt(line.substring(4).trim());
                    } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                }
            }
            if (rec < 0) return;
            // 顺手把顶部状态胶囊也刷新一下：分段会一直翻，光靠列表数据会越来越旧
            // （2026-11-21：列表两分钟没刷新 → 明明在录却显示"已停止"）
            final long segTs = parseSegTime(t);
            final boolean recNow = (rec == 1);
            runOnUiThread(() -> updateStatusPill(recNow, segTs));
            final int sbState = StatusBarItem.stateFromStatus(t);
            if (lastStatusBarState != sbState) {
                lastStatusBarState = sbState;
                StatusBarItem.update(MainActivity.this, sbState, "点开可暂停/继续");
            }
            final boolean on = recNow;
            if (on == dockRecording) return;
            dockRecording = on;
            runOnUiThread(() -> applyDockRecordIcon(on));
        }, "dock-rec").start();
    }

    /** 从 /status 的 seg=YYYYMMDD_HHMMSS 里取当前分段开始时间 */
    private long parseSegTime(String status) {
        try {
            for (String line : status.split("\n")) {
                if (!line.startsWith("seg=")) continue;
                String v = line.substring(4).trim();
                if (v.length() < 15) return 0;
                java.text.SimpleDateFormat f =
                        new java.text.SimpleDateFormat("yyyyMMdd_HHmmss", java.util.Locale.US);
                java.util.Date d = f.parse(v);
                return d == null ? 0 : d.getTime();
            }
        } catch (Exception e) {
            android.util.Log.w(TAG, "parseSegTime: " + e);
        }
        return 0;
    }

    /** 顶部胶囊：录制中/已停止 + 最近时间（用 daemon 的当前分段推算，不依赖列表刷新） */
    private void updateStatusPill(boolean recording, long segTs) {
        if (statusText == null || lastTime == null) return;
        if (segTs <= 0) return;
        statusText.setText(recording ? "录制中" : "已停止");
        styleStatusPill(recording ? 0xFFE6F7EC : 0x1AFF9500,
                recording ? 0xFF34C759 : 0xFFFF9500);
        String hhmmss = new java.text.SimpleDateFormat("HH:mm:ss", java.util.Locale.US)
                .format(new java.util.Date(segTs));
        lastTime.setText("最近 " + hhmmss);
    }

    private void applyDockRecordIcon(boolean recording) {
        if (dockPauseIcon == null) return;
        dockPauseIcon.setImageResource(recording ? R.drawable.ic_pause : R.drawable.ic_record);
        // 录制中：红色（表示"点一下会暂停"）；已暂停：主题色（"点一下开始录"）
        dockPauseIcon.setColorFilter(recording ? 0xFFE5484D : 0xFF007AFF);
    }

    /** 状态栏图标点进来的二级菜单：和状态栏插件面板同款（深色小卡片） */
    private void showStatusPanel() {
        if (isFinishing()) return;
        new Thread(() -> {
            String st = Remote.statusText(this);
            final boolean rec = st != null
                    && StatusBarItem.stateFromStatus(st) == StatusBarItem.STATE_REC;
            runOnUiThread(() -> {
                final float d = getResources().getDisplayMetrics().density;
                android.app.Dialog dlg = new android.app.Dialog(this);
                android.widget.LinearLayout root = new android.widget.LinearLayout(this);
                root.setOrientation(android.widget.LinearLayout.VERTICAL);
                root.setPadding((int) (18 * d), (int) (16 * d), (int) (18 * d), (int) (14 * d));
                android.graphics.drawable.GradientDrawable bg =
                        new android.graphics.drawable.GradientDrawable();
                bg.setColor(0xF21A1B20);
                bg.setCornerRadius(14 * d);
                root.setBackground(bg);

                android.widget.TextView title = new android.widget.TextView(this);
                title.setText("四路记录仪");
                title.setTextColor(0x99FFFFFF);
                title.setTextSize(12);
                root.addView(title);

                android.widget.TextView state = new android.widget.TextView(this);
                state.setText(rec ? "录制中" : "已暂停");
                state.setTextColor(rec ? 0xFF2ECC71 : 0xFFFFB020);
                state.setTextSize(22);
                state.setPadding(0, (int) (6 * d), 0, 0);
                root.addView(state);

                android.widget.TextView sub = new android.widget.TextView(this);
                sub.setText("点开可暂停/继续");
                sub.setTextColor(0x8AFFFFFF);
                sub.setTextSize(12);
                sub.setPadding(0, (int) (4 * d), 0, (int) (12 * d));
                root.addView(sub);

                android.widget.LinearLayout row = new android.widget.LinearLayout(this);
                row.setOrientation(android.widget.LinearLayout.HORIZONTAL);
                android.widget.Button b1 = pill(d, rec ? "暂停" : "继续");
                android.widget.Button b2 = pill(d, "打开 App");
                b1.setOnClickListener(v -> {
                    dlg.dismiss();
                    toggleRecording();
                });
                b2.setOnClickListener(v -> dlg.dismiss());
                android.widget.LinearLayout.LayoutParams lp1 =
                        new android.widget.LinearLayout.LayoutParams(0, -2, 1f);
                lp1.setMarginEnd((int) (8 * d));
                row.addView(b1, lp1);
                row.addView(b2, new android.widget.LinearLayout.LayoutParams(0, -2, 1f));
                root.addView(row);

                dlg.setContentView(root);
                android.view.Window w = dlg.getWindow();
                if (w != null) {
                    w.setBackgroundDrawable(new android.graphics.drawable.ColorDrawable(0));
                    w.setLayout((int) (320 * d), -2);
                    w.setGravity(android.view.Gravity.CENTER);
                }
                dlg.show();
            });
        }, "status-panel").start();
    }

    private android.widget.Button pill(float d, String text) {
        android.widget.Button b = new android.widget.Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(14);
        b.setTextColor(0xFFFFFFFF);
        android.graphics.drawable.GradientDrawable bg = new android.graphics.drawable.GradientDrawable();
        bg.setColor(0x33FFFFFF);
        bg.setCornerRadius(20 * d);
        b.setBackground(bg);
        b.setMinHeight((int) (40 * d));
        return b;
    }

    /** 点 Dock 的暂停/开始：交给 daemon（自动/手动模式它自己判断怎么停） */
    private void toggleRecording() {
        final boolean wantRecord = !dockRecording;
        // 乐观更新：先把图标翻过去。以前要等 daemon 走完（关/开 4 个编码器 + 一次 /status）
        // 才变，手感就是"点了没反应"。
        dockRecording = wantRecord;
        applyDockRecordIcon(wantRecord);
        Toast.makeText(this, wantRecord ? "正在开始录制…" : "正在暂停录制…",
                Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            boolean ok = Remote.setRecording(this, wantRecord);
            final boolean rec = ok && Remote.isRecording(this);
            runOnUiThread(() -> {
                dockRecording = rec;
                applyDockRecordIcon(rec);
                if (!ok) {
                    Toast.makeText(this, "操作失败（录制进程没在跑？）", Toast.LENGTH_SHORT).show();
                    refresh();
                } else if (rec != wantRecord) {
                    // 状态没切过去（比如导出正占着 VPU），以真实状态为准
                    Toast.makeText(this, rec ? "仍在录制" : "仍是暂停", Toast.LENGTH_SHORT).show();
                    refresh();
                } else {
                    Toast.makeText(this, rec ? "正在录制" : "已暂停录制", Toast.LENGTH_SHORT).show();
                    lastStatusBarState = rec ? StatusBarItem.STATE_REC : StatusBarItem.STATE_PAUSED;
                    StatusBarItem.update(this, lastStatusBarState, "点开可暂停/继续");
                    // 延后刷新：暂停/恢复的一两秒里 daemon 正在关/开编码器、换段，
                    // 立刻 refresh 会重排时间轴 + 重拉缩略图，叠在一起更卡。
                    dockHandler.removeCallbacks(dockRefreshRun);
                    dockHandler.postDelayed(dockRefreshRun, 1500);
                }
            });
        }, "dock-rec-toggle").start();
    }

    private final android.os.Handler dockHandler =
            new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable dockRefreshRun = this::refresh;

    /** 手机看：从心跳里取车机 IP + 令牌，弹出二维码 */
    private void showPhoneUrl() {
        showPhoneUrl(0);
    }

    /** attempt>0 表示联网后的自动重试 */
    private void showPhoneUrl(int attempt) {
        new Thread(() -> {
            String text = Remote.statusText(this);
            String ip = "", token = "";
            if (text != null) {
                for (String line : text.split("\n")) {
                    if (line.startsWith("ip=")) ip = line.substring(3).trim();
                    else if (line.startsWith("token=")) token = line.substring(6).trim();
                }
            }
            final Bitmap qrBmp = fetchQrBitmapWithRetry();   // 必须后台线程取
            final String ftether = PlatformKit.tetherState(this);   // 后台线程读，别在主线程做 HTTP

            final String fip = ip, ftok = token;
            runOnUiThread(() -> {
                // 没联网也照常进这个页面，只是不给二维码，提供"开启热点"
                final String url = fip.isEmpty()
                        ? "（车机还没有网络地址）"
                        : "http://" + fip + ":" + Remote.port(this) + "/?k=" + ftok;
                View box = getLayoutInflater().inflate(R.layout.phone_dialog, null);
                ImageView qrView = box.findViewById(R.id.pd_qr);
                TextView urlView = box.findViewById(R.id.pd_url);
                Button hotspotBtn = box.findViewById(R.id.pd_hotspot);
                if (hotspotBtn != null) {
                    hotspotBtn.setVisibility(View.VISIBLE);
                    hotspotBtn.setText("on".equals(ftether) ? "关闭车机热点" : "开启车机热点");
                    hotspotBtn.setOnClickListener(v -> toggleHotspot(hotspotBtn));
                }
                if (fip.isEmpty()) {
                    qrView.setVisibility(View.GONE);
                    urlView.setText("车机当前没有联网。\n\n"
                            + "点下面的按钮开启车机热点，\n"
                            + "手机连上车机热点后，再回来扫二维码。");
                } else if (qrBmp != null) {
                    qrView.setImageBitmap(qrBmp);
                    urlView.setText("手机连同一个热点，微信扫一扫\n或浏览器打开：\n" + url);
                } else {
                    // 二维码取不到：区分「进程没起来」和「进程是旧版（没有 /qr.png）」
                    qrView.setVisibility(View.GONE);
                    boolean daemonAlive = Remote.statusText(this) != null;
                    urlView.setText(daemonAlive
                            ? "二维码暂时不可用：录制进程是旧版\n"
                              + "请到「设置 → 工具」点一次「一键启用」\n\n"
                              + "也可以直接在手机浏览器打开：\n" + url
                            : "二维码暂时不可用：录制进程没启动\n"
                              + "请到「设置 → 工具」点「一键启用」\n\n"
                              + "也可以直接在手机浏览器打开：\n" + url);
                }

                android.app.AlertDialog.Builder b = new android.app.AlertDialog.Builder(this)
                        .setTitle("手机看录像")
                        .setView(box)
                        .setPositiveButton("复制网址", (d, w) -> {
                            android.content.ClipboardManager cm =
                                    (android.content.ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
                            cm.setPrimaryClip(android.content.ClipData.newPlainText("url", url));
                            Toast.makeText(this, "已复制到剪贴板", Toast.LENGTH_SHORT).show();
                        })
                        .setNegativeButton("关闭", null);
                if (qrBmp == null) {
                    b.setNeutralButton("去启用", (d2, w2) -> showSettingsPage());
                }
                final android.app.AlertDialog dlg = b.create();
                dlgRef = dlg;
                dlg.setOnShowListener(d -> {
                    android.view.Window w = dlg.getWindow();
                    if (w != null) {
                        w.setLayout(dp(580), android.view.ViewGroup.LayoutParams.WRAP_CONTENT);
                        w.setGravity(android.view.Gravity.CENTER);
                    }
                });
                dlg.show();
            });
        }).start();
    }

    /** 开/关热点：走 daemon 的 root 通道（不需要 adb、不需要系统权限） */
    private void toggleHotspot(Button btn) {
        btn.setEnabled(false);
        btn.setText("正在切换…");
        new Thread(() -> {
            final boolean on = PlatformKit.isTetheringOn(this);
            final String msg = PlatformKit.setTethering(this, !on);
            // 开热点后等车机拿到地址（最多 20 秒）
            boolean gotIp = false;
            if (!on) {
                for (int i = 0; i < 10; i++) {
                    try {
                        Thread.sleep(2000);
                    } catch (InterruptedException ignored) {
                    }
                    String t = Remote.statusText(this);
                    if (t != null && t.contains("\nip=") && !t.contains("\nip=\n")) {
                        gotIp = true;
                        break;
                    }
                }
            }
            final boolean fOn = !on, fIp = gotIp;
            runOnUiThread(() -> {
                btn.setEnabled(true);
                btn.setText(fOn ? "关闭车机热点" : "开启车机热点");
                Toast.makeText(this, msg, Toast.LENGTH_LONG).show();
                if (fOn && fIp) {
                    if (dlgRef != null && dlgRef.isShowing()) dlgRef.dismiss();
                    showPhoneUrl();
                }
            });
        }, "hotspot-toggle").start();
    }

    /** 用自带的 adb 客户端直接授权悬浮窗（不需要应用管家） */
    private boolean tryGrantOverlayByAdb() {
        Adb adb = new Adb();
        try {
            adb.connect();
            adb.ensureRoot();
            String out = adb.exec("appops set " + getPackageName() + " SYSTEM_ALERT_WINDOW allow 2>&1");
            String chk = adb.exec("appops get " + getPackageName() + " SYSTEM_ALERT_WINDOW");
            Log.i(TAG, "grant overlay by adb: " + out.trim() + " | " + chk.trim());
            return Settings.canDrawOverlays(this);
        } catch (Exception e) {
            Log.w(TAG, "grant overlay failed: " + e);
            return false;
        } finally {
            adb.close();
        }
    }

    private void toggleOverlay() {
        if (Settings.canDrawOverlays(this)) {
            applyOverlayToggle();
            return;
        }
        // 没有权限：先在后台用自带 adb 直接授权（不依赖应用管家）
        Toast.makeText(this, "正在申请悬浮窗权限…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            boolean ok = tryGrantOverlayByAdb();
            runOnUiThread(() -> {
                if (ok && Settings.canDrawOverlays(this)) {
                    Toast.makeText(this, "已自动授权悬浮窗", Toast.LENGTH_SHORT).show();
                    applyOverlayToggle();
                } else {
                    pendingOverlay = true;
                    new android.app.AlertDialog.Builder(this)
                            .setTitle("需要悬浮窗权限")
                            .setMessage("自动授权失败，请手动允许「显示在其他应用上层」。\n\n"
                                    + "如果系统设置里找不到开关，可在电脑上执行：\n"
                                    + "adb shell appops set com.dashcam.viewer "
                                    + "SYSTEM_ALERT_WINDOW allow")
                            .setPositiveButton("去系统设置", (d, w) -> openOverlaySettings())
                            .setNegativeButton("取消", (d, w) -> pendingOverlay = false)
                            .show();
                }
            });
        }).start();
    }

    /** 真正开关悬浮窗（已确认有权限） */
    private void applyOverlayToggle() {
        boolean on = getSharedPreferences("ui", MODE_PRIVATE).getBoolean("overlay", false);
        Intent svc = new Intent(this, OverlayService.class);
        if (on) {
            stopService(svc);
            getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("overlay", false).apply();
            Toast.makeText(this, "悬浮窗已关闭", Toast.LENGTH_SHORT).show();
        } else {
            startForegroundService(svc);
            getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("overlay", true).apply();
            Toast.makeText(this, "悬浮窗已开启（点击圆点保留最近 5 段）", Toast.LENGTH_LONG).show();
        }
    }

    private void open(String prefix, String kind) {
        showPlayerPage(prefix, kind, null);
    }

    private android.view.View playerRoot;
    private PlayerPage playerPage;

    private void showPlayerPage(String prefix, String kind, String ch) {
        android.view.ViewGroup host = findViewById(R.id.pageHost);
        if (host == null) return;
        clearPages();
        playerRoot = getLayoutInflater().inflate(R.layout.player, host, false);
        host.addView(playerRoot);
        if (homeRoot != null) homeRoot.setVisibility(android.view.View.GONE);
        if (settingsRoot != null) settingsRoot.setVisibility(android.view.View.GONE);
        playerPage = new PlayerPage(this, playerRoot, prefix, kind, ch, this::closePlayerPage,
                (p2x, k2x) -> showPlayerPage(p2x, k2x, null));
    }

    private void closePlayerPage() {
        if (playerPage != null) {
            playerPage.release();
            playerPage = null;
        }
        if (playerRoot != null) {
            android.view.ViewGroup host = findViewById(R.id.pageHost);
            if (host != null) host.removeView(playerRoot);
            playerRoot = null;
        }
        showHomePage();
    }

    private android.view.View liveRoot;
    private LivePreviewPage livePage;

    private void showLivePreviewPage() {
        android.view.ViewGroup host = findViewById(R.id.pageHost);
        if (host == null) return;
        clearPages();
        liveRoot = getLayoutInflater().inflate(R.layout.preview_share, host, false);
        host.addView(liveRoot);
        if (homeRoot != null) homeRoot.setVisibility(android.view.View.GONE);
        if (settingsRoot != null) settingsRoot.setVisibility(android.view.View.GONE);
        livePage = new LivePreviewPage(this, liveRoot, this::closeLivePreviewPage);
    }

    private void closeLivePreviewPage() {
        if (livePage != null) {
            livePage.onDestroy();
            livePage = null;
        }
        if (liveRoot != null) {
            android.view.ViewGroup host = findViewById(R.id.pageHost);
            if (host != null) host.removeView(liveRoot);
            liveRoot = null;
        }
        showHomePage();
    }

    private android.view.View previewRoot;
    private PreviewPage previewPage;

    void showPreviewPage() {
        android.view.ViewGroup host = findViewById(R.id.pageHost);
        if (host == null) return;
        clearPages();
        previewRoot = getLayoutInflater().inflate(R.layout.preview, host, false);
        host.addView(previewRoot);
        previewPage = new PreviewPage(this, previewRoot, this::showHomePage);
    }

    private boolean onPreviewPage() {
        return previewPage != null;
    }

    private boolean onLivePreviewPage() {
        return livePage != null;
    }

    private boolean onPlayerPage() {
        return playerPage != null;
    }

    // ---------------- 数据 ----------------

    private void refresh() {
        thumbPool.execute(() -> {
            Remote.Snapshot snap = Remote.snapshot(this);
            // 心跳里有 storage_actual（偏好 != 实际时能看出来）和 usbfail；
            // 以前 readUsbCapacity() 写完却没人调用，界面只能拿偏好当实际显示。
            readUsbCapacity();
            List<Remote.Seg> remote = snap.segs;
            List<Segment> built = new ArrayList<>();
            for (Remote.Seg seg : remote) {
                if (seg.bytes < 100 * 1024) continue;
                Segment s = new Segment();
                s.prefix = seg.prefix;
                s.kind = seg.kind;
                s.bytes = seg.bytes;
                s.remote = seg;
                s.emergency = "emergency".equals(seg.kind);
                s.event = s.emergency;
                s.newest = prefixMillis(seg.prefix);
                built.add(s);
            }
            built.sort((a, b) -> b.prefix.compareTo(a.prefix));
            ui.post(() -> {
                if (snap.storage != null && !snap.storage.isEmpty()) daemonStorage = snap.storage;
                if (snap.usbTotal > 0) usbTotal = snap.usbTotal;
                if (snap.usbFree > 0) usbFree = snap.usbFree;
                allSegments.clear();
                allSegments.addAll(built);
                if (built.isEmpty()) {
                    String reason = describeEmpty();
                    empty.setText(reason);
                    Toast.makeText(this, reason, Toast.LENGTH_LONG).show();
                }
                maxBytes = readMaxBytes();
                applyFilter();
            });
        });
    }

    // ---- 安装状态（供首启引导用）----
    private boolean sysInstalled() {
        return getSharedPreferences("sys", MODE_PRIVATE).getBoolean("installed", false);
    }

    /** 是否装完还没重启（重启后自动清除） */
    private boolean sysNeedsReboot() {
        android.content.SharedPreferences sp = getSharedPreferences("sys", MODE_PRIVATE);
        if (!sp.getBoolean("needsReboot", false)) return false;
        long bootAt = sp.getLong("bootAt", 0);
        if (bootAt > 0 && android.os.SystemClock.elapsedRealtime() < bootAt - 5000) {
            // 当前开机时间比安装时还短 → 中途重启过
            sp.edit().putBoolean("needsReboot", false).apply();
            return false;
        }
        return true;
    }

    /** 列表为空时给出真正的原因，方便车友反馈。
     *  注意：录制进程的心跳可能写不进 App 目录（HAL 域权限），此时只能靠 HTTP。
     *  旧代码用"文件的 mtime"算年龄，文件不存在时 mtime=0，age 恒大于 30 秒，
     *  于是明明在录也报"心跳超过 30 秒"——这是误报。 */
    private String describeEmpty() {
        File status = new File(getExternalFilesDir(null), "status.txt");
        long fileAgeMs = status.exists() ? System.currentTimeMillis() - status.lastModified() : -1;

        // 不要在 UI 线程发 HTTP：列表为空时这里会被调用，主线程网络会抛
        // NetworkOnMainThreadException，反而把"空列表"伪装成"连不上录制进程"。
        // daemonEpoch 由 refresh() 的后台线程每 2 秒刷新，直接用它。
        long httpAgeSec = -1;
        if (daemonEpoch > 0) {
            httpAgeSec = System.currentTimeMillis() / 1000 - daemonEpoch;
        }

        boolean everUp = (fileAgeMs >= 0) || (daemonEpoch > 0);
        if (!everUp) {
            if (!sysInstalled()) {
                return "还没启用\n请到「设置 → 工具」点一键启用";
            }
            if (sysNeedsReboot()) {
                return "已安装，等待重启\n请重启车机，重启后会自动开始录制";
            }
            return "录制进程没有运行\n请重启车机，或重新一键启用";
        }

        boolean fresh = (fileAgeMs >= 0 && fileAgeMs <= 30_000)
                || (httpAgeSec >= 0 && httpAgeSec <= 30);
        if (!fresh) {
            return "录制进程已停止（心跳超过 30 秒）\n请重启车机，或重新一键启用";
        }
        if (!Remote.lastError.isEmpty()) {
            return "连接录制进程失败（端口 " + Remote.port(this) + "）\n" + Remote.lastError;
        }
        return "还没有录像\n新装后需要录满一段（默认 60 秒）才会出现在列表里";
    }

    private static long prefixMillis(String prefix) {
        try {
            return new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).parse(prefix).getTime();
        } catch (Exception e) {
            return 0;
        }
    }

    /** 按筛选条件 + 时间搜索重建列表 */
    private void applyFilter() {
        segments.clear();
        for (Segment s : allSegments) {
            if (filterMode == 1 && s.emergency) continue;
            if (filterMode == 2 && !s.emergency) continue;
            if (searchDay != null && !s.prefix.startsWith(searchDay)) continue;
            segments.add(s);
        }
        String[] names = {"全部", "普通", "紧急"};
        Button fb = findViewById(R.id.filter);
        if (fb != null) {
            fb.setText(names[filterMode]);
            fb.setOnClickListener(v -> {
                filterMode = (filterMode + 1) % 3;
                applyFilter();
                updateHeader();
            });
        }
        // 新版时间轴把右下角按钮改成了"全部/相册"入口 → 打开 Photos 时间轴
        android.view.View photosEntry = findViewById(R.id.tlPhotos);
        if (photosEntry != null) {
            photosEntry.setOnClickListener(v -> showPhotoPage());
        }
        clearSearch.setVisibility(searchDay != null ? View.VISIBLE : View.GONE);
        String title = names[filterMode] + "片段（" + segments.size() + " 段）";
        if (searchDay != null) {
            String pretty = searchDay;
            try {
                Date d = new SimpleDateFormat("yyyyMMdd", Locale.US).parse(searchDay);
                if (d != null) pretty = new SimpleDateFormat("MM-dd", Locale.US).format(d);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            title = "搜索 " + pretty + "（" + segments.size() + " 段）";
        }
        listTitle.setText(title);
        adapter.notifyDataSetChanged();
        empty.setVisibility(segments.isEmpty() ? View.VISIBLE : View.GONE);
        updateHeader();
    }

    private long readMaxBytes() {
        long mb = 8000;
        File appDir = getExternalFilesDir(null);
        File[] files = {
                new File(Storage.internal(), "settings.conf"),
                new File(Storage.internal(), "settings_app.conf"),
                appDir == null ? null : new File(appDir, "settings_app.conf"),
        };
        for (File f : files) {
            if (f == null || !f.exists()) continue;
            try (java.io.BufferedReader r = new java.io.BufferedReader(
                    new java.io.FileReader(f))) {
                String line;
                while ((line = r.readLine()) != null) {
                    if (line.startsWith("max_mb=")) {
                        mb = Long.parseLong(line.substring(7).trim());
                    }
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        return mb * 1024 * 1024;
    }

    /** 解析心跳文本（文件或 HTTP /status 都走这里） */
    private void applyStatusText(String text) {
        if (text == null) return;
        for (String line : text.split("\n")) {
            if (line.startsWith("usbtotal=")) {
                try { usbTotal = Long.parseLong(line.substring(9).trim()); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            } else if (line.startsWith("usbfree=")) {
                try { usbFree = Long.parseLong(line.substring(8).trim()); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            } else if (line.startsWith("storage_actual=")) {
                daemonActual = line.substring(15).trim();
            } else if (line.startsWith("storage=")) {
                daemonStorage = line.substring(8).trim();
            } else if (line.startsWith("usbmount=")) {
                usbMount = line.substring(9).trim();
            } else if (line.startsWith("epoch=")) {
                try { daemonEpoch = Long.parseLong(line.substring(6).trim()); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            } else if (line.startsWith("usbfail=")) {
                usbFail = line.substring(8).trim();
            }
        }
    }

    /** 读录制进程心跳里的 U 盘容量 */
    private void readUsbCapacity() {
        usbTotal = 0;
        usbFree = 0;
        daemonStorage = "";
        daemonActual = "";
        usbMount = "";
        usbFail = "";
        daemonEpoch = 0;
        File status = new File(getExternalFilesDir(null), "status.txt");
        boolean fresh = status.exists()
                && (System.currentTimeMillis() - status.lastModified()) < 15000;
        if (fresh) {
            try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(status))) {
                StringBuilder all = new StringBuilder();
                String line;
                while ((line = r.readLine()) != null) all.append(line).append('\n');
                applyStatusText(all.toString());
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        // 文件写不进来（HAL 域权限受限）时会过期：改从 HTTP /status 取
        long age = System.currentTimeMillis() / 1000 - daemonEpoch;
        if (daemonEpoch == 0 || age > 15) {
            applyStatusText(Remote.statusText(this));
        }
    }

    private void updateHeader() {
        long used = 0, newest = 0;
        for (Segment s : allSegments) {
            used += s.bytes;
            newest = Math.max(newest, s.newest);
        }
        // 老 daemon 没有 storage_actual：退回用偏好（3.3 起两者都上报）
        String actual = daemonActual.isEmpty() ? daemonStorage : daemonActual;
        boolean usbMode = "usb".equals(actual);
        boolean prefUsb = "usb".equals(daemonStorage);
        boolean usbKnown = usbTotal > 0;
        long capacity = maxBytes;
        long shownUsed = used;
        if (usbMode && usbKnown) {
            capacity = usbTotal;
            shownUsed = usbTotal - usbFree;   // U 盘：按真实剩余空间算
        }
        int pct = (int) Math.min(100, shownUsed * 100 / Math.max(1, capacity));
        usageBar.setProgress(pct);
        int events = 0;
        for (Segment s : allSegments) if (s.emergency || s.event) events++;
        if (daemonStorage.isEmpty()) {
            // 没有心跳 = 录制进程没起来
            String hint;
            if (!sysInstalled()) hint = "未启用 · 请到设置 → 系统集成点一键启用";
            else if (sysNeedsReboot()) hint = "已安装 · 重启车机后开始录制";
            else hint = "录制进程未运行 · 请重启车机";
            usageText.setText(hint);
            return;
        }
        String where;
        if (usbMode) {
            // 实际就在 U 盘；usbfail 只表示"上一次探测失败过"
            where = usbFail.isEmpty() ? "U 盘" : "U 盘（上次探测异常，见诊断）";
        } else if (prefUsb) {
            // 选了 U 盘但实际在录内置：把原因写在标题里，别再让人以为在录 U 盘
            where = usbKnown ? "内置存储（⚠ U 盘不可写）"
                             : "内置存储（⚠ U 盘未识别，USB 口开了有线 ADB 也会这样）";
        } else {
            where = "内置存储";
        }
        if (capacity > 0 && capacity < 1073741824L) {
            // 小于 1 GB 的盘按 MB 显示，否则会四舍五入成「0.0 GB / 0 GB」
            usageText.setText(String.format(Locale.US, "%s · 已用 %d MB / %d MB · %d 段 · %d 紧急",
                    where, shownUsed >> 20, capacity >> 20,
                    allSegments.size(), events));
        } else {
            usageText.setText(String.format(Locale.US, "%s · 已用 %.1f GB / %.0f GB · %d 段 · %d 紧急",
                    where, shownUsed / 1073741824.0, capacity / 1073741824.0,
                    allSegments.size(), events));
        }

        if (newest == 0) {
            statusText.setText("未检测到录像");
            styleStatusPill(0x1A8E8E93, 0xFF8E8E93);
            lastTime.setText("");
            return;
        }
        SimpleDateFormat fmt = new SimpleDateFormat("HH:mm:ss", Locale.US);
        long age = System.currentTimeMillis() - newest;
        if (age < 120_000) {
            statusText.setText("录制中");
            styleStatusPill(0xFFE6F7EC, 0xFF34C759);
        } else {
            statusText.setText("已停止");
            styleStatusPill(0x1AFF9500, 0xFFFF9500);
        }
        lastTime.setText("最近 " + fmt.format(new Date(newest)));
    }


    /** 状态胶囊：绿=录制中、灰=已停止、红=异常 */
    private void styleStatusPill(int bgColor, int dotColor) {
        android.view.View pill = findViewById(R.id.statusPill);
        if (pill != null) {
            android.graphics.drawable.GradientDrawable g = new android.graphics.drawable.GradientDrawable();
            g.setShape(android.graphics.drawable.GradientDrawable.RECTANGLE);
            g.setCornerRadius(999f);
            g.setColor(bgColor);
            pill.setBackground(g);
        }
        if (dot != null) {
            android.graphics.drawable.GradientDrawable d = new android.graphics.drawable.GradientDrawable();
            d.setShape(android.graphics.drawable.GradientDrawable.OVAL);
            d.setColor(dotColor);
            dot.setBackground(d);
            dot.setAlpha(1f);
        }
    }

    /** 缩略图来自录制进程写的 <prefix>.thumb（4 路 320x200 NV12），App 只做颜色转换 */
    private static final String[] THUMB_ORDER = {"rear", "right", "left", "front"};
    private static final int TW = 320, TH = 200;

    private Bitmap thumb(Segment s, String channel, int w) {
        if (s.remote == null) return null;
        File f = Remote.fetchThumb(this, s.remote);
        if (f == null) return null;
        int idx = 0;
        for (int i = 0; i < THUMB_ORDER.length; i++) {
            if (THUMB_ORDER[i].equals(channel)) idx = i;
        }
        int size = TW * TH * 3 / 2;
        byte[] data = new byte[size];
        try (java.io.RandomAccessFile raf = new java.io.RandomAccessFile(f, "r")) {
            raf.seek((long) idx * size);
            raf.readFully(data);
        } catch (Exception e) {
            return null;
        }
        return nv12ToBitmap(data, TW, TH);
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
                int b = (298 * c + 516 * d + 128) >> 8;
                r = r < 0 ? 0 : (r > 255 ? 255 : r);
                g = g < 0 ? 0 : (g > 255 ? 255 : g);
                b = b < 0 ? 0 : (b > 255 ? 255 : b);
                px[yRow + x] = 0xff000000 | (r << 16) | (g << 8) | b;
            }
        }
        return Bitmap.createBitmap(px, w, h, Bitmap.Config.ARGB_8888);
    }

    private static String sizeText(long bytes) {
        if (bytes >= 1073741824L) return String.format(Locale.US, "%.1f GB", bytes / 1073741824.0);
        return String.format(Locale.US, "%d MB", bytes / 1048576L);
    }

    // ---------------- 网格 ----------------

    private class SegmentAdapter extends BaseAdapter {
        private final SimpleDateFormat in = new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US);
        private final SimpleDateFormat hm = new SimpleDateFormat("HH:mm:ss", Locale.US);
        private final SimpleDateFormat md = new SimpleDateFormat("MM-dd", Locale.US);

        @Override
        public int getCount() {
            return segments.size();
        }

        @Override
        public Object getItem(int i) {
            return segments.get(i);
        }

        @Override
        public long getItemId(int i) {
            return i;
        }

        @Override
        public View getView(int pos, View convert, ViewGroup parent) {
            View v = convert;
            if (v == null) {
                v = LayoutInflater.from(MainActivity.this).inflate(R.layout.grid_item, parent, false);
            }
            Segment s = segments.get(pos);
            TextView time = v.findViewById(R.id.g_time);
            TextView date = v.findViewById(R.id.g_date);
            TextView badge = v.findViewById(R.id.g_badge);
            TextView size = v.findViewById(R.id.g_size);
            ImageView[] thumbs = {v.findViewById(R.id.g0), v.findViewById(R.id.g1),
                    v.findViewById(R.id.g2), v.findViewById(R.id.g3)};

            Date d = null;
            try {
                d = in.parse(s.prefix);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            time.setText(d == null ? s.prefix : hm.format(d));
            date.setText(d == null ? "" : md.format(d));
            size.setText(sizeText(s.bytes));
            TextView check = v.findViewById(R.id.g_check);
            boolean picked = selecting && selected.contains(key(s));
            check.setVisibility(picked ? View.VISIBLE : View.GONE);
            v.setAlpha(selecting && !picked ? 0.55f : 1f);

            boolean marked = s.emergency || s.event;
            badge.setVisibility(marked ? View.VISIBLE : View.GONE);
            time.setTextColor(marked ? 0xFFFF5C5C : 0xFFFFFFFF);

            for (int i = 0; i < 4; i++) {
                final ImageView iv = thumbs[i];
                final String ch = CH[i];
                final String tag = s.prefix + "#" + ch;
                iv.setTag(tag);
                iv.setImageDrawable(null);
                thumbPool.execute(() -> {
                    try {
                        Bitmap bmp = thumb(s, ch, 260);
                        Log.i(TAG, "cell " + s.prefix + "/" + ch + " -> " + (bmp != null));
                        if (bmp != null) {
                            ui.post(() -> {
                                if (tag.equals(iv.getTag())) iv.setImageBitmap(bmp);
                            });
                        }
                    } catch (Exception e) {
                        Log.e(TAG, "thumb task failed " + s.prefix + "/" + ch, e);
                    }
                });
            }
            return v;
        }
    }

    @Override
    protected void onStop() {
        super.onStop();
        if (livePage != null && !isFinishing()) closeLivePreviewPage();
    }

    protected void onDestroy() {
        try {
            unregisterReceiver(reverseOff);
        } catch (Exception ignored) {
        }
        super.onDestroy();
        thumbPool.shutdownNow();
    }

    // ---------------- 首页时间轴 ----------------
    private TimelineView tl;
    private android.view.ScaleGestureDetector screenScale;
    private long tlDayStart;
    private TextView tlDate;
    private TextView tlTime, tlSub;
    private final ImageView[] tlThumbs = new ImageView[4];
    /** 选中的分段：从 MP4 里抓一帧 1280x800 高清预览（缓存，按通道+分段） */
    /** 高清预览缓存：按字节限容（12MB），单条是 1280x800 位图时约 3 张，缩到 720 宽后约 8 张 */
    private static final int HI_CACHE_BYTES = 32 * 1024 * 1024;
    private final android.util.LruCache<String, android.graphics.Bitmap> tlHiCache =
            new android.util.LruCache<String, android.graphics.Bitmap>(HI_CACHE_BYTES) {
                @Override
                protected int sizeOf(String key, android.graphics.Bitmap value) {
                    return value.getAllocationByteCount();
                }
            };
    private final java.util.Map<String, Remote.Seg> tlRemoteByPrefix = new java.util.HashMap<>();
    private TimelineView.Seg tlSel;
    private ThumbLoader tlLoader;      // 必须在 onCreate 里创建（字段初始化时 base context 还是 null）
    /** 当前时间轴上真正显示的段：隐藏空白模式是压缩后的列表，预取必须用这份，否则坐标对不上 */
    private java.util.List<TimelineView.Seg> tlShown = new java.util.ArrayList<>();
    private static final String[] TL_CH = {"front", "right", "left", "rear"};

    private void bindTimeline() {
        tl = findViewById(R.id.tlView);
        tl.setOnLongClickListener(v -> { showPhotoPage(); return true; });
        if (tl == null) return;
        tlTime = findViewById(R.id.tlTime);
        tlSub = findViewById(R.id.tlSub);
        tlThumbs[0] = findViewById(R.id.th0);
        tlThumbs[1] = findViewById(R.id.th1);
        tlThumbs[2] = findViewById(R.id.th2);
        tlThumbs[3] = findViewById(R.id.th3);

        // 绘制路径只读缓存：请求一律放到 prefetchTimelineThumbs() 里做（onDraw 里发请求会造成请求风暴）
        // 时间轴要缩略图时：有缓存直接给；没有就顺手拉一张（PNG 由我们自己解码，
        // 不经过 mediaserver，安全），拉到后重绘那条带子
        tl.setThumbProvider(seg -> {
            String key = "front:" + seg.prefix;
            android.graphics.Bitmap b = tlLoader.cached(key);
            if (b != null) return b;
            if (seg.emergency) {
                // 紧急段没有 .thumb 源文件（daemon 1.6.88 才补上，老数据没有）→
                // 直接从这段 MP4 抓一帧（内部会先核对文件还在不在，避免打崩 mediaserver）
                grabEmergencyThumb(seg, key);
                return null;
            }
            String url = Remote.base(this) + "/thumb1.png?kind=normal"
                    + "&prefix=" + seg.prefix + "&ch=front";
            tlLoader.request(key, url, () -> {
                if (tl != null) tl.postInvalidate();
            });
            return null;
        });
        tl.setOnCursorChanged(seg -> { if (seg != null) tlShow(seg); });
        tl.setOnSelectionDone((a, b, list) -> showSelectionDialog(list));
        // 用户手指缩放：记住这个格宽，点“今天”/下次启动都沿用
        tl.setOnUserZoom(w -> getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putFloat("tl_user_cell_w", w).apply());

        findViewById(R.id.pvFront).setOnClickListener(v -> tlPlay("front"));
        findViewById(R.id.pvLeft).setOnClickListener(v -> tlPlay("left"));
        findViewById(R.id.pvRight).setOnClickListener(v -> tlPlay("right"));
        findViewById(R.id.pvRear).setOnClickListener(v -> tlPlay("rear"));
        findViewById(R.id.pvPlayAll).setOnClickListener(v -> tlPlay(null));
        findViewById(R.id.pvLive).setOnClickListener(v -> showLivePreviewPage());

        // 恢复上次关闭时的日期/缩放/滚动位置；没有记录就用今天
        android.content.SharedPreferences tlPref =
                getSharedPreferences("tl_state", MODE_PRIVATE);
        long savedStart = tlPref.getLong("rangeStart", 0);
        long savedEnd = tlPref.getLong("rangeEnd", 0);
        if (savedStart > 0 && savedEnd > savedStart) {
            tlRangeStart = savedStart;
            tlRangeEnd = savedEnd;
            tlDayStart = savedStart;
            tlCompact = tlPref.getBoolean("compact", false);
            pendingSelPrefix = tlPref.getString("selPrefix", null);
            pendingScrollX = tlPref.getFloat("scrollX", -1);
            pendingMsPerPx = tlPref.getFloat("msPerPx", -1);
        } else {
            initRangeToday();
        }
        tlDate = findViewById(R.id.tlDate);
        android.view.View todayBtn = findViewById(R.id.tlToday);
        if (todayBtn != null) todayBtn.setOnClickListener(v -> {
            // 保留用户当前缩放，只切到今天并滚到最右最新
            float keep = getSharedPreferences("ui", MODE_PRIVATE)
                    .getFloat("tl_user_cell_w", -1);
            if (keep < dp(24)) keep = dp(72);  // 没有/无效手动记录：用正常格宽，不要 fit 成细线
            getSharedPreferences("ui", MODE_PRIVATE).edit()
                    .putFloat("tl_user_cell_w", keep).apply();
            java.util.Calendar tc = java.util.Calendar.getInstance();
            tc.set(java.util.Calendar.HOUR_OF_DAY, 0);
            tc.set(java.util.Calendar.MINUTE, 0);
            tc.set(java.util.Calendar.SECOND, 0);
            tc.set(java.util.Calendar.MILLISECOND, 0);
            long t0 = tc.getTimeInMillis();
            pendingKeepMsPerPx = keep;
            initRangeToday();
            tlCompact = false;
            pendingScrollX = -1;
            pendingMsPerPx = -1;
            pendingSelPrefix = null;
            lastStateSaveMs = 0;
            loadTimeline();
        });
        findViewById(R.id.tlPrevDay).setOnClickListener(v -> shiftDay(-1));
        android.view.View nextDayBtn = findViewById(R.id.tlNextDay);
        if (nextDayBtn != null) nextDayBtn.setOnClickListener(v -> shiftDay(1));
        // 点日期：弹出日历，可选单日或一段日期
        tlDate.setOnClickListener(v -> showDatePickDialog());
        // 双击时间轴空白处：隐藏空白（所有录像按顺序排）
        tl.setOnViewportChanged(() -> {
            updateDateLabel();
            long nowPf = System.currentTimeMillis();
            if (nowPf - lastPrefetchMs > 400) {
                lastPrefetchMs = nowPf;
                prefetchTimelineThumbs();
            }
            // 拖动/缩放时顺便记住状态（2 秒最多存一次），被强杀也不会丢
            long nowSave = System.currentTimeMillis();
            if (nowSave - lastStateSaveMs > 2000) {
                lastStateSaveMs = nowSave;
                saveTimelineState();
            }
        });
        tl.setOnBlankDoubleTap(() -> {
            tlCompact = !tlCompact;
            android.widget.Toast.makeText(this,
                    tlCompact ? "已隐藏空白：所有录像按顺序排列" : "已恢复时间轴",
                    android.widget.Toast.LENGTH_SHORT).show();
            applySegsToTimeline(tlRangeStart, tlRangeEnd);
            saveTimelineState();
        });
        loadTimeline();
    }

    private float twoFingerLastX = -1;
    private long tlRangeStart = -1, tlRangeEnd = -1;   // 时间轴范围 [start, end)
    private boolean tlCompact = false;                 // 隐藏空白：按顺序排列
    private float pendingScrollX = -1, pendingMsPerPx = -1;   // 待恢复的视口
    private float pendingKeepMsPerPx = -1;                    // 点“今天”时保留当前格宽
    private long lastStateSaveMs = 0;
    private long lastPrefetchMs = 0;
    private String pendingSelPrefix = null;   // 上次选中的分段
    private java.util.List<TimelineView.Seg> tlLastSegs = new java.util.ArrayList<>();

    private long lastDateLabelMs = 0;

    private void updateDateLabel() {
        if (tl == null || tlDate == null) return;
        long nowMs = System.currentTimeMillis();
        if (nowMs - lastDateLabelMs < 80) return;   // 拖动时每帧都会回调，节流一下
        lastDateLabelMs = nowMs;
        if (tlCompact) {
            // 紧凑模式：时间轴上的坐标是拼出来的，日期必须按"中心那一段的真实日期"显示
            // 日期要和上面显示的时间是同一段：优先用当前选中的分段
            long real = (tlSel != null)
                    ? (tlSel.realStartMs > 0 ? tlSel.realStartMs : tlSel.startMs)
                    : tl.realTimeAtCenter();
            java.text.SimpleDateFormat md2 =
                    new java.text.SimpleDateFormat("M月d日", java.util.Locale.CHINA);
            java.util.Calendar t2 = java.util.Calendar.getInstance();
            t2.set(java.util.Calendar.HOUR_OF_DAY, 0);
            t2.set(java.util.Calendar.MINUTE, 0);
            t2.set(java.util.Calendar.SECOND, 0);
            t2.set(java.util.Calendar.MILLISECOND, 0);
            String label;
            if (real <= 0) label = md2.format(new java.util.Date(tlRangeStart));
            else label = md2.format(new java.util.Date(real));
            tlDate.setText(label + "  ·  已隐藏空白");
            return;
        }
        long a = tl.visibleStart(), b = tl.visibleEnd();
        java.text.SimpleDateFormat md = new java.text.SimpleDateFormat("M月d日", java.util.Locale.CHINA);
        long span = b - a;
        java.util.Calendar now = java.util.Calendar.getInstance();
        now.set(java.util.Calendar.HOUR_OF_DAY, 0);
        now.set(java.util.Calendar.MINUTE, 0);
        now.set(java.util.Calendar.SECOND, 0);
        now.set(java.util.Calendar.MILLISECOND, 0);
        long tol = 90L * 60 * 1000;
        boolean today = a >= now.getTimeInMillis() - tol && b <= now.getTimeInMillis() + 24L * 3600 * 1000 + tol;
        String suffix = tlCompact ? "  ·  已隐藏空白" : "";
        if (span > 30L * 3600 * 1000) tlDate.setText(md.format(new java.util.Date(a)) + " – " + md.format(new java.util.Date(b)) + suffix);
        else tlDate.setText(md.format(new java.util.Date(a)) + suffix);
    }

    private void shiftDay(int days) {
        if (tlRangeStart < 0) initRangeToday();
        long span = tlRangeEnd - tlRangeStart;
        tlRangeStart += days * 24L * 3600 * 1000;
        tlRangeEnd = tlRangeStart + span;
        loadTimeline();
    }

    private void initRangeToday() {
        java.util.Calendar c = java.util.Calendar.getInstance();
        c.set(java.util.Calendar.HOUR_OF_DAY, 0);
        c.set(java.util.Calendar.MINUTE, 0);
        c.set(java.util.Calendar.SECOND, 0);
        c.set(java.util.Calendar.MILLISECOND, 0);
        tlRangeStart = c.getTimeInMillis();
        tlRangeEnd = tlRangeStart + 24L * 3600 * 1000;
        tlDayStart = tlRangeStart;
    }

    /** 记住时间轴的日期范围 / 缩放 / 滚动位置，下次打开恢复 */
    private void saveTimelineState() {
        if (tl == null || tlRangeStart <= 0) return;
        getSharedPreferences("tl_state", MODE_PRIVATE).edit()
                .putLong("rangeStart", tlRangeStart)
                .putLong("rangeEnd", tlRangeEnd)
                .putBoolean("compact", tlCompact)
                .putFloat("scrollX", tl.getViewportScrollX())
                .putFloat("msPerPx", tl.getMsPerPx())
                .putString("selPrefix", tlSel == null ? null : tlSel.prefix)
                .apply();
    }

    private void loadTimeline() {
        if (tlRangeStart < 0) initRangeToday();
        final long rStart = tlRangeStart, rEnd = tlRangeEnd;
        updateRangeLabel(rStart, rEnd);
        android.view.View nextDay = findViewById(R.id.tlNextDay);
        if (nextDay != null) nextDay.setAlpha(1f);

        new Thread(() -> {
            java.util.List<Remote.Seg> all = Remote.list(this);
            java.text.SimpleDateFormat f = new java.text.SimpleDateFormat("yyyyMMdd_HHmmss", java.util.Locale.US);
            java.util.List<TimelineView.Seg> out = new java.util.ArrayList<>();
            // 多加载前几天：放大缩小/左右滑动时要能看到更早的日期，不能只局限在选中范围
            final long loadStart = rStart - 6L * 24 * 3600 * 1000;
            final long loadEnd = rEnd + 24L * 3600 * 1000;
            for (Remote.Seg rs : all) {
                try {
                    long t = f.parse(rs.prefix).getTime();
                    if (t < loadStart || t >= loadEnd) continue;
                    if (rs.bytes <= 0) continue;    // 只过滤 0 字节幽灵段（几秒的短分段是事故现场，要保留）
                    TimelineView.Seg ts = new TimelineView.Seg();
                    ts.startMs = t;
                    ts.durMs = rs.durMs > 0 ? rs.durMs : 60000;
                    ts.emergency = "emergency".equals(rs.kind);
                    ts.prefix = rs.prefix;
                    out.add(ts);
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            }
            out.sort((a, b) -> Long.compare(a.startMs, b.startMs));
            java.util.Map<String, Remote.Seg> byPrefix = new java.util.HashMap<>();
            for (Remote.Seg rs : all) byPrefix.put(rs.prefix, rs);
            runOnUiThread(() -> {
                if (tlRangeStart != rStart || tlRangeEnd != rEnd) return;   // 期间改了日期
                tlRemoteByPrefix.clear();
                tlRemoteByPrefix.putAll(byPrefix);
                tlLastSegs = out;
                applySegsToTimeline(rStart, rEnd);
                tl.postDelayed(this::prefetchTimelineThumbs, 120);
                tlSel = null;
                TimelineView.Seg toShow = null;
                String restoredPrefix = null;
                if (pendingSelPrefix != null) {
                    for (TimelineView.Seg s3 : out) {
                        if (pendingSelPrefix.equals(s3.prefix)) { toShow = s3; break; }
                    }
                    if (toShow != null) restoredPrefix = pendingSelPrefix;
                    pendingSelPrefix = null;
                }
                if (toShow == null && !out.isEmpty()) toShow = out.get(out.size() - 1);
                if (toShow != null) tlShow(toShow);
                else {
                    tlTime.setText("--:--:--");
                    tlSub.setText("这段时间没有录像");
                    for (ImageView iv : tlThumbs) iv.setImageBitmap(null);
                }
                // 恢复到上次选中的分段：把那一格滚回游标下。
                // 不然会「标题/四路预览显示旧分段，游标却在最右边最新处」，重启后看着像时间错乱。
                final String wantSel = restoredPrefix;
                if (wantSel != null) {
                    tl.postDelayed(() -> {
                        if (tl != null) tl.focusSegment(wantSel);
                    }, 150);
                }
            });
        }, "home-timeline").start();
    }

    /** 把（可能紧凑化的）分段塞给 TimelineView */
    private void applySegsToTimeline(long rStart, long rEnd) {
        // 时间轴画第一帧时 tlRemoteByPrefix 可能还没填好（紧急段抓帧要查它），
        // 那时 provider 会跳过；这里隔一会儿主动重画两次，让缺失的格子补上
        if (tl != null) {
            tl.postInvalidateDelayed(400);
            tl.postInvalidateDelayed(1200);
            tl.postInvalidateDelayed(3000);
        }
        long viewStart = rStart;
        long span;
        if (tlCompact && !tlLastSegs.isEmpty()) {
            // 隐藏空白：把所有已加载的录像（往前 6 天 + 选中范围）按顺序首尾相接排，
            // 真实时间放 realStartMs 用于显示。这样紧凑模式下也能一路往前滑，
            // 不会被锁死在"选中日期"里。
            java.util.List<TimelineView.Seg> packed = new java.util.ArrayList<>();
            long cursor = Math.min(rStart, tlLastSegs.get(0).startMs);
            viewStart = cursor;
            for (TimelineView.Seg src : tlLastSegs) {
                TimelineView.Seg c = new TimelineView.Seg();
                c.startMs = cursor;
                c.durMs = Math.max(1000, src.durMs);
                c.emergency = src.emergency;
                c.prefix = src.prefix;
                c.recording = src.recording;
                c.realStartMs = src.startMs;
                packed.add(c);
                cursor += c.durMs;
            }
            span = Math.max(3600_000L, cursor - viewStart);
            tl.setCompact(true);
            tlShown = packed;
            tl.setWindow(viewStart, span, packed);
            final long vs = viewStart;
            tl.postDelayed(() -> {
                tl.fitRange(vs, vs + span);
                updateRangeLabel(rStart, rEnd);
            }, 60);
        } else {
            tl.setCompact(false);
            // 只显示当前选中范围（今天/所选日期）；前后几天仍保留在 tlLastSegs 里，
            // 但不要塞进同一个视口，否则点“今天”后看起来仍然缩小成多日。
            java.util.List<TimelineView.Seg> display = new java.util.ArrayList<>();
            for (TimelineView.Seg seg : tlLastSegs) {
                if (seg.startMs >= rStart && seg.startMs < rEnd) display.add(seg);
            }
            if (display.isEmpty()) display.addAll(tlLastSegs);
            tlShown = display;
            tl.setWindow(rStart, rEnd - rStart, display);
            tl.postDelayed(() -> {
                if (pendingKeepMsPerPx > 0) {
                    final float keep = pendingKeepMsPerPx;
                    pendingKeepMsPerPx = -1;
                    Runnable restore = () -> {
                        if (tl == null) return;
                        tl.setMsPerPx(keep);        // 保留点“今天”前的格宽
                        tl.scrollToNow();           // 最右侧是最新录像
                    };
                    restore.run();
                    // 防某些延迟布局/回调再次改格宽：多点恢复
                    tl.postDelayed(restore, 350);
                    tl.postDelayed(restore, 800);
                } else if (pendingScrollX >= 0 && pendingMsPerPx > 0) {
                    tl.setViewport(pendingScrollX, pendingMsPerPx);   // 恢复上次的缩放/位置
                    pendingScrollX = -1;
                    pendingMsPerPx = -1;
                } else {
                    float userW = getSharedPreferences("ui", MODE_PRIVATE)
                            .getFloat("tl_user_cell_w", -1);
                    if (userW >= dp(24)) {
                        tl.setMsPerPx(userW);       // 用户调过的固定格宽
                    } else {
                        tl.setMsPerPx(dp(72));      // 默认正常格宽，不压成细线
                    }
                    tl.scrollToNow();               // 最右侧最新录像
                }
                updateRangeLabel(rStart, rEnd);
                updateDateLabel();
            }, 60);
        }
    }

    private void updateRangeLabel(long rStart, long rEnd) {
        if (tlDate == null) return;
        if (rEnd < rStart) { long tw = rStart; rStart = rEnd; rEnd = tw; }   // 防呆：区间反了会显示成"5月11日 – 5月10日" 
        java.text.SimpleDateFormat md = new java.text.SimpleDateFormat("M月d日", java.util.Locale.CHINA);
        java.util.Calendar today = java.util.Calendar.getInstance();
        today.set(java.util.Calendar.HOUR_OF_DAY, 0);
        today.set(java.util.Calendar.MINUTE, 0);
        today.set(java.util.Calendar.SECOND, 0);
        today.set(java.util.Calendar.MILLISECOND, 0);
        long t0 = today.getTimeInMillis();
        boolean oneDay = (rEnd - rStart) <= 24L * 3600 * 1000 + 60000;
        String text;
        if (oneDay) text = md.format(new java.util.Date(rStart));
        else text = md.format(new java.util.Date(rStart)) + " – " + md.format(new java.util.Date(rEnd - 1));
        tlDate.setText(text + (tlCompact ? "  ·  已隐藏空白" : ""));
    }

    /** 日期选择：单个日期或一段日期 */
    /** 点日期：直接弹日历，可选单日或区间 */
    private void showDatePickDialog() {
        if (tlRangeStart < 0) initRangeToday();
        new DateRangeDialog(this, tlRangeStart, tlRangeEnd, (a, b) -> {
            if (b - a < 24L * 3600 * 1000) b = a + 24L * 3600 * 1000;
            tlRangeStart = a;
            tlRangeEnd = b;
            tlCompact = false;
            pendingScrollX = -1;
            pendingMsPerPx = -1;
            loadTimeline();
        }).show();
    }

    private interface OnDatePicked { void onPicked(long midnightMs); }

    private void pickOneDate(long initialMs, OnDatePicked cb) {
        java.util.Calendar c = java.util.Calendar.getInstance();
        c.setTimeInMillis(initialMs);
        new android.app.DatePickerDialog(this, (view, y, m, d) -> {
            java.util.Calendar t = java.util.Calendar.getInstance();
            t.set(y, m, d, 0, 0, 0);
            t.set(java.util.Calendar.MILLISECOND, 0);
            cb.onPicked(t.getTimeInMillis());
        }, c.get(java.util.Calendar.YEAR), c.get(java.util.Calendar.MONTH),
                c.get(java.util.Calendar.DAY_OF_MONTH)).show();
    }

    /** 区间选择完成：弹出 [导入手机] [删除] */
    private void showSelectionDialog(java.util.List<TimelineView.Seg> list) {
        if (list.isEmpty()) return;
        int n = list.size();
        long durMs = 0;
        for (TimelineView.Seg s : list) durMs += Math.max(1000, s.durMs);
        String title = "已选 " + n + " 段 · " + (durMs / 60000) + " 分 " + (durMs / 1000 % 60) + " 秒";
        android.app.AlertDialog.Builder b = new android.app.AlertDialog.Builder(this)
                .setTitle(title)
                .setPositiveButton("导入手机", (d, w) -> exportToPhone(list))
                .setNegativeButton("删除", (d, w) -> confirmDeleteRange(list));
        if (n > 5) b.setMessage("导出最多 5 段，当前 " + n + " 段只能删除");
        android.app.AlertDialog dlg = b.create();
        dlg.setOnShowListener(x -> {
            if (n > 5) dlg.getButton(android.app.AlertDialog.BUTTON_POSITIVE).setEnabled(false);
        });
        dlg.show();
    }

    /** 导出弹窗里的控件（进度态和二维码态共用一个弹窗） */
    private static final class ExportUi {
        View box;
        TextView title, sub, pct, hint, url;
        ProgressBar pb;
        ImageView qr;
        Button hotspot;
        android.app.AlertDialog dlg;
    }

    private ExportUi inflateExportUi() {
        ExportUi u = new ExportUi();
        u.box = getLayoutInflater().inflate(R.layout.export_dialog, null);
        u.title = u.box.findViewById(R.id.ed_title);
        u.sub = u.box.findViewById(R.id.ed_sub);
        u.pb = u.box.findViewById(R.id.ed_progress);
        u.pct = u.box.findViewById(R.id.ed_pct);
        u.qr = u.box.findViewById(R.id.ed_qr);
        u.hint = u.box.findViewById(R.id.ed_hint);
        u.url = u.box.findViewById(R.id.ed_url);
        u.hotspot = u.box.findViewById(R.id.ed_hotspot);
        return u;
    }

    /** 弹窗（进度或二维码都能用）；已存在就复用 */
    private android.app.AlertDialog showExportDialog(ExportUi u) {
        if (u.dlg != null && u.dlg.isShowing()) return u.dlg;
        u.dlg = new android.app.AlertDialog.Builder(this)
                .setView(u.box)
                .setNegativeButton("关闭", null)
                .setNeutralButton("导出记录", (d, w) -> openExportHistory())
                .create();
        u.dlg.setOnShowListener(d -> {
            android.view.Window w = u.dlg.getWindow();
            if (w != null) {
                w.setLayout(dp(580), ViewGroup.LayoutParams.WRAP_CONTENT);
                w.setGravity(android.view.Gravity.CENTER);
            }
        });
        u.dlg.setOnDismissListener(d -> updateExportChip());
        u.dlg.show();
        return u.dlg;
    }

    /**
     * 导入手机：daemon 把选中的多段四路合成一个 2×2 的 MP4，
     * 完成后弹二维码，手机扫码即可下载进相册。
     *
     * 两个体验点：
     *  - 车机热点没开就**自动开**（导出地址是热点里车机的 IP，不开手机连不上）；
     *  - 合成期间 daemon 会临时让出硬件编解码器（录像暂停），完成后自动恢复。
     */
    private void exportToPhone(java.util.List<TimelineView.Seg> list) {
        if (list == null || list.isEmpty()) return;
        if (list.size() > 5) {
            Toast.makeText(this, "导出最多 5 段（当前 " + list.size() + " 段）",
                    Toast.LENGTH_LONG).show();
            return;
        }
        final java.util.List<TimelineView.Seg> segs = new java.util.ArrayList<>(list);
        segs.sort((a, b) -> Long.compare(a.startMs, b.startMs));
        StringBuilder sb = new StringBuilder();
        long durMs = 0;
        for (TimelineView.Seg s : segs) {
            if (sb.length() > 0) sb.append(',');
            sb.append(s.prefix);
            durMs += Math.max(1000, s.durMs);
        }
        final String prefixes = sb.toString();
        final long fdurMs = durMs;

        final ExportUi u = inflateExportUi();
        String secs = (fdurMs / 60000) + " 分 " + (fdurMs / 1000 % 60) + " 秒";
        u.title.setText("正在生成 " + segs.size() + " 段四路合一视频");
        u.sub.setText(secs + " · 1920×1080\n合成期间会暂停录像，完成后自动恢复");
        u.url.setVisibility(View.VISIBLE);
        u.url.setText("准备中…");
        showExportDialog(u);

        final java.util.concurrent.atomic.AtomicBoolean tetherOk =
                new java.util.concurrent.atomic.AtomicBoolean(false);
        new Thread(() -> {
            // 热点和合成并行：热点几秒就好，合成要几十秒，互不耽误
            Thread hs = new Thread(() -> tetherOk.set(ensureHotspot(u)), "export-hotspot");
            hs.start();
            Remote.ExportJob job = Remote.exportStart(MainActivity.this, prefixes);
            if (job == null) {
                final String err = Remote.lastError;
                runOnUiThread(() -> exportFailed(u, err));
                return;
            }

            int lastShown = -1;
            int networkFails = 0;
            long t0 = System.currentTimeMillis();
            while (true) {
                try {
                    Thread.sleep(1000);
                } catch (InterruptedException ignored) {
                }
                Remote.ExportJob st = Remote.exportStatus(MainActivity.this, job.id);
                if (st == null) {
                    // 偶发超时不算失败：合成要几十秒，HTTP 抖动很正常
                    if (++networkFails > 20) {
                        runOnUiThread(() -> exportFailed(u,
                                "录制进程暂时没响应，请稍后"));
                        return;
                    }
                    continue;
                }
                networkFails = 0;
                final int p = st.progress;
                final long el = (System.currentTimeMillis() - t0) / 1000;
                if (p != lastShown) {
                    lastShown = p;
                    runOnUiThread(() -> {
                        u.pb.setProgress(p);
                        u.pct.setText(p + "%");
                        u.url.setText("已用 " + el + " 秒");
                    });
                }
                if (st.done()) {
                    ExportHistory.Item it = new ExportHistory.Item();
                    it.id = job.id;
                    it.name = st.name;
                    it.prefixes = prefixes;
                    it.durSec = st.durSec;
                    it.bytes = st.bytes;
                    it.atMs = System.currentTimeMillis();
                    ExportHistory.add(MainActivity.this, it);
                    runOnUiThread(() -> updateExportChip());
                    try {
                        hs.join(15000);       // 等热点把地址拿到（最多再等 15 秒）
                    } catch (InterruptedException ignored) {
                    }
                    applyQrState(u, st, tetherOk.get());
                    return;
                }
                if (st.failed()) {
                    final String err = st.error.isEmpty() ? "合成失败" : st.error;
                    runOnUiThread(() -> exportFailed(u, err));
                    return;
                }
            }
        }, "export-mp4").start();
    }

    /**
     * 保证车机热点是开的。已经开着就立刻返回；没开就自动开，最多等 20 秒拿到车机 IP。
     * 返回 true 表示热点可用（手机能连）。
     */
    private boolean ensureHotspot(ExportUi u) {
        try {
            if (PlatformKit.isTetheringOn(this)) return true;
            runOnUiThread(() -> {
                if (u != null && u.url != null) u.url.setText("正在自动开启车机热点…");
            });
            PlatformKit.setTethering(this, true);
            for (int i = 0; i < 10; i++) {
                try {
                    Thread.sleep(2000);
                } catch (InterruptedException ignored) {
                }
                if (PlatformKit.isTetheringOn(this)) {
                    // 热点起来了，再等车机拿到地址（lanIp() 要有值，二维码才对）
                    for (int j = 0; j < 6; j++) {
                        String st = Remote.statusText(this);
                        if (st != null) {
                            for (String line : st.split("\n")) {
                                if (line.startsWith("ip=") && line.length() > 4) return true;
                            }
                        }
                        try {
                            Thread.sleep(1500);
                        } catch (InterruptedException ignored) {
                        }
                    }
                    return true;
                }
            }
            Log.w(TAG, "export: hotspot did not come up in time");
            return false;
        } catch (Exception e) {
            Log.w(TAG, "ensureHotspot failed: " + e);
            return false;
        }
    }

    private void exportFailed(ExportUi u, String err) {
        if (u.dlg == null || !u.dlg.isShowing()) {
            Toast.makeText(this, err, Toast.LENGTH_LONG).show();
            updateExportChip();
            return;
        }
        u.title.setText("生成失败");
        u.sub.setText(err);
        u.pb.setVisibility(View.GONE);
        u.pct.setVisibility(View.GONE);
        updateExportChip();
    }

    /**
     * 合成完成（或从历史记录里重新打开）：把下载地址画成二维码。
     * 热点没就绪时按钮变成「开启车机热点」，点一下就能拿到可扫的地址。
     */
    private void applyQrState(ExportUi u, Remote.ExportJob st, boolean tetherOkIn) {
        final String url = st.url == null ? "" : st.url;
        final boolean urlOk = url.startsWith("http://") && !url.startsWith("http://:");
        final boolean needHotspot = !urlOk || !tetherOkIn;
        new Thread(() -> {
            final boolean tetherNow = PlatformKit.isTetheringOn(MainActivity.this);   // 别在 UI 线程发 HTTP
            byte[] png = null;
            if (urlOk) {
                for (int i = 0; i < 3 && png == null; i++) {
                    png = Remote.qrPng(MainActivity.this, url);
                    if (png == null) {
                        try {
                            Thread.sleep(400);
                        } catch (InterruptedException ignored) {
                        }
                    }
                }
            }
            final byte[] fpng = png;
            runOnUiThread(() -> {
                if (u.dlg == null || !u.dlg.isShowing()) {
                    if (urlOk) Toast.makeText(this, "二维码在「导出记录」里", Toast.LENGTH_SHORT).show();
                    return;
                }
                u.title.setText("手机扫码，直接存进相册");
                u.sub.setText((st.name.isEmpty() ? "dashcam.mp4" : st.name)
                        + " · " + st.durSec + " 秒 · " + (st.bytes / 1048576) + " MB");
                u.pb.setVisibility(View.GONE);
                u.pct.setVisibility(View.GONE);
                Bitmap bmp = null;
                if (fpng != null) {
                    bmp = android.graphics.BitmapFactory.decodeByteArray(fpng, 0, fpng.length);
                }
                u.qr.setImageBitmap(bmp);
                u.qr.setVisibility(bmp != null ? View.VISIBLE : View.GONE);
                u.hint.setVisibility(View.VISIBLE);
                if (bmp != null) {
                    u.hint.setText("手机连车机热点，用相机或浏览器扫一扫\n下载完成后在相册里播放");
                } else if (!urlOk) {
                    u.hint.setText("车机还没有热点地址。\n先开热点，手机连上后再扫码：");
                } else {
                    u.hint.setText("二维码没生成出来，可在手机浏览器打开下面的地址");
                }
                u.hotspot.setVisibility(needHotspot ? View.VISIBLE : View.GONE);
                u.hotspot.setEnabled(true);
                u.hotspot.setText(tetherNow ? "重新获取地址" : "开启车机热点");
                u.hotspot.setOnClickListener(v -> {
                    v.setEnabled(false);
                    ((Button) v).setText("正在开启…");
                    new Thread(() -> {
                        ensureHotspot(null);
                        Remote.ExportJob fresh = Remote.exportStatus(MainActivity.this, st.id);
                        runOnUiThread(() -> {
                            if (fresh != null) applyQrState(u, fresh, PlatformKit.isTetheringOn(this));
                            else v.setEnabled(true);
                        });
                    }, "export-hotspot").start();
                });
                u.url.setVisibility(View.VISIBLE);
                u.url.setText(urlOk ? url : "（热点没就绪，暂时没有下载地址）");
            });
        }, "export-qr").start();
    }

    // ==================== 导出记录（关掉弹窗后还能找回二维码） ====================

    private void updateExportChip() {
        View chip = findViewById(R.id.exportChip);
        TextView txt = findViewById(R.id.exportChipText);
        if (chip == null || txt == null) return;
        ExportHistory.Item it = ExportHistory.latest(this);
        if (it == null || System.currentTimeMillis() - it.atMs > 60 * 60 * 1000L) {
            chip.setVisibility(View.GONE);
            return;
        }
        long min = (it.remainMs() + 59999) / 60000;
        txt.setText(it.valid()
                ? "最近导出 · " + min + " 分钟内可扫码 ›"
                : "最近导出 · 已过期（可重新导出）›");
        chip.setVisibility(View.VISIBLE);
        chip.setOnClickListener(v -> openExportHistory());
    }

    /** 导出记录：有效的直接重新出二维码，过期的可以按原分段重导 */
    private void openExportHistory() {
        java.util.List<ExportHistory.Item> items = ExportHistory.list(this);
        if (items.isEmpty()) {
            Toast.makeText(this, "还没有导出过视频", Toast.LENGTH_SHORT).show();
            return;
        }
        int pad = dp(18);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(pad, dp(8), pad, dp(4));
        android.widget.ScrollView sv = new android.widget.ScrollView(this);
        sv.addView(box);

        java.text.SimpleDateFormat fmt = new java.text.SimpleDateFormat("MM-dd HH:mm:ss", Locale.US);
        for (ExportHistory.Item it : items) {
            boolean valid = it.valid();
            TextView row = new TextView(this);
            String head = (it.name.isEmpty() ? "dashcam.mp4" : it.name);
            String info = fmt.format(new java.util.Date(it.atMs))
                    + " · " + it.durSec + " 秒 · " + (it.bytes / 1048576) + " MB · "
                    + (valid ? ("还剩 " + ((it.remainMs() + 59999) / 60000) + " 分钟")
                             : "已过期");
            row.setText(head + "\n" + info);
            row.setTextSize(14);
            row.setTextColor(valid ? 0xFF0A84FF : 0xFF8A8F98);
            row.setLineSpacing(dp(3), 1f);
            row.setPadding(dp(6), dp(12), dp(6), dp(12));
            row.setBackgroundResource(R.drawable.bg_card_soft);
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.bottomMargin = dp(8);
            row.setLayoutParams(lp);
            row.setOnClickListener(v -> {
                if (it.valid()) reopenExportQr(it);
                else askReexport(it);
            });
            box.addView(row);
        }

        android.app.AlertDialog.Builder b = new android.app.AlertDialog.Builder(this)
                .setTitle("导出记录")
                .setView(sv)
                .setNegativeButton("关闭", null)
                .setNeutralButton("清空", (d, w) -> {
                    ExportHistory.clear(this);
                    updateExportChip();
                });
        android.app.AlertDialog dlg = b.create();
        dlg.setOnShowListener(d -> {
            android.view.Window w = dlg.getWindow();
            if (w != null) {
                w.setLayout(dp(620), ViewGroup.LayoutParams.WRAP_CONTENT);
                w.setGravity(android.view.Gravity.CENTER);
            }
        });
        dlg.show();
    }

    /** 打开一条历史记录：向 daemon 要最新地址（IP 可能变了），再出二维码 */
    private void reopenExportQr(ExportHistory.Item it) {
        new Thread(() -> {
            Remote.ExportJob st = Remote.exportStatus(MainActivity.this, it.id);
            if (st == null || st.id.isEmpty()) {
                runOnUiThread(() -> askReexport(it));
                return;
            }
            final boolean tetherOk = ensureHotspot(null);
            final Remote.ExportJob fst = st;
            runOnUiThread(() -> {
                ExportUi u = inflateExportUi();
                showExportDialog(u);
                applyQrState(u, fst, tetherOk);
            });
        }, "export-history-open").start();
    }

    private void askReexport(ExportHistory.Item it) {
        if (it.prefixes.isEmpty()) {
            Toast.makeText(this, "这条记录已过期，原始分段也没记录", Toast.LENGTH_LONG).show();
            return;
        }
        new android.app.AlertDialog.Builder(this)
                .setTitle("视频已过期")
                .setMessage("daemon 里只留 10 分钟。\n用原来选的 " + it.prefixes.split(",").length
                        + " 段重新导出一次？")
                .setPositiveButton("重新导出", (d, w) -> {
                    java.util.List<TimelineView.Seg> segs = new java.util.ArrayList<>();
                    for (String pre : it.prefixes.split(",")) {
                        String v = pre.trim();
                        if (v.isEmpty()) continue;
                        TimelineView.Seg s = new TimelineView.Seg();
                        s.prefix = v;
                        s.durMs = 60_000;
                        segs.add(s);
                    }
                    if (segs.isEmpty()) return;
                    ExportHistory.remove(this, it.id);
                    updateExportChip();
                    exportToPhone(segs);
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void confirmDeleteRange(java.util.List<TimelineView.Seg> list) {
        new android.app.AlertDialog.Builder(this)
                .setTitle("删除 " + list.size() + " 段？")
                .setMessage("删除后不可恢复")
                .setPositiveButton("删除", (d, w) -> {
                    new Thread(() -> {
                        for (TimelineView.Seg s : list) {
                            Remote.delete(this, s.emergency ? "emergency" : "normal", s.prefix);
                        }
                        runOnUiThread(() -> {
                            android.widget.Toast.makeText(this, "已删除 " + list.size() + " 段",
                                    android.widget.Toast.LENGTH_SHORT).show();
                            loadTimeline();
                        });
                    }, "delete-range").start();
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void tlShow(TimelineView.Seg seg) {
        if (seg == tlSel) return;
        tlSel = seg;
        long shown = seg.realStartMs > 0 ? seg.realStartMs : seg.startMs;   // 紧凑模式下是拼出来的虚拟时间
        tlTime.setText(new java.text.SimpleDateFormat("HH:mm:ss", java.util.Locale.US)
                .format(new java.util.Date(shown)));
        tlSub.setText((seg.emergency ? "紧急 · " : "") + (seg.durMs / 1000) + " 秒 · 4 路");
        for (int i = 0; i < 4; i++) {
            String key = TL_CH[i] + ":" + seg.prefix;
            android.graphics.Bitmap hi = tlHiCache.get(key);
            android.graphics.Bitmap bmp = (hi != null) ? hi : tlLoader.cached(key);
            // 没有缓存时**保持上一张**，不要 setImageBitmap(null) ——
            // 前视在时间轴预取里通常有缓存，左右后没有，清空就会出现"三路闪烁"（2026-11-21 实车反馈）。
            if (bmp != null) {
                tlThumbs[i].setImageBitmap(bmp);
                if (i == 0) updateGlass(bmp);   // 前视画面当磨砂玻璃的底
            }
            loadThumb(seg, i);
            loadHiFrame(seg, i);
        }
    }

    /** 预取可视区缩略图：先 64px 低清占位，再全图覆盖（最多 16 段/次，避免风暴） */
    private void prefetchTimelineThumbs() {
        if (tl == null || tlShown.isEmpty()) return;
        long a = tl.visibleStart(), b = tl.visibleEnd();
        int n = 0;
        String base = Remote.base(this);
        for (TimelineView.Seg seg : tlShown) {
            // 注意：visibleStart/End 是**时间轴坐标系**（隐藏空白模式下是压缩后的虚拟时间），
            // 所以这里必须用 seg.startMs 比较；用 realStartMs 在隐藏空白模式下会全部错位、一张都不预取。
            if (seg.startMs > b) break;
            if (seg.startMs + seg.durMs < a) continue;
            String key = "front:" + seg.prefix;
            if (tlLoader.cached(key) != null) continue;
            String url = base + "/thumb1.png?kind=" + (seg.emergency ? "emergency" : "normal")
                    + "&prefix=" + seg.prefix + "&ch=front";
            // 紧急段的缩略图源文件历史上没跟着搬到 DashCam_Emergency（daemon 1.6.88 才修），
            // 这些段的 /thumb1.png 会 404/空响应 —— 直接用 MP4 抓一帧补上。
            if (seg.emergency && !tlLoader.hasDisk(key)) {
                grabEmergencyThumb(seg, key);
                if (++n >= 40) break;
                continue;
            }
            // 磁盘里已经缓存过（上次打开时拉过）就不再要低清占位，直接读本地
            if (!tlLoader.hasDisk(key)) {
                tlLoader.request(key + "#lo", key, url + "&w=64", () -> tl.postInvalidate());
            }
            tlLoader.request(key + "#hi", key, url, () -> tl.postInvalidate());
            if (++n >= 40) break;
        }
    }

    /** 当前盘上真实存在的分段前缀（30 秒缓存）。给 MediaMetadataRetriever 之前必须核对：
     *  这台车机的 mediaserver 收到 404 的 URL 会在 CreateFromURI 里空指针崩掉（已踩两次）。 */
    private java.util.Set<String> freshPrefixes = null;
    private long freshPrefixesAt = 0;

    private synchronized boolean stillOnDisk(String prefix) {
        long now = System.currentTimeMillis();
        if (freshPrefixes == null || now - freshPrefixesAt > 30_000) {
            try {
                java.util.Set<String> set = new java.util.HashSet<>();
                for (Remote.Seg s : Remote.list(this)) set.add(s.prefix);
                freshPrefixes = set;
                freshPrefixesAt = now;
            } catch (Exception e) {
                android.util.Log.w(TAG, "stillOnDisk: " + e);
                if (freshPrefixes == null) return false;
            }
        }
        return freshPrefixes.contains(prefix);
    }

    private android.graphics.Bitmap glassSrc = null;

    /** 磨砂玻璃底图：把前视画面缩到很小再放大回去，天然就是模糊效果 */
    private void updateGlass(android.graphics.Bitmap src) {
        if (src == null || src == glassSrc) return;
        glassSrc = src;
        try {
            // 缩得越小，放大回去越"糊"——磨砂效果更强
            int w = 10, h = Math.max(1, src.getHeight() * 10 / Math.max(1, src.getWidth()));
            android.graphics.Bitmap small =
                    android.graphics.Bitmap.createScaledBitmap(src, w, h, true);
            final android.graphics.Bitmap blur =
                    android.graphics.Bitmap.createScaledBitmap(small, 360, 203, true);
            for (int id : new int[]{R.id.glassLiveBg, R.id.glassPlayBg}) {
                android.widget.ImageView iv = findViewById(id);
                if (iv != null) iv.setImageBitmap(blur);
            }
        } catch (Exception e) {
            android.util.Log.w(TAG, "updateGlass: " + e);
        }
    }

    /** 紧急段没有缩略图源文件：直接从这个分段的 MP4 抓一帧，缩到时间轴尺寸后落盘缓存 */
    private final java.util.Set<String> emergGrabbing =
            java.util.Collections.synchronizedSet(new java.util.HashSet<>());
    private final java.util.concurrent.ExecutorService emergPool =
            java.util.concurrent.Executors.newFixedThreadPool(2);

    private void grabEmergencyThumb(TimelineView.Seg seg, String key) {
        if (!stillOnDisk(seg.prefix)) return;   // 已被清理 → 不能交给 mediaserver，会把它打崩
        Remote.Seg rs = tlRemoteByPrefix.get(seg.prefix);
        if (rs == null) {
            // 列表还没准备好：等一会儿重画，让 provider 再试一次
            if (tl != null) tl.postInvalidateDelayed(600);
            return;
        }
        if (emergGrabbing.contains(seg.prefix)) return;   // 同一段只抓一次
        Remote.FileInfo fi = rs.files.get("front");
        if (fi == null || fi.name == null || fi.name.isEmpty()) return;
        final String url = Remote.base(this) + "/mp4?kind=emergency&name="
                + android.net.Uri.encode(fi.name);
        emergGrabbing.add(seg.prefix);
        // 最多 2 个并发：以前每个格子各起一条线程，一屏十几段同时下 17MB 的 MP4，
        // 反而全都慢/失败，看起来就是"一片黄、点了才有图"（2026-11-22）
        emergPool.execute(() -> {
            android.graphics.Bitmap bmp = null;
            android.media.MediaMetadataRetriever r = new android.media.MediaMetadataRetriever();
            try {
                r.setDataSource(url, new java.util.HashMap<>());
                bmp = r.getFrameAtTime(0, android.media.MediaMetadataRetriever.OPTION_CLOSEST_SYNC);
            } catch (Exception ignored) {
            } finally {
                try { r.release(); } catch (Exception ignored) { }
            }
            if (bmp == null) return;
            int w = 240, h = bmp.getHeight() * 240 / Math.max(1, bmp.getWidth());
            android.graphics.Bitmap small = android.graphics.Bitmap.createScaledBitmap(bmp, w, h, true);
            tlLoader.put(key, small);
            if (tl != null) tl.postInvalidate();
            emergGrabbing.remove(seg.prefix);
        });
    }

    /**
     * 预缓存"当前日期"所有分段的缩略图（落盘）。
     * 走的是同一条 ThumbLoader 通道（先磁盘、再网络、写盘），所以不会重复下载。
     */
    private void prefetchDayThumbs(boolean toast) {
        if (tlLastSegs.isEmpty()) {
            if (toast) Toast.makeText(this, "还没有加载到片段", Toast.LENGTH_SHORT).show();
            return;
        }
        String base = Remote.base(this);
        final int total = tlLastSegs.size();
        final java.util.concurrent.atomic.AtomicInteger done =
                new java.util.concurrent.atomic.AtomicInteger();
        if (toast) {
            Toast.makeText(this, "开始预缓存 " + total + " 段的缩略图…", Toast.LENGTH_SHORT).show();
        }
        for (TimelineView.Seg seg : tlLastSegs) {
            if (!stillOnDisk(seg.prefix)) continue;   // 已被配额清理，跳过
            for (String ch : new String[]{"front", "left", "right", "rear"}) {
                String key = ch + ":" + seg.prefix;
                if (tlLoader.cached(key) != null || tlLoader.hasDisk(key)) continue;
                String url = base + "/thumb1.png?kind=" + (seg.emergency ? "emergency" : "normal")
                        + "&prefix=" + seg.prefix + "&ch=" + ch;
                tlLoader.request(key + "#pc", key, url, () -> {
                    int n = done.incrementAndGet();
                    if (toast && n % 40 == 0) {
                        runOnUiThread(() -> Toast.makeText(this,
                                "已缓存 " + n + " 张…", Toast.LENGTH_SHORT).show());
                    }
                });
            }
        }
        getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putString("thumb_prefetch_day", todayKey()).putLong("thumb_prefetch_at",
                        System.currentTimeMillis()).apply();
        if (toast) {
            tl.postDelayed(() -> Toast.makeText(this, "当天缩略图预缓存完成", Toast.LENGTH_SHORT).show(), 4000);
        }
    }

    /** 首次打开当天的首页时自动预缓存一次；设置页点「预缓存」也会触发 */
    private void maybePrefetchDayThumbs() {
        try {
            android.content.SharedPreferences sp = getSharedPreferences("ui", MODE_PRIVATE);
            boolean manual = sp.getBoolean("thumb_prefetch_request", false);
            String cachedDay = sp.getString("thumb_prefetch_day", "");
            if (!manual && todayKey().equals(cachedDay)) return;
            if (manual) sp.edit().putBoolean("thumb_prefetch_request", false).apply();
            // 等时间轴数据加载完再开始（否则 tlLastSegs 还是空的）
            tl.postDelayed(() -> prefetchDayThumbs(manual), 2500);
        } catch (Exception e) {
            android.util.Log.w(TAG, "maybePrefetchDayThumbs: " + e);
        }
    }

    private String todayKey() {
        return new java.text.SimpleDateFormat("yyyyMMdd", java.util.Locale.US)
                .format(new java.util.Date());
    }

    /** 从该段 MP4 里抓第一帧（1280x800）当高清预览，抓到后缓存；失败就继续用 320x200 缩略图 */
    private void loadHiFrame(TimelineView.Seg seg, int ch) {
        final String key = TL_CH[ch] + ":" + seg.prefix;
        if (tlHiCache.get(key) != null) return;
        if (!stillOnDisk(seg.prefix)) return;   // 同上：404 的 URL 会把 mediaserver 打崩
        Remote.Seg rs = tlRemoteByPrefix.get(seg.prefix);
        if (rs == null) return;
        Remote.FileInfo fi = rs.files.get(TL_CH[ch]);
        if (fi == null) return;
        // 关键：这个车机的 mediaserver 在 DataSourceFactory::CreateFromURI 上有空指针缺陷 ——
        // 传空/非法 URL 会给它 SIGSEGV 把整个 mediaserver 打死（2026-11-21 实车踩到）。
        // 所以这里必须先把 URL 校验干净。
        if (fi.name == null || fi.name.isEmpty()
                || (!fi.name.endsWith(".h264") && !fi.name.endsWith(".mp4"))) {
            android.util.Log.w(TAG, "skip hi-frame: bad name for " + seg.prefix + "/" + TL_CH[ch]);
            return;
        }
        String baseUrl = Remote.base(this);
        if (baseUrl == null || baseUrl.isEmpty()) return;
        final String url = baseUrl + "/mp4?kind="
                + (seg.emergency ? "emergency" : "normal") + "&name="
                + android.net.Uri.encode(fi.name);
        new Thread(() -> {
            android.graphics.Bitmap bmp = null;
            android.media.MediaMetadataRetriever r = new android.media.MediaMetadataRetriever();
            try {
                r.setDataSource(url, new java.util.HashMap<>());
                bmp = r.getFrameAtTime(0, android.media.MediaMetadataRetriever.OPTION_CLOSEST_SYNC);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        } finally {
                try { r.release(); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            }
            if (bmp != null && bmp.getWidth() > 960) {
                // 预览格现在是 360dp 宽，720 宽的原图放大后会糊；提到 960 宽
                int w = 960, h = bmp.getHeight() * 960 / bmp.getWidth();
                bmp = android.graphics.Bitmap.createScaledBitmap(bmp, w, h, true);
            }
            final android.graphics.Bitmap b = bmp;
            if (b == null) return;
            tlHiCache.put(key, b);
            runOnUiThread(() -> {
                if (tlSel == seg) {
                    tlThumbs[ch].setImageBitmap(b);
                    if (ch == 0) updateGlass(b);
                }
            });
        }, "hi-frame").start();
    }

    private void loadThumb(TimelineView.Seg seg, int ch) {
        final String key = TL_CH[ch] + ":" + seg.prefix;
        if (tlLoader.cached(key) != null) return;
        String url = Remote.base(this) + "/thumb1.png?kind="
                + (seg.emergency ? "emergency" : "normal")
                + "&prefix=" + seg.prefix + "&ch=" + TL_CH[ch];
        tlLoader.request(key, url, () -> {
            if (tlHiCache.get(key) != null) return;   // 已经有高清帧，别用低清盖回去
            android.graphics.Bitmap b = tlLoader.cached(key);
            if (b != null && tlSel == seg) {
                tlThumbs[ch].setImageBitmap(b);
                if (ch == 0) updateGlass(b);
            }
            tl.invalidate();
        });
    }

    private void tlPlay(String ch) {
        if (tlSel == null) return;
        showPlayerPage(tlSel.prefix, tlSel.emergency ? "emergency" : "normal", ch);
    }

}
