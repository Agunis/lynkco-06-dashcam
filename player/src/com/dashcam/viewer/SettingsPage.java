package com.dashcam.viewer;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Environment;
import android.app.AlertDialog;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.util.Properties;

/**
 * 录制设置：写 /sdcard/DashCam/settings.conf，daemon 轮询读取并生效。
 */
public class SettingsPage extends android.content.ContextWrapper {
    private final android.app.Activity host;
    private final android.view.View root;
    private final Runnable onClose;
    private static final String TAG = "SettingsPage";

    // App 写自己的配置文件（daemon 创建的是 root 所有，普通应用写不了）
    // 写到 App 私有目录：重装后 UID 变化也不会因为目录属主而写不进去
    static File confFile(android.content.Context ctx) {
        File dir = ctx.getExternalFilesDir(null);
        if (dir == null) dir = new File(Environment.getExternalStorageDirectory(), "DashCam");
        dir.mkdirs();
        return new File(dir, "settings_app.conf");
    }

    private File CONF;

    private static final int[] BITRATES = {1000000, 2000000, 3000000, 4000000, 6000000, 8000000};
    private static final String[] BITRATE_LABELS = {"1 Mbps（省空间）", "2 Mbps", "3 Mbps",
            "4 Mbps", "6 Mbps", "8 Mbps"};
    private static final int[] SEGS = {30, 60, 120, 180};
    private static final String[] SEG_LABELS = {"30 秒", "60 秒", "2 分钟", "3 分钟"};
    /** 紧急录像配额（占总配额的百分比，daemon 里范围 10~80） */
    private static final int[] EMERG_PCT = {10, 20, 30, 40, 50, 60, 70, 80};
    private static final String[] EMERG_LABELS = {"10%", "20%", "30%", "40%", "50%", "60%", "70%", "80%"};
    private static final String[] STORAGE_VALUES = {"internal", "usb"};
    private static final String[] STORAGE_LABELS = {"内置存储", "U 盘（需插好）"};
    private static final int[] BLIND_MIN_MS = {2000, 3000, 4000, 5000};
    private static final String[] BLIND_MIN_LABELS = {"2 秒", "3 秒", "4 秒", "5 秒"};

    private static final float[] IMPACT_G = {0.15f, 0.30f, 0.50f};
    private static final String[] IMPACT_LABELS =
            {"灵敏 0.15g", "标准 0.30g", "迟钝 0.50g"};
    private static final int[] MAXMB = {4000, 8000, 16000, 32000};
    /** 内置存储的档位（U 盘模式下 spinner 被换成「整盘」，得单独记住） */
    private int maxMbInternal = 8000;
    /** 录制进程上报的 U 盘文件系统（fat32/exfat/ntfs/other/空） */
    private volatile String usbFs = "";
    private static final String[] MAX_LABELS = {"4 GB（约 1.4 小时）", "8 GB（约 2.8 小时）",
            "16 GB（约 5.5 小时）", "32 GB（约 11 小时）"};

    private Spinner spBitrate, spSeg, spMax;
    private EditText etParkHours;   // 停车录制时长（小时，0=关闭）
    private CheckBox cbWatermark, cbEvent, cbBlind;
    private CheckBox cbWmSpeed, cbWmGear, cbWmBatt, cbWmFuel, cbWmTemp, cbWmTire;
    private Button btnPause;
    private boolean recPaused = false;
    private String initialSnapshot = "";
    private Spinner spImpact, spStorage, spEmerg, spBlindMin, spRecMode, spBlindSize, spBlindView;
    private Spinner spThumbCache;
    private TextView tvThumbUsage;
    private Spinner spBlindRot;
    private static final int[] BLIND_SIZES = {0, 1, 2, 3};   // 迷你/中杯/大杯/超大杯
    private static final int[] BLIND_ROTS = {0, 90, 180, 270}; // 补盲画面方向
    // 补盲视角：0=原图鱼眼 1=标准 95° 2=广角 115°（daemon 按原厂标定重投影）
    private static final int[] BLIND_VIEWS = {0, 1, 2};
    private static final String[] BLIND_VIEW_LABELS =
            {"原图（鱼眼，不矫正）", "标准 95°", "广角 125°"};
    private android.widget.SeekBar sbBlindPitchL, sbBlindPitchR, sbBlindYawL, sbBlindYawR, sbBlindRollL, sbBlindRollR;
    private TextView tvBlindPitchL, tvBlindPitchR, tvBlindYawL, tvBlindYawR;
    private int lastRecModePos = -1;
    private static final int[] REC_MODES = {0, 1};   // 0自动 1手动（D 挡触发已在 3.7.7 删除）
    private boolean pendingBlindPerm;
    private volatile String lastSavedSnapshot = "";
    private final android.os.Handler ui = new android.os.Handler(android.os.Looper.getMainLooper());

    private final Runnable autoSaveTick = new Runnable() {
        @Override
        public void run() {
            try {
                if (!host.isFinishing() && !initialSnapshot.isEmpty()) {
                    String cur = snapshot();
                    if (!cur.equals(lastSavedSnapshot)) {
                        lastSavedSnapshot = cur;
                        save();   // save() 内部已经有"已保存"的提示
                    }
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            ui.postDelayed(this, 700);
        }
    };
    private TextView botStatus;
    private static final java.util.concurrent.atomic.AtomicBoolean BOT_BUSY =
            new java.util.concurrent.atomic.AtomicBoolean(false);

    /** 修改飞书配置的口令（只存 SHA-256；全角/半角感叹号都接受） */
    private static final String[] BOT_PWD_HASH = {
            "ca8d2eaea413b7253c9c031e29c2ff0adb20dc6ca56093431b8251fa9fbcc5a2",
            "c7db2a1d07f85aacd410307ed08ae5043054fee206a50e35f7ab812c43aa9c72",
    };

    SettingsPage(android.app.Activity host, android.view.View root, Runnable onClose) {
        super(host);
        this.host = host;
        this.root = root;
        this.onClose = onClose;
        if (!Integrity.isValid(host)) {
            Integrity.block(host);
            return;
        }
        Adb.appCtx = host.getApplicationContext();
        new Thread(() -> Adb.ensureKey(host.getApplicationContext())).start();
        CONF = confFile(this);

        spBitrate = root.findViewById(R.id.sp_bitrate);
        spSeg = root.findViewById(R.id.sp_seg);
        etParkHours = root.findViewById(R.id.et_park_hours);
        etParkHours.setText("0");
        spMax = root.findViewById(R.id.sp_max);
        cbWatermark = root.findViewById(R.id.cb_watermark);
        cbEvent = root.findViewById(R.id.cb_event);
        cbBlind = root.findViewById(R.id.cb_blind);
        cbWmSpeed = root.findViewById(R.id.cb_wm_speed);
        cbWmGear = root.findViewById(R.id.cb_wm_gear);
        cbWmBatt = root.findViewById(R.id.cb_wm_batt);
        cbWmFuel = root.findViewById(R.id.cb_wm_fuel);
        cbWmTemp = root.findViewById(R.id.cb_wm_temp);
        cbWmTire = root.findViewById(R.id.cb_wm_tire);
        spImpact = root.findViewById(R.id.sp_impact);
        spStorage = root.findViewById(R.id.sp_storage);
        spEmerg = root.findViewById(R.id.sp_emerg);
        spRecMode = root.findViewById(R.id.sp_recmode);
        spBlindMin = root.findViewById(R.id.sp_blind_min);
        spBlindSize = root.findViewById(R.id.sp_blind_size);
        spBlindRot = root.findViewById(R.id.sp_blind_rot);
        spBlindView = root.findViewById(R.id.sp_blind_view);
        sbBlindPitchL = root.findViewById(R.id.sb_blind_pitch_l);
        sbBlindPitchR = root.findViewById(R.id.sb_blind_pitch_r);
        sbBlindRollL = root.findViewById(R.id.sb_blind_roll_l);
        sbBlindRollR = root.findViewById(R.id.sb_blind_roll_r);
        sbBlindYawL = root.findViewById(R.id.sb_blind_yaw_l);
        sbBlindYawR = root.findViewById(R.id.sb_blind_yaw_r);
        tvBlindPitchL = root.findViewById(R.id.tv_blind_pitch_l);
        tvBlindPitchR = root.findViewById(R.id.tv_blind_pitch_r);
        tvBlindYawL = root.findViewById(R.id.tv_blind_yaw_l);
        tvBlindYawR = root.findViewById(R.id.tv_blind_yaw_r);
        cbBlind.setChecked(BlindSpotService.enabled(this));
        // 勾选变化就启停补盲服务（不再依赖 save()），没权限时顺手要一下
        cbBlind.setOnCheckedChangeListener((v, checked) -> {
            getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("blind", checked).apply();
            BlindSpotService.apply(this);
            if (checked) askOverlayForBlind();
        });
        refreshUsbHint();

        spBitrate.setAdapter(new ArrayAdapter<>(this,
                R.layout.spinner_dropdown_item, BITRATE_LABELS));
        spSeg.setAdapter(new ArrayAdapter<>(this, R.layout.spinner_dropdown_item,
                SEG_LABELS));
        spMax.setAdapter(new ArrayAdapter<>(this, R.layout.spinner_dropdown_item,
                MAX_LABELS));
        spMax.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(android.widget.AdapterView<?> parent, android.view.View view,
                                       int position, long id) {
                // U 盘模式下 adapter 只有一项，别把「整盘」当成 4GB 档写进配置
                if (MAXMB.length == spMax.getAdapter().getCount()) {
                    maxMbInternal = MAXMB[position];
                }
            }

            @Override
            public void onNothingSelected(android.widget.AdapterView<?> parent) {}
        });
        spBlindMin.setAdapter(new ArrayAdapter<>(this,
                R.layout.spinner_dropdown_item, BLIND_MIN_LABELS));
        int bm = getSharedPreferences("ui", MODE_PRIVATE).getInt("blind_min_ms", 3000);
        int bi = 1;
        for (int i = 0; i < BLIND_MIN_MS.length; i++) if (BLIND_MIN_MS[i] == bm) bi = i;
        spBlindMin.setSelection(bi);

        spBlindSize.setAdapter(new ArrayAdapter<>(this,
                R.layout.spinner_dropdown_item,
                new String[]{"迷你杯（480×300）", "中杯（620×388）",
                             "大杯（760×475）", "超大杯（900×562）"}));

        spBlindRot.setAdapter(new ArrayAdapter<>(this,
                R.layout.spinner_dropdown_item,
                new String[]{"0°（默认）", "90°（向左/右转 90）", "180°（倒过来）", "270°（转 270）"}));
        {
            int rot = ((getSharedPreferences("ui", MODE_PRIVATE).getInt("blind_rot", 0) % 360) + 360) % 360;
            int ri = 0;
            for (int i = 0; i < BLIND_ROTS.length; i++) if (BLIND_ROTS[i] == rot) ri = i;
            spBlindRot.setSelection(ri);
        }

        spBlindView.setAdapter(new ArrayAdapter<>(this,
                R.layout.spinner_dropdown_item, BLIND_VIEW_LABELS));
        // SeekBar 0..120 映射到 -60..+60 度；拖一下就更新右侧数值（daemon 几百毫秒内重建 LUT）
        // 左右摄像头是镜像安装的：同样"朝后看"，右边 +40、左边 -40。
        sbBlindPitchL.setMax(120);
        sbBlindPitchR.setMax(120);
        sbBlindYawL.setMax(120);
        sbBlindYawR.setMax(120);
        // 画面倾角：左右分开调（各 -30°~+30°），松手写配置，daemon 重建 LUT
        // 微调项默认隐藏：双击「补盲视角」那一行才展开（防止车友乱拖）
        {
            android.view.View label = root.findViewById(R.id.tv_blind_view_label);
            final android.view.View row = root.findViewById(R.id.row_blind_view);
            final android.view.View group = root.findViewById(R.id.group_blind_tune);
            android.util.Log.i("DashCamSettings", "blind tune bind label=" + (label != null)
                    + " row=" + (row != null) + " group=" + (group != null));
            android.view.View target = (label != null) ? label : row;
            if (target != null && group != null) {
                final long[] lastTap = {0};
                android.view.View.OnClickListener tap = v -> {
                    long now = System.currentTimeMillis();
                    android.util.Log.i("DashCamSettings", "blind label tap dt=" + (now - lastTap[0]));
                    if (now - lastTap[0] < 900) {
                        boolean show = group.getVisibility() != android.view.View.VISIBLE;
                        group.setVisibility(show ? android.view.View.VISIBLE : android.view.View.GONE);
                        Toast.makeText(this, show ? "已显示补盲微调" : "已隐藏补盲微调",
                                Toast.LENGTH_SHORT).show();
                        android.util.Log.i("DashCamSettings", "blind tune visible=" + show);
                        lastTap[0] = 0;
                    } else {
                        lastTap[0] = now;
                    }
                };
                target.setOnClickListener(tap);
                if (label != null && row != null) row.setOnClickListener(tap);
            }
        }
        bindRollSlider(R.id.sb_blind_roll_l, R.id.tv_blind_roll_l, "blind_roll_l");
        bindRollSlider(R.id.sb_blind_roll_r, R.id.tv_blind_roll_r, "blind_roll_r");
        bindSeek(sbBlindPitchL, tvBlindPitchL);
        bindSeek(sbBlindPitchR, tvBlindPitchR);
        bindSeek(sbBlindYawL, tvBlindYawL);
        bindSeek(sbBlindYawR, tvBlindYawR);

        spImpact.setAdapter(new ArrayAdapter<>(this, R.layout.spinner_dropdown_item,
                IMPACT_LABELS));
        String usb = Storage.usbName(this);
        String[] storageLabels = {STORAGE_LABELS[0],
                usb == null ? "U 盘（需插好）" : "U 盘（" + usb + "）"};
        spStorage.setAdapter(new ArrayAdapter<>(this, R.layout.spinner_dropdown_item,
                storageLabels));

        spEmerg.setAdapter(new android.widget.ArrayAdapter<>(this,
                android.R.layout.simple_spinner_dropdown_item, EMERG_LABELS));
        spRecMode.setAdapter(new ArrayAdapter<>(this,
                R.layout.spinner_dropdown_item,
                new String[]{"自动录制（开机即录）", "手动录制（需手动开始）"}));

        spStorage.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(android.widget.AdapterView<?> parent, android.view.View view,
                                       int position, long id) {
                boolean usb = position == 1;
                // 「存储上限」只对内置存储生效；U 盘按整盘容量算（见 dashcamd cleanupStorage）
                if (usb) {
                    spMax.setAdapter(new ArrayAdapter<>(SettingsPage.this,
                            R.layout.spinner_dropdown_item,
                            new String[]{"整盘（按 U 盘容量）"}));
                } else {
                    spMax.setAdapter(new ArrayAdapter<>(SettingsPage.this,
                            R.layout.spinner_dropdown_item, MAX_LABELS));
                    spMax.setSelection(nearest(MAXMB, maxMbInternal));
                }
                spMax.setEnabled(!usb);
                spMax.setAlpha(usb ? 0.4f : 1f);
                // 用户主动选了内置存储：立刻弹一次提醒（等 autoSave 把配置写下去再弹）
                if (!usb && view != null) {
                    ui.postDelayed(() -> StorageWarnOverlay.show(SettingsPage.this), 900);
                }
            }

            @Override
            public void onNothingSelected(android.widget.AdapterView<?> parent) {}
        });

        load();
        bindBotCard();
        // 选完立刻生效：每 700ms 比一次快照，有变化就保存（不用再按返回键）
        lastSavedSnapshot = snapshot();
        ui.postDelayed(autoSaveTick, 700);
        root.findViewById(R.id.btn_reset_settings).setOnClickListener(v -> confirmResetSettings());

        root.findViewById(R.id.reset_overlay).setOnClickListener(v -> {
            getSharedPreferences("ui", MODE_PRIVATE).edit()
                    .putInt("overlay_x", OverlayService.DEFAULT_X)
                    .putInt("overlay_y", OverlayService.DEFAULT_Y).apply();
            Intent svc = new Intent(this, OverlayService.class);
            stopService(svc);
            startForegroundService(svc);
            Toast.makeText(this, "悬浮窗位置已重置", Toast.LENGTH_SHORT).show();
        });

        root.findViewById(R.id.format_usb).setOnClickListener(v -> confirmFormat());

        TextView sysStatus = root.findViewById(R.id.sys_status);
        root.findViewById(R.id.btn_install).setOnClickListener(v -> {
            android.util.Log.i("DashCamInstall", "btn_install clicked");
            new android.app.AlertDialog.Builder(this)
                .setTitle("一键启用")
                .setMessage("将按两步执行：\n"
                        + "1. 先还原原车配置（清掉旧组件与旧服务配置）\n"
                        + "2. 再写入四路记录仪组件\n\n"
                        + "完成后自动生效（引擎和录制进程会就地重启，不用重启车机）。继续吗？")
                .setPositiveButton("启用", (d, w) -> runInstaller(true, sysStatus))
                .setNegativeButton("取消", null)
                .show();
        });
        root.findViewById(R.id.btn_uninstall).setOnClickListener(v -> new android.app.AlertDialog.Builder(this)
                .setTitle("恢复原厂")
                .setMessage("确认恢复原厂？（录像文件会保留）")
                .setPositiveButton("恢复", (d, w) -> runInstaller(false, sysStatus))
                .setNegativeButton("取消", null)
                .show());
        refreshSysStatus(sysStatus);

        root.findViewById(R.id.btn_diag).setOnClickListener(v -> runDiagnostics());

        // 桌面悬浮窗开关：点一下问"是否启用"，确认后授权（如需）并起停服务
        bindOverlaySwitch();
        bindStatusBarSwitch();
        bindAutoTetherSwitch();
        bindThumbCache();
        bindUpdater();
        Button tbox = root.findViewById(R.id.btn_tbox);
        if (tbox != null) {
            tbox.setOnClickListener(v -> new android.app.AlertDialog.Builder(this)
                    .setTitle("ADB 状态查看")
                    .setMessage("进 TBOX 页后快速连续点击「解除功放静音」，再输入密码 BICV2048。\n\n"
                            + "进去可以看到车机的 ADB 开关与授权状态。")
                    .setPositiveButton("打开 TBOX 页", (d, w) -> openTbox())
                    .setNegativeButton("取消", null)
                    .show());
        }
        btnPause = null;   // 暂停按钮移到首页，设置页自动保存
        if (btnPause != null) {
            btnPause.setOnClickListener(v -> toggleRecording());
        }
        // 自动保存：不再需要底部「保存」按钮
        bindNav();
        bindFontScale();
    }

    void onResume() {
        reloadBlindParams();
        if (pendingBlindPerm && android.provider.Settings.canDrawOverlays(this)) {
            pendingBlindPerm = false;
            BlindSpotService.apply(this);
            // 不要 exit：用户可能还在调参数；补盲服务已经起来了
            Toast.makeText(this, "悬浮窗权限已开启，补盲生效", Toast.LENGTH_SHORT).show();
        }
    }

    /**
     * 打开补盲时检查「显示在其他应用上层」权限：
     * 没有就弹窗问一次，优先用自带的 adb 自动授权（不需要用户去系统设置里翻）。
     */
    private void askOverlayForBlind() {
        if (android.provider.Settings.canDrawOverlays(this)) return;
        pendingBlindPerm = true;
        if (host.isFinishing()) return;
        new android.app.AlertDialog.Builder(this)
                .setTitle("开启悬浮窗权限")
                .setMessage("转向补盲要在其它应用上层弹出画面，需要「显示在其他应用上层」权限。\n\n"
                        + "点「自动授权」即可（用 App 自带的 root 通道，不用去系统设置）。")
                .setPositiveButton("自动授权", (d, w) -> new Thread(() -> {
                    boolean ok = PlatformKit.grantOverlay(this);
                    host.runOnUiThread(() -> {
                        if (ok) {
                            pendingBlindPerm = false;
                            getSharedPreferences("ui", MODE_PRIVATE)
                                    .edit().putBoolean("blind", cbBlind.isChecked()).apply();
                            try {
                                startService(new Intent(this, BlindSpotService.class));
                            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                            BlindSpotService.apply(this);
                            Toast.makeText(this, "已授权，补盲已开启", Toast.LENGTH_SHORT).show();
                        } else {
                            jumpOverlaySettings();
                        }
                    });
                }, "grant-overlay").start())
                .setNeutralButton("去系统设置", (d, w) -> jumpOverlaySettings())
                .setNegativeButton("暂不开启", (d, w) -> {
                    pendingBlindPerm = false;
                    cbBlind.setChecked(false);
        cbWmSpeed.setChecked(true);
        cbWmGear.setChecked(false);
        cbWmBatt.setChecked(false);
        cbWmFuel.setChecked(false);
        cbWmTemp.setChecked(false);
        cbWmTire.setChecked(false);
                })
                .show();
    }

    /** 桌面悬浮窗开关：点一下弹"是否启用"，确认后才切换 */
    /** 有移动网络时自动开热点：本地偏好 + 写进配置（daemon 每 30 秒检查一次） */
    private void bindAutoTetherSwitch() {
        android.widget.Switch sw = root.findViewById(R.id.sw_auto_tether);
        if (sw == null) return;
        sw.setChecked(getSharedPreferences("ui", MODE_PRIVATE)
                .getBoolean("auto_tether_on", false));
        sw.setOnCheckedChangeListener((b, on) -> {
            getSharedPreferences("ui", MODE_PRIVATE).edit()
                    .putBoolean("auto_tether_on", on).apply();
            save();
            Toast.makeText(this, on ? "已开启：有移动网络时会自动开车机热点"
                    : "已关闭：需要手动点「开启车机热点」", Toast.LENGTH_LONG).show();
        });
    }

    /** 缩略图缓存：容量选项（MB）+ 清空按钮 + 当前占用 */
    private static final int[] THUMB_MB = {200, 500, 1024, 2048, 4096};

    private void bindThumbCache() {
        spThumbCache = root.findViewById(R.id.sp_thumb_cache);
        tvThumbUsage = root.findViewById(R.id.tv_thumb_usage);
        if (spThumbCache == null) return;
        String[] labels = new String[THUMB_MB.length];
        for (int i = 0; i < THUMB_MB.length; i++) {
            labels[i] = THUMB_MB[i] >= 1024 ? (THUMB_MB[i] / 1024) + " GB" : THUMB_MB[i] + " MB";
        }
        spThumbCache.setAdapter(new android.widget.ArrayAdapter<>(this,
                android.R.layout.simple_spinner_dropdown_item, labels));
        int cur = getSharedPreferences("ui", MODE_PRIVATE).getInt("thumb_cache_mb", 500);
        int idx = 1;
        for (int i = 0; i < THUMB_MB.length; i++) {
            if (THUMB_MB[i] == cur) idx = i;
        }
        spThumbCache.setSelection(idx);
        spThumbCache.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(android.widget.AdapterView<?> p, android.view.View v,
                                       int pos, long id) {
                getSharedPreferences("ui", MODE_PRIVATE).edit()
                        .putInt("thumb_cache_mb", THUMB_MB[pos]).apply();
                refreshThumbUsage();
            }

            @Override public void onNothingSelected(android.widget.AdapterView<?> p) { }
        });

        android.widget.Button pf = root.findViewById(R.id.btn_thumb_prefetch);
        if (pf != null) {
            pf.setOnClickListener(v -> {
                // 让首页下次回前台时把当天所有分段的缩略图缓存一遍
                getSharedPreferences("ui", MODE_PRIVATE).edit()
                        .putBoolean("thumb_prefetch_request", true).apply();
                Toast.makeText(this, "回到首页后会开始预缓存当天缩略图", Toast.LENGTH_LONG).show();
                if (onClose != null) onClose.run();
            });
        }

        android.widget.Button clear = root.findViewById(R.id.btn_thumb_clear);
        if (clear != null) {
            clear.setOnClickListener(v -> {
                int n = ThumbLoader.clearDisk(SettingsPage.this);
                refreshThumbUsage();
                Toast.makeText(this, "已清空缩略图缓存（" + n + " 张）", Toast.LENGTH_SHORT).show();
            });
        }
        refreshThumbUsage();
    }

    /** 从配置重读补盲视角参数并刷新滑杆（补盲窗口拖动会改这些值） */
    private void reloadBlindParams() {
        try {
            java.util.Properties p = new java.util.Properties();
            try (java.io.FileInputStream in = new java.io.FileInputStream(
                    new java.io.File(getExternalFilesDir(null), "settings_app.conf"))) {
                p.load(in);
            }
            int basePitch = Integer.parseInt(p.getProperty("blind_pitch", "6"));
            int pl = Integer.parseInt(p.getProperty("blind_pitch_l", String.valueOf(basePitch)));
            int pr = Integer.parseInt(p.getProperty("blind_pitch_r", String.valueOf(basePitch + 6)));
            int yl = Integer.parseInt(p.getProperty("blind_yaw_l", p.getProperty("blind_yaw", "-34")));
            int yr = Integer.parseInt(p.getProperty("blind_yaw_r", p.getProperty("blind_yaw", "34")));
            sbBlindPitchL.setProgress(clamp60(pl));
            sbBlindPitchR.setProgress(clamp60(pr));
            sbBlindYawL.setProgress(clamp60(yl));
            sbBlindYawR.setProgress(clamp60(yr));
            tvBlindPitchL.setText(pl + "°");
            tvBlindPitchR.setText(pr + "°");
            tvBlindYawL.setText(yl + "°");
            tvBlindYawR.setText(yr + "°");
        } catch (Throwable ignored) {
        }
    }

    private void refreshThumbUsage() {
        if (tvThumbUsage == null) return;
        long used = ThumbLoader.diskUsage(this);
        int mb = getSharedPreferences("ui", MODE_PRIVATE).getInt("thumb_cache_mb", 500);
        tvThumbUsage.setText(String.format(java.util.Locale.US,
                "已用 %.1f MB / 上限 %s", used / 1048576.0,
                mb >= 1024 ? (mb / 1024) + " GB" : mb + " MB"));
    }

    // ---------------- 自动更新（家里 NAS） ----------------

    /** 固定更新地址（群晖 NAS，反向代理 5443） */
    static final String UPDATE_URL =
            "https://www.mytangdou.top:5443/dashcam/version.json";

    private void bindUpdater() {
        android.widget.Button check = root.findViewById(R.id.btn_update_check);
        if (check != null) {
            check.setOnClickListener(v -> {
                final String u = UPDATE_URL;
                Toast.makeText(this, "正在检查更新…", Toast.LENGTH_SHORT).show();
                new Thread(() -> {
                    try {
                        Updater.Info info = Updater.fetch(u);
                        int cur = Updater.currentCode(this);
                        if (info.versionCode <= cur) {
                            String mine = "";
                            try {
                                mine = getPackageManager()
                                        .getPackageInfo(getPackageName(), 0).versionName;
                            } catch (Exception ignored) {
                            }
                            final String mv = mine;
                            host.runOnUiThread(() -> Toast.makeText(this,
                                    "已是最新版本（当前 " + mv + "）",
                                    Toast.LENGTH_SHORT).show());
                            return;
                        }
                        final Updater.Info fi = info;
                        host.runOnUiThread(() -> askInstall(fi));
                    } catch (Exception ex) {
                        final String e2 = ex.toString();
                        host.runOnUiThread(() -> Toast.makeText(this, e2, Toast.LENGTH_LONG).show());
                    }
                }, "update-check").start();
            });
        }
    }

    /** 发现新版本：先问一句，用户点「安装」才下载安装 */
    private void askInstall(Updater.Info info) {
        String cur = "";
        try {
            cur = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (Exception ignored) {
        }
        String msg = "当前版本：" + cur + "\n新版本：" + info.versionName;
        if (info.notes != null && !info.notes.isEmpty()) msg += "\n\n" + info.notes;
        new android.app.AlertDialog.Builder(this)
                .setTitle("发现新版本")
                .setMessage(msg)
                .setPositiveButton("安装", (d, w) -> installAsync(info))
                .setNegativeButton("以后再说", null)
                .show();
    }

    private void installAsync(Updater.Info info) {
        Toast.makeText(this, "正在下载并安装…", Toast.LENGTH_LONG).show();
        new Thread(() -> {
            String err = Updater.install(this, info);
            final String e2 = err;
            host.runOnUiThread(() -> {
                if (e2 != null) {
                    new android.app.AlertDialog.Builder(this)
                            .setTitle("更新失败")
                            .setMessage(e2)
                            .setPositiveButton("知道了", null)
                            .show();
                }
                // 成功时系统会重启 App，这里通常看不到提示
            });
        }, "update-install").start();
    }

    /** 原生状态栏状态项：开关存 ui.status_bar_item，开/关即时发/撤那条通知 */
    private void bindStatusBarSwitch() {
        android.widget.Switch sw = root.findViewById(R.id.sw_status_bar);
        if (sw == null) return;
        final boolean[] suppress = {true};
        sw.setChecked(StatusBarItem.enabled(this));
        suppress[0] = false;
        sw.setOnCheckedChangeListener((btn, checked) -> {
            if (suppress[0]) return;
            StatusBarItem.setEnabled(this, checked);
            if (checked) {
                new Thread(() -> {
                    String st = Remote.statusText(this);
                    if (st != null) {
                        StatusBarItem.forceUpdate(this, StatusBarItem.stateFromStatus(st),
                                "点开可暂停/继续");
                    }
                }, "statusbar-on").start();
                android.widget.Toast.makeText(this,
                        "已开启：重启 SystemUI（或车机）后状态栏出现记录仪图标",
                        android.widget.Toast.LENGTH_LONG).show();
            } else {
                StatusBarItem.clear(this);
                android.widget.Toast.makeText(this, "已关闭状态栏状态项",
                        android.widget.Toast.LENGTH_SHORT).show();
            }
        });
    }

    private void bindOverlaySwitch() {
        android.widget.Switch sw = root.findViewById(R.id.sw_overlay);
        if (sw == null) return;
        final boolean[] suppress = {true};
        sw.setChecked(getSharedPreferences("ui", MODE_PRIVATE).getBoolean("overlay", false));
        suppress[0] = false;
        sw.setOnCheckedChangeListener((btn, checked) -> {
            if (suppress[0]) return;
            new android.app.AlertDialog.Builder(this)
                    .setTitle(checked ? "启用桌面悬浮窗？" : "关闭桌面悬浮窗？")
                    .setMessage(checked
                            ? "桌面上会显示一个录制状态圆点，点一下可把最近 5 段录像标记为保留。\n"
                              + "（需要的「显示在其他应用上层」权限会自动申请）"
                            : "关闭后桌面不再显示录制状态圆点。")
                    .setPositiveButton(checked ? "启用" : "关闭", (d, w) -> {
                        if (checked) enableOverlay(); else disableOverlay();
                    })
                    .setNegativeButton("取消", (d, w) -> {
                        suppress[0] = true;
                        btn.setChecked(!checked);
                        suppress[0] = false;
                    })
                    .show();
        });
    }

    private void enableOverlay() {
        if (android.provider.Settings.canDrawOverlays(this)) {
            startOverlayService();
            return;
        }
        Toast.makeText(this, "正在申请悬浮窗权限…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            boolean ok = PlatformKit.grantOverlay(this);
            host.runOnUiThread(() -> {
                if (ok && android.provider.Settings.canDrawOverlays(this)) {
                    startOverlayService();
                } else {
                    Toast.makeText(this, "自动授权失败，请去系统设置里允许「显示在其他应用上层」",
                            Toast.LENGTH_LONG).show();
                    jumpOverlaySettings();
                }
            });
        }, "grant-overlay").start();
    }

    private void startOverlayService() {
        getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("overlay", true).apply();
        try {
            startForegroundService(new Intent(this, OverlayService.class));
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        Toast.makeText(this, "悬浮窗已开启", Toast.LENGTH_SHORT).show();
    }

    private void disableOverlay() {
        getSharedPreferences("ui", MODE_PRIVATE).edit().putBoolean("overlay", false).apply();
        try {
            stopService(new Intent(this, OverlayService.class));
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        Toast.makeText(this, "悬浮窗已关闭", Toast.LENGTH_SHORT).show();
    }

    private void jumpOverlaySettings() {
        Toast.makeText(this, "请在列表里找到本应用，打开「显示在其他应用上层」",
                Toast.LENGTH_LONG).show();
        try {
            startActivity(new android.content.Intent(
                    android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    android.net.Uri.parse("package:" + getPackageName())));
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
    }

    // ---- 远程访问（飞书机器人） ----

    private void bindBotCard() {
        botStatus = root.findViewById(R.id.bot_status);
        root.findViewById(R.id.btn_bot_config).setOnClickListener(v -> showBotConfigDialog());
        // 手机扫码配置：车机开热点 → 手机扫码 → 网页里填 App ID/Secret（不用在车机上敲键盘）
        root.findViewById(R.id.btn_bot_qr).setOnClickListener(v -> showBotQr());
        root.findViewById(R.id.btn_bot_remove).setOnClickListener(v -> confirmBotRemove());
        root.findViewById(R.id.btn_bot_restart).setOnClickListener(v -> {
            botStatus.setText("重启中…");
            new Thread(() -> {
                String err = Bot.restart(this);
                host.runOnUiThread(() -> {
                    refreshBotStatus();
                    if (err != null) botToast("机器人：" + err);
                });
            }, "bot-restart").start();
        });
        refreshBotStatus();
    }

    /** 把 Bot.status(this) 的「状态\n最后一条日志」拆成两行显示，并按状态上色 */
    private void renderBotStatus(String st) {
        if (botStatus == null) return;
        String[] parts = st.split("\n", 2);
        String state = parts.length > 0 ? parts[0] : "";
        String detail = parts.length > 1 ? parts[1] : "";
        botStatus.setText(state);
        int color;
        if (state.contains("运行中")) {
            color = 0xFF3DDC84;              // 绿：正常
        } else if (state.contains("未配置") || state.contains("未运行")) {
            color = 0xFFF5A623;              // 橙：待处理
        } else if (state.contains("未安装") || state.contains("失败")) {
            color = 0xFF8A94A6;              // 灰：未启用
        } else {
            color = 0xFF9FB0C8;
        }
        botStatus.setTextColor(color);
        TextView logView = root.findViewById(R.id.bot_log);
        if (logView != null) logView.setText(detail);
    }

    /** 飞书配置二维码：/ctl?cmd=boturl → http://<ip>:8765/botcfg?k=… */
    private void showBotQr() {
        Toast.makeText(this, "正在生成二维码…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String r = Remote.ctl(this, "boturl");
            String url = (r != null && r.startsWith("OK ")) ? r.substring(3).trim() : null;
            byte[] png = url == null ? null : Remote.qrPng(this, url);
            host.runOnUiThread(() -> {
                if (url == null || png == null) {
                    Toast.makeText(this, "生成失败：录制进程没在跑或热点没开", Toast.LENGTH_LONG).show();
                    return;
                }
                android.widget.ImageView iv = new android.widget.ImageView(this);
                int pad = (int) (16 * getResources().getDisplayMetrics().density);
                iv.setPadding(pad, pad, pad, pad);
                iv.setImageBitmap(android.graphics.BitmapFactory.decodeByteArray(png, 0, png.length));
                android.widget.ScrollView sv = new android.widget.ScrollView(this);
                android.widget.LinearLayout box = new android.widget.LinearLayout(this);
                box.setOrientation(android.widget.LinearLayout.VERTICAL);
                box.addView(iv);
                android.widget.TextView tv = new android.widget.TextView(this);
                tv.setText("手机连车机热点后扫码，在网页里填飞书 App ID / Secret\n" + url);
                tv.setTextSize(12);
                tv.setTextIsSelectable(true);
                tv.setPadding(pad, 0, pad, pad);
                box.addView(tv);
                sv.addView(box);
                new android.app.AlertDialog.Builder(this)
                        .setTitle("扫码配置飞书机器人")
                        .setView(sv)
                        .setPositiveButton("好", null)
                        .show();
            });
        }, "bot-qr").start();
    }

    private void refreshBotStatus() {
        if (!BOT_BUSY.compareAndSet(false, true)) return;   // 已有线程在处理
        new Thread(() -> {
            try {
                final String st = Bot.status(this);
                host.runOnUiThread(() -> renderBotStatus(st));
            } finally {
                BOT_BUSY.set(false);
            }
        }, "bot-status").start();
    }

    private void showBotConfigDialog() {
        // 先验口令，再看装没装——反过来会让「未安装 → 安装 → 配置表单」绕过口令
        askBotPassword(() -> new Thread(() -> {
            String st = Bot.status(this);
            host.runOnUiThread(() -> {
                if (st.startsWith("未安装")) {
                    showBotInstallDialog();
                } else {
                    showBotConfigForm();
                }
            });
        }, "bot-check").start());
    }

    private static boolean botPwdOk(String in) {
        try {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-256");
            byte[] d = md.digest(in.trim().getBytes("UTF-8"));
            StringBuilder sb = new StringBuilder();
            for (byte b : d) sb.append(String.format("%02x", b));
            String h = sb.toString();
            for (String x : BOT_PWD_HASH) if (x.equals(h)) return true;
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        return false;
    }

    /** 停车录制时长（小时）：输入非法或空 = 0（关闭） */
    private String parkHoursNow() {
        try {
            double v = Double.parseDouble(etParkHours.getText().toString().trim());
            if (v < 0) v = 0;
            if (v > 24) v = 24;
            return v == Math.floor(v) ? String.valueOf((int) v) : String.valueOf(v);
        } catch (Exception e) {
            return "0";
        }
    }

    /** 改配置前先要口令，防止副驾顺手点开看到 Secret */
    private void askBotPassword(Runnable onOk) {
        EditText et = new EditText(this);
        et.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        et.setHint("请输入配置口令");
        et.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                | android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
        LinearLayout box = new LinearLayout(this);
        int pad = (int) (20 * getResources().getDisplayMetrics().density);
        box.setPadding(pad, pad / 2, pad, 0);
        box.addView(et);

        new AlertDialog.Builder(this)
                .setTitle("需要口令")
                .setMessage("修改飞书配置需要口令")
                .setView(box)
                .setPositiveButton("确定", (d, w) -> {
                    if (botPwdOk(et.getText().toString())) {
                        onOk.run();
                    } else {
                        botToast("口令不对");
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    /** 未安装时的确认框：用户点了才装 */
    private void showBotInstallDialog() {
        new AlertDialog.Builder(this)
                .setTitle("远程访问组件未安装")
                .setMessage("需要在车机上安装机器人程序（约 10 MB）。\n"
                        + "只写入 /data/local/tmp，不影响录制，也不需要重启车机。")
                .setPositiveButton("安装", (d, w) -> doBotInstall())
                .setNegativeButton("取消", null)
                .show();
    }

    /** 删除并停用：二次确认 + 口令 */
    private void confirmBotRemove() {
        new AlertDialog.Builder(this)
                .setTitle("删除并停用远程访问？")
                .setMessage("将停止机器人、删除车机上的程序与配置（约 10 MB）。\n"
                        + "飞书后台的应用不会被动到——要彻底停用，还需要去开放平台停用/删除那个应用。")
                .setPositiveButton("继续", (d, w) -> askBotPassword(this::doBotRemove))
                .setNegativeButton("取消", null)
                .show();
    }

    private void doBotRemove() {
        botStatus.setText("正在删除…");
        new Thread(() -> {
            String err = Bot.removeAll(this);
            final String ferr = err;
            String st = (err == null) ? Bot.status(this) : ("删除失败：" + err);
            final String fst = st;
            host.runOnUiThread(() -> {
                if (botStatus != null) botStatus.setText(fst);
                botToast(ferr == null ? "已停用并删除" : ferr);
            });
        }, "bot-remove").start();
    }

    private void doBotInstall() {
        botStatus.setText("正在安装远程组件…（约 1 分钟）");
        new Thread(() -> {
            String err = Bot.install(this);
            if (err == null) err = Bot.start(this);
            final String ferr = err;
            String st = (err == null) ? Bot.status(this) : ("安装失败：" + err);
            final String fst = st;
            host.runOnUiThread(() -> {
                renderBotStatus(fst);
                if (ferr == null) {
                    botToast("远程组件已安装");
                    showBotConfigForm();
                } else {
                    botToast(ferr);
                }
            });
        }, "bot-install").start();
    }

    private void showBotConfigForm() {
        new Thread(() -> {
            String[] cur = Bot.loadConfig(this);
            int[] push = Bot.loadPushPrefs(this);
            host.runOnUiThread(() -> {
                LinearLayout box = new LinearLayout(this);
                box.setOrientation(LinearLayout.VERTICAL);
                int pad = (int) (20 * getResources().getDisplayMetrics().density);
                box.setPadding(pad, pad / 2, pad, 0);

                LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT);
                EditText etId = new EditText(this);
                etId.setLayoutParams(lp);
                etId.setHint("App ID，例如 cli_axxxxxxxxxxxxxxxx");
                etId.setText(cur[0]);
                box.addView(etId);

                EditText etSecret = new EditText(this);
                etSecret.setLayoutParams(lp);
                etSecret.setHint("App Secret");
                etSecret.setText(cur[1]);
                // 车机屏幕容易被看到，Secret 用密码框
                etSecret.setInputType(android.text.InputType.TYPE_CLASS_TEXT
                        | android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD);
                box.addView(etSecret);

                EditText etOpen = new EditText(this);
                etOpen.setLayoutParams(lp);
                etOpen.setHint("允许使用的 open_id，多个用逗号分隔");
                etOpen.setText(cur[2]);
                box.addView(etOpen);

                // 定时状态推送：间隔（分钟，0=关闭）
                EditText etPush = new EditText(this);
                etPush.setLayoutParams(lp);
                etPush.setHint("定时状态推送间隔（分钟，0=关闭）");
                etPush.setInputType(android.text.InputType.TYPE_CLASS_NUMBER);
                etPush.setText(String.valueOf(push[0]));
                box.addView(etPush);

                android.widget.CheckBox cbAlerts = new android.widget.CheckBox(this);
                cbAlerts.setText("主动告警（碰撞 / 录制中断 / 写盘失败 / 存储将满）");
                cbAlerts.setTextSize(14);
                cbAlerts.setChecked(push[1] != 0);
                box.addView(cbAlerts);

                TextView tip = new TextView(this);
                tip.setText("保存后会写入车机的 bot.json 并重启机器人。\n"
                        + "open_id 可以先留空：在飞书里给机器人发一句话，它会回你自己的 open_id，"
                        + "填进来再重启即可。");
                tip.setTextSize(12);
                tip.setPadding(0, pad / 2, 0, 0);
                box.addView(tip);

                new AlertDialog.Builder(this)
                        .setTitle("配置飞书机器人")
                        .setView(box)
                        .setPositiveButton("保存并重启", (d, w) -> {
                            String id = etId.getText().toString().trim();
                            String sec = etSecret.getText().toString().trim();
                            String open = etOpen.getText().toString().trim();
                            if (id.isEmpty() || sec.isEmpty()) {
                                botToast("App ID / Secret 不能为空");
                                return;
                            }
                            int pushMin;
                            try {
                                pushMin = Integer.parseInt(etPush.getText().toString().trim());
                            } catch (Exception e) {
                                pushMin = 30;
                            }
                            if (pushMin < 0) pushMin = 0;
                            if (pushMin > 1440) pushMin = 1440;
                            final int fPushMin = pushMin;
                            final boolean fAlerts = cbAlerts.isChecked();
                            botStatus.setText("保存中…");
                            new Thread(() -> {
                                String err = Bot.saveConfig(this, id, sec, open, fPushMin, fAlerts);
                                if (err == null) err = Bot.restart();
                                String finalErr = err;
                                host.runOnUiThread(() -> {
                                    refreshBotStatus();
                                    botToast(finalErr == null ? "已保存并重启" : "保存失败：" + finalErr);
                                });
                            }, "bot-config").start();
                        })
                        .setNegativeButton("取消", null)
                        .show();
            });
        }, "bot-config-load").start();
    }

    private void botToast(String msg) {
        android.widget.Toast.makeText(this, msg, android.widget.Toast.LENGTH_LONG).show();
    }

    private void load() {
        Properties p = new Properties();
        // 先读 daemon 默认值，再用用户设置覆盖
        for (File f : new File[]{new File(Storage.internal(), "settings.conf"),
                new File(Storage.internal(), "settings_app.conf"), CONF}) {
            if (!f.exists()) continue;
            try (FileInputStream in = new FileInputStream(f)) {
                p.load(in);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        int bitrate = Integer.parseInt(p.getProperty("bitrate", "3000000"));
        int seg = Integer.parseInt(p.getProperty("seg", "60"));
        int max = Integer.parseInt(p.getProperty("max_mb", "8000"));
        boolean pausedCfg = "1".equals(p.getProperty("paused", "0"));
        recPaused = pausedCfg;
        boolean watermark = !"0".equals(p.getProperty("watermark", "1"));
        boolean event = !"0".equals(p.getProperty("event", "1"));
        boolean hud = "1".equals(p.getProperty("hud", "0"));
        float impact = Float.parseFloat(p.getProperty("impact_g", "0.30"));
        if (impact > 1.0f) impact = 0.30f;   // 老配置是"含重力"口径（1.2/1.5/1.8），按新口径默认值显示
        String storage = p.getProperty("storage", "usb");   // 默认录 U 盘（没插会自动回落内置）

        spBitrate.setSelection(nearest(BITRATES, bitrate));
        spSeg.setSelection(nearest(SEGS, seg));
        try {
            double ph = Double.parseDouble(p.getProperty("park_hours", "0").trim());
            if (ph < 0) ph = 0;
            if (ph > 24) ph = 24;
            etParkHours.setText(ph == Math.floor(ph) ? String.valueOf((int) ph) : String.valueOf(ph));
        } catch (Exception e) {
            etParkHours.setText("0");
        }
        maxMbInternal = max;
        spMax.setSelection(nearest(MAXMB, max));
        cbWatermark.setChecked(watermark);
        cbEvent.setChecked(event);
        int best = 0;
        for (int i = 0; i < IMPACT_G.length; i++) {
            if (Math.abs(IMPACT_G[i] - impact) < Math.abs(IMPACT_G[best] - impact)) best = i;
        }
        spImpact.setSelection(best);
        spStorage.setSelection("usb".equals(storage) ? 1 : 0);
        int emergPct = 20;
        try {
            emergPct = Integer.parseInt(p.getProperty("emerg_pct", "50").trim());
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        int emergSel = 1;   // 20%
        for (int i = 0; i < EMERG_PCT.length; i++) if (EMERG_PCT[i] == emergPct) emergSel = i;
        spEmerg.setSelection(emergSel);
        int blindSize = Integer.parseInt(p.getProperty("blind_size", "2"));
        for (int i = 0; i < BLIND_SIZES.length; i++) {
            if (BLIND_SIZES[i] == blindSize) spBlindSize.setSelection(i);
        }
        int blindView = Integer.parseInt(p.getProperty("blind_view", "2"));
        for (int i = 0; i < BLIND_VIEWS.length; i++) {
            if (BLIND_VIEWS[i] == blindView) spBlindView.setSelection(i);
        }
        int basePitch = Integer.parseInt(p.getProperty("blind_pitch", "10"));
        int blindPitchL = Integer.parseInt(p.getProperty("blind_pitch_l", String.valueOf(basePitch)));
        // 没有独立右路值时沿用右后默认下压 +6°（旧配置迁移）
        int blindPitchR = Integer.parseInt(p.getProperty("blind_pitch_r", "15"));
        int blindYawL = Integer.parseInt(p.getProperty("blind_yaw_l",
                p.getProperty("blind_yaw", "-52")));
        int blindYawR = Integer.parseInt(p.getProperty("blind_yaw_r",
                p.getProperty("blind_yaw", "37")));
        sbBlindPitchL.setProgress(clamp60(blindPitchL));
        sbBlindPitchR.setProgress(clamp60(blindPitchR));
        sbBlindYawL.setProgress(clamp60(blindYawL));
        sbBlindYawR.setProgress(clamp60(blindYawR));
        tvBlindPitchL.setText(blindPitchL + "°");
        tvBlindPitchR.setText(blindPitchR + "°");
        tvBlindYawL.setText(blindYawL + "°");
        tvBlindYawR.setText(blindYawR + "°");
        cbWmSpeed.setChecked(!"0".equals(p.getProperty("wm_vi_speed", "1")));
        cbWmGear.setChecked("1".equals(p.getProperty("wm_vi_gear", "0")));
        cbWmBatt.setChecked("1".equals(p.getProperty("wm_vi_batt", "0")));
        cbWmFuel.setChecked("1".equals(p.getProperty("wm_vi_fuel", "0")));
        cbWmTemp.setChecked("1".equals(p.getProperty("wm_vi_temp", "0")));
        cbWmTire.setChecked("1".equals(p.getProperty("wm_vi_tire", "0")));
        int recMode = Integer.parseInt(p.getProperty("rec_mode", "0"));
        if (recMode == 2) recMode = 0;      // 3.7.7 删除 D 挡触发，老配置回落自动
        for (int i = 0; i < REC_MODES.length; i++) {
            if (REC_MODES[i] == recMode) spRecMode.setSelection(i);
        }
        if (recMode == 1) {
            File recOn = new File(getExternalFilesDir(null), "rec_on");
        }
        refreshStorageNote();
        initialSnapshot = snapshot();
        // Spinner 的首次 onItemSelected 可能在布局后才回调（U 盘模式会换 spMax 的 adapter），
        // 这里再抓一次基准，避免"什么都没改也提示保存"。
        new android.os.Handler(android.os.Looper.getMainLooper()).postDelayed(
                () -> initialSnapshot = snapshot(), 400);
    }

    /**
     * 只读显示「有线 ADB」状态：它开着的时候，这个 USB 口被占成 device 模式，
     * 系统根本不会枚举 U 盘（/sys/block 里没有 sd*）。
     * 这里只 getprop，绝不 setprop —— 之前试过自动关，会把 adbd 一起停掉。
     */
    /** U 盘提示：以录制进程上报的 usbname/usbfail 为准（不再读 persist.sys.usb.config） */
    private void refreshUsbHint() {
        new Thread(() -> {
            String st = Remote.statusText(this);
            String usb = "", fail = "", fs = "";
            if (st != null) {
                for (String line : st.split("\n")) {
                    if (line.startsWith("usbname=")) usb = line.substring(8).trim();
                    else if (line.startsWith("usbfail=")) fail = line.substring(8).trim();
                    else if (line.startsWith("usbfs=")) fs = line.substring(6).trim();
                }
            }
            usbFs = fs;
            final String fUsb = usb, fFail = fail, fFs = fs;
            host.runOnUiThread(() -> {
                android.widget.TextView tv = root.findViewById(R.id.tv_usb_hint);
                if (tv == null) return;
                if (!fUsb.isEmpty()) {
                    tv.setText("U 盘：" + fUsb + "（插上会自动切到 U 盘存储）");
                    tv.setTextColor(0xFF8A96A8);
                    tv.setOnClickListener(null);
                } else if (unsupportedFs(fFs)) {
                    // 插着盘但挂不上：车机只有 vfat，基本就是 exFAT/NTFS
                    tv.setText("检测到 U 盘是 " + fsLabel(fFs) + "，车机只认 FAT32。\n"
                            + "点这里格成 FAT32（会清空 U 盘）");
                    tv.setTextColor(0xFFFFAA00);
                    tv.setOnClickListener(v -> confirmFormat());
                } else if (!fFail.isEmpty()) {
                    tv.setText("U 盘识别失败：" + fFail + "\n请看 设置 → 诊断");
                    tv.setTextColor(0xFF8A96A8);
                    tv.setOnClickListener(null);
                } else {
                    tv.setText("插上 U 盘会自动识别并切换存储；\n没识别到请看 设置 → 诊断。");
                    tv.setTextColor(0xFF8A96A8);
                    tv.setOnClickListener(null);
                }
            });
        }, "usb-hint").start();
    }


    /** 用心跳里的 storage_actual / writefail 说明"实际录到哪"，和上面的偏好区分开。
     *  注意必须走后台线程：主线程做 HTTP 会抛 NetworkOnMainThreadException。 */
    private void refreshStorageNote() {
        final TextView note = root.findViewById(R.id.storage_note);
        note.setVisibility(android.view.View.GONE);   // 描述已去掉
        android.view.View usbHint = root.findViewById(R.id.tv_usb_hint);
        if (usbHint != null) usbHint.setVisibility(android.view.View.GONE);
        if (note == null) return;
        new Thread(() -> {
            String text = "";
            int color = 0xFF8A94A6;
            try {
                String st = Remote.statusText(getApplicationContext());
                if (st != null) {
                    String actual = "", pref = "", free = "", fail = "";
                    for (String line : st.split("\n")) {
                        if (line.startsWith("storage_actual=")) actual = line.substring(15).trim();
                        else if (line.startsWith("storage=")) pref = line.substring(8).trim();
                        else if (line.startsWith("diskfree=")) free = line.substring(9).trim();
                        else if (line.startsWith("writefail=")) fail = line.substring(10).trim();
                    }
                    String freeTxt = "";
                    try {
                        long b = Long.parseLong(free);
                        if (b > 0) freeTxt = String.format("，剩余 %.1f GB", b / 1024.0 / 1024 / 1024);
                    } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                    String where = "usb".equals(actual) ? "U 盘" : "内置存储";
                    boolean mismatch = !actual.isEmpty() && !pref.isEmpty() && !actual.equals(pref);
                    if ("1".equals(fail)) {
                        color = 0xFFE5533D;
                        text = "⚠ 出现过写盘失败，可能已丢录像（检查 U 盘是否松动/写满）";
                    } else if (mismatch) {
                        color = 0xFFF5A623;
                        text = "⚠ 实际录到" + where + freeTxt + "（U 盘当前不可用）";
                    } else if (!actual.isEmpty()) {
                        text = "实际：录到" + where + freeTxt;
                    }
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            final String ftext = text;
            final int fcolor = color;
            host.runOnUiThread(() -> {
                note.setTextColor(fcolor);
                note.setText(ftext);
            });
        }, "storage-note").start();
    }

    private static int nearest(int[] arr, int v) {
        int best = 0;
        for (int i = 0; i < arr.length; i++) {
            if (Math.abs(arr[i] - v) < Math.abs(arr[best] - v)) best = i;
        }
        return best;
    }

    /** 写格式化请求，等录制进程执行 sm format */
    /** U 盘格式化确认：能挂上 / 挂不上但插着（exFAT/NTFS）都允许 */
    private void confirmFormat() {
        boolean haveMount = Storage.usbName(this) != null;
        boolean haveRaw = usbFs != null && !usbFs.isEmpty();
        if (!haveMount && !haveRaw) {
            Toast.makeText(this, "未检测到 U 盘", Toast.LENGTH_SHORT).show();
            return;
        }
        String msg = haveMount
                ? "会清空 U 盘上的全部数据（包括录像），确定继续？"
                : "车机认不出这个盘（文件系统：" + fsLabel(usbFs) + "）。\n"
                  + "将把它格成 FAT32，盘上数据会全部丢失。继续吗？";
        new android.app.AlertDialog.Builder(this)
                .setTitle("格式化 U 盘")
                .setMessage(msg)
                .setPositiveButton("格式化", (d, w) -> doFormat())
                .setNegativeButton("取消", null)
                .show();
    }

    private static String fsLabel(String fs) {
        if ("exfat".equals(fs)) return "exFAT";
        if ("ntfs".equals(fs)) return "NTFS";
        if ("fat32".equals(fs)) return "FAT32";
        if ("fat16".equals(fs)) return "FAT16";
        return fs == null || fs.isEmpty() ? "未知" : fs;
    }

    private static boolean unsupportedFs(String fs) {
        return "exfat".equals(fs) || "ntfs".equals(fs)
                || "other".equals(fs) || "raw".equals(fs) || "fat16".equals(fs);
    }

    private void doFormat() {
        File dir = getExternalFilesDir(null);
        if (dir == null) return;
        File req = new File(dir, "format.req");
        File res = new File(dir, "format.result");
        File resAlt = new File("/sdcard/DashCam/format.result");
        res.delete();
        resAlt.delete();
        try (java.io.FileOutputStream out = new java.io.FileOutputStream(req)) {
            out.write('1');
        } catch (Exception e) {
            Toast.makeText(this, "提交失败：" + e.getMessage(), Toast.LENGTH_LONG).show();
            return;
        }
        Toast.makeText(this, "正在格式化，请稍候…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            for (int i = 0; i < 90; i++) {
                try {
                    Thread.sleep(500);
                } catch (InterruptedException ignored) {
                }
                File got = res.exists() ? res : (resAlt.exists() ? resAlt : null);
                if (got != null) {
                    String text;
                    try (java.io.BufferedReader r = new java.io.BufferedReader(
                            new java.io.FileReader(got))) {
                        text = r.readLine();
                    } catch (Exception e) {
                        text = "error";
                    }
                    final String msg = text == null ? "error" : text;
                    host.runOnUiThread(() -> Toast.makeText(this,
                            msg.startsWith("ok") ? "U 盘已格式化" : ("格式化失败：" + msg),
                            Toast.LENGTH_LONG).show());
                    return;
                }
            }
            host.runOnUiThread(() -> Toast.makeText(this, "格式化超时，请重试", Toast.LENGTH_LONG).show());
        }).start();
    }

    /** 一键诊断：把关键信息拼出来，方便车友截图反馈 */
    private void runDiagnostics() {
        Toast.makeText(this, "正在诊断…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            // 诊断里有几项需要 root（读 /proc/<pid>/maps、看 /data/media），先确保提权
            Adb adb = new Adb();
            try {
                adb.connect();
                adb.ensureRoot();
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        } finally {
                adb.close();
            }
            StringBuilder sb = new StringBuilder();
            sb.append("【录制进程】\n");
            File dir = getExternalFilesDir(null);
            File status = new File(dir, "status.txt");
            boolean hasHeartbeat = status.exists();
            boolean alive = hasHeartbeat;   // 文件或 /status 任一证明在录即算活
            if (hasHeartbeat) {
                long age = (System.currentTimeMillis() - status.lastModified()) / 1000;
                sb.append("心跳：").append(age).append(" 秒前\n");
                try (java.io.BufferedReader r = new java.io.BufferedReader(
                        new java.io.FileReader(status))) {
                    String line;
                    while ((line = r.readLine()) != null) sb.append("  ").append(line).append('\n');
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            } else {
                // 文件读不到不等于没在录：从 HTTP /status 再确认一次
                String st = Remote.statusText(this);
                long epoch = 0;
                int rec = 0;
                if (st != null) {
                    for (String line : st.split("\n")) {
                        int i = line.indexOf('=');
                        if (i <= 0) continue;
                        String kk = line.substring(0, i), v = line.substring(i + 1).trim();
                        if (kk.equals("epoch")) {
                            try { epoch = Long.parseLong(v); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                        } else if (kk.equals("rec")) {
                            try { rec = Integer.parseInt(v); } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                        }
                    }
                }
                long age = System.currentTimeMillis() / 1000 - epoch;
                if (epoch > 0 && age < 15) {
                    alive = true;
                    sb.append("心跳文件读不到，但 /status 正常（").append(age).append(" 秒前，rec=")
                            .append(rec).append("）→ 录制正常，心跳文件只是没写进 App 目录\n");
                } else {
                    sb.append("心跳文件不存在，/status 也读不到 → 录制进程可能没运行\n");
                }
            }

            sb.append("\n【录像列表接口】\n");
            int port = Remote.port(this);
            sb.append("端口：").append(port).append('\n');
            java.util.List<Remote.Seg> segs = Remote.list(this);
            sb.append("分段数：").append(segs.size()).append('\n');
            if (!Remote.lastError.isEmpty()) sb.append("错误：").append(Remote.lastError).append('\n');

            sb.append("\n【系统集成】\n");
            boolean installed = Installer.isInstalled();
            sb.append("已安装：").append(installed ? "是" : "否").append('\n');
            android.content.SharedPreferences sys = getSharedPreferences("sys", MODE_PRIVATE);
            if (!installed && sys.getBoolean("installed", false)
                    && !sys.getBoolean("needsReboot", false)) {
                sb.append("⚠ 装过但文件消失了：重启后 /vendor 写入可能被快照覆盖\n");
            }
            sb.append(Installer.systemReport());
            // U 盘为什么没切过去：usbfail + 候选挂载点 + 进程身份
            String st = Remote.statusText(this);
            if (st != null) {
                String dUid = "", dRoot = "", dDomain = "", dMounts = "";
                for (String line : st.split("\n")) {
                    if (line.startsWith("usbfail=") && line.length() > 8) {
                        sb.append("U 盘不可写：").append(line.substring(8)).append('\n');
                        if (line.substring(8).contains("no removable mount")) {
                            sb.append("提示：U 盘没被系统识别。若正在用有线 ADB（USB 调试），")
                                    .append("该 USB 口会被占用，需先关闭有线 ADB 或换另一个 USB 口。\n");
                        }
                    } else if (line.startsWith("mounts=")) {
                        dMounts = line.substring(7).trim();
                    } else if (line.startsWith("uid=")) {
                        dUid = line.substring(4).trim();
                    } else if (line.startsWith("root=")) {
                        dRoot = line.substring(5).trim();
                    } else if (line.startsWith("domain=")) {
                        dDomain = line.substring(7).trim();
                    }
                }
                if (!dMounts.isEmpty()) {
                    sb.append("候选挂载点：").append(dMounts).append('\n');
                    if ("-".equals(dMounts)) {
                        sb.append("  → 系统里没有任何像 U 盘的挂载（多半是 USB 口被 ADB 占用，")
                                .append("或 U 盘格式不支持）\n");
                    }
                }
                if (!dUid.isEmpty() || !dDomain.isEmpty()) {
                    sb.append("录制进程：uid=").append(dUid.isEmpty() ? "?" : dUid)
                      .append(" root=").append(("1".equals(dRoot) ? "是" : ("0".equals(dRoot) ? "否" : "?")))
                      .append(" 域=").append(dDomain.isEmpty() ? "?" : dDomain).append('\n');
                    if ("0".equals(dRoot)) {
                        sb.append("  ⚠ 录制进程不是 root：写不了 /mnt/media_rw，也读不到 U 盘配额\n");
                    }
                }
            }
            String ver = "";
            try {
                ver = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            // 注意：storage= 是"偏好"，storage_actual= 才是"实际录到哪"
            // （以前这里把偏好当实际打印，U 盘回落内置时结论正好是反的）
            String dPref = "", dActual = "";
            try (java.io.BufferedReader r = new java.io.BufferedReader(
                    new java.io.FileReader(new File(dir, "status.txt")))) {
                String ln;
                while ((ln = r.readLine()) != null) {
                    if (ln.startsWith("storage_actual=")) dActual = ln.substring(15).trim();
                    else if (ln.startsWith("storage=")) dPref = ln.substring(8).trim();
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
            sb.append("\n【App】\n版本：").append(ver)
              .append("\n存储偏好：").append("usb".equals(dPref) ? "U 盘" : "内置")
              .append("\n实际存储：").append(dActual.isEmpty() ? "未知（录制进程没上报）"
                      : ("usb".equals(dActual) ? "U 盘" : "内置"));
            if (!dActual.isEmpty() && !dActual.equals(dPref)) {
                sb.append("  ⚠ 与偏好不一致（U 盘不可用，见上面的 usbfail）");
            }

            // 避让状态（为什么现在没录）
            String stx2 = Remote.statusText(this);
            if (stx2 != null) {
                String screen = "", gear = "", holdoff = "";
                for (String line : stx2.split("\n")) {
                    if (line.startsWith("screen=")) screen = line.substring(7).trim();
                    else if (line.startsWith("gear=")) gear = line.substring(5).trim();
                    else if (line.startsWith("holdoff=")) holdoff = line.substring(8).trim();
                }
                sb.append("\n【避让状态】\n");
                sb.append("屏幕：").append("off".equals(screen) ? "熄屏（已停止录制并释放相机）" : "亮屏").append('\n');
                if (!gear.isEmpty()) {
                    int g = -1;
                    try {
                        g = Integer.parseInt(gear);
                    } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                    String gs = g == 2 ? "R 挡" : (g == 1 ? "P/N" : (g == 8 ? "D 挡" : String.valueOf(g)));
                    sb.append("档位：").append(gs).append('\n');
                }
                if (!holdoff.isEmpty() && !"0".equals(holdoff)) {
                    sb.append("唤醒缓冲：还剩 ").append(holdoff).append(" 秒（不碰相机）\n");
                }
            }

            // 视频自检：直接看 /mp4 返回了什么
            sb.append("\n【视频自检】\n");
            sb.append(videoSelfTest(segs));

            // 正在运行的 daemon 是否就是 APK 里这一版
            long dsz = -1;
            String stx = Remote.statusText(this);
            if (stx != null) {
                for (String line : stx.split("\n")) {
                    if (line.startsWith("dsz=")) {
                        try {
                            dsz = Long.parseLong(line.substring(4).trim());
                        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                    }
                }
            }
            long asz = Installer.assetSizeOf(this, "dashcamd");
            boolean daemonStale = dsz > 0 && asz > 0 && dsz != asz;
            String dver = "";
            if (stx != null) {
                for (String line : stx.split("\n")) {
                    if (line.startsWith("ver=")) dver = line.substring(4).trim();
                }
            }
            sb.append("\n【组件版本】\n");
            sb.append("运行中的进程：").append(dsz > 0 ? String.valueOf(dsz) : "未知").append(" 字节")
              .append(dver.isEmpty() ? "（旧版，无 ver 字段）" : ("  ver=" + dver)).append('\n');
            sb.append("APK 内新版：").append(asz > 0 ? String.valueOf(asz) : "未知").append(" 字节\n");
            if (daemonStale) {
                sb.append("⚠ 不一致：/vendor 里是旧组件（3.1 的 daemon 由 HAL 拉起，看不到 U 盘）→ "
                        + "请点「一键启用」；重启车机不会更新它\n");
            } else if (dsz > 0 && asz > 0) {
                sb.append("一致\n");
            }

            // 结论
            sb.append("\n【结论】\n");
            if (daemonStale) {
                sb.append("录制组件是旧版本 → 点「一键启用」，装完重启车机");
            } else if (!installed) {
                sb.append("未安装系统组件 → 请点「一键启用」");
            } else if (!alive) {
                boolean reloaded = false;
                try (java.io.BufferedReader r = new java.io.BufferedReader(
                        new java.io.FileReader(status))) {
                    // 心跳文件不存在，读不到；这里只是占位
                } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                sb.append(Installer.proxyLoaded()
                        ? "已装但确实没在录 → 先重启车机，仍不行请把本诊断发给作者"
                        : "已装但代理未加载 → 没重启车机（重启后再看）");
            } else {
                sb.append("一切正常");
            }

            String text = sb.toString();
            final String save = text;
            host.runOnUiThread(() -> new android.app.AlertDialog.Builder(this)
                    .setTitle("诊断信息")
                    .setMessage(text)
                    .setPositiveButton("保存到文件", (d, w) -> {
                        try {
                            File out = new File(android.os.Environment.getExternalStorageDirectory(),
                                    "Download/四路记录仪诊断.txt");
                            try (java.io.FileWriter fw = new java.io.FileWriter(out, false)) {
                                fw.write(save);
                            }
                            Toast.makeText(this, "已保存：" + out.getAbsolutePath(),
                                    Toast.LENGTH_LONG).show();
                        } catch (Exception e) {
                            Toast.makeText(this, "保存失败：" + e.getMessage(),
                                    Toast.LENGTH_LONG).show();
                        }
                    })
                    .setNeutralButton("扫码取日志", (d, w) -> showLogQr())
                    .setNegativeButton("好", null)
                    .show());
        }).start();
    }

    /**
     * 手机连车机热点后扫这个二维码，直接下载日志包（/status + logcat + 配置 + 进程 + 组件 + 存储）。
     * 地址由 daemon 的 /ctl?cmd=logurl 给（带 token、带局域网 IP）。
     */
    private void showLogQr() {
        Toast.makeText(this, "正在生成二维码…", Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            String r = Remote.ctl(this, "logurl");
            String url = (r != null && r.startsWith("OK ")) ? r.substring(3).trim() : null;
            byte[] png = url == null ? null : Remote.qrPng(this, url);
            host.runOnUiThread(() -> {
                if (url == null || png == null) {
                    Toast.makeText(this, "生成失败：录制进程没在跑或热点没开", Toast.LENGTH_LONG).show();
                    return;
                }
                android.widget.ImageView iv = new android.widget.ImageView(this);
                int pad = (int) (16 * getResources().getDisplayMetrics().density);
                iv.setPadding(pad, pad, pad, pad);
                iv.setImageBitmap(android.graphics.BitmapFactory
                        .decodeByteArray(png, 0, png.length));
                android.widget.ScrollView sv = new android.widget.ScrollView(this);
                android.widget.LinearLayout box = new android.widget.LinearLayout(this);
                box.setOrientation(android.widget.LinearLayout.VERTICAL);
                box.addView(iv);
                android.widget.TextView tv = new android.widget.TextView(this);
                tv.setText("手机连车机热点后扫码下载日志\n" + url);
                tv.setTextSize(12);
                tv.setTextIsSelectable(true);
                tv.setPadding(pad, 0, pad, pad);
                box.addView(tv);
                sv.addView(box);
                new android.app.AlertDialog.Builder(this)
                        .setTitle("日志二维码")
                        .setView(sv)
                        .setPositiveButton("好", null)
                        .show();
            });
        }, "log-qr").start();
    }

    private String tokenFromStatus() {
        String t = Remote.statusText(this);
        if (t != null) {
            for (String line : t.split("\n")) {
                if (line.startsWith("token=")) return line.substring(6).trim();
            }
        }
        return "";
    }

    /** 取一段已录完的录像，请求 /mp4 前 2KB，看服务端到底给了什么 */
    private String videoSelfTest(java.util.List<Remote.Seg> segs) {
        try {
            Remote.Seg pick = null;
            for (Remote.Seg sg : segs) {
                if (!sg.files.isEmpty()) { pick = sg; break; }
            }
            if (pick == null) return "  没有可测试的录像\n";
            String name = null;
            for (java.util.Map.Entry<String, Remote.FileInfo> e : pick.files.entrySet()) {
                if ("front".equals(e.getKey())) name = e.getValue().name;
            }
            if (name == null) name = pick.files.values().iterator().next().name;
            String url = "http://127.0.0.1:" + Remote.port(this) + "/mp4?kind=" + pick.kind
                    + "&name=" + java.net.URLEncoder.encode(name, "UTF-8")
                    + "&k=" + tokenFromStatus();
            java.net.HttpURLConnection c = (java.net.HttpURLConnection)
                    new java.net.URL(url).openConnection();
            c.setRequestProperty("Range", "bytes=0-2047");
            c.setConnectTimeout(4000);
            c.setReadTimeout(15000);
            int code = c.getResponseCode();
            java.io.InputStream in = code >= 400 ? c.getErrorStream() : c.getInputStream();
            byte[] buf = new byte[2048];
            int n = 0, r;
            while (n < buf.length && (r = in.read(buf, n, buf.length - n)) > 0) n += r;
            in.close();
            c.disconnect();
            StringBuilder sb = new StringBuilder();
            sb.append("  测试段：").append(name).append('\n');
            sb.append("  HTTP：").append(code)
              .append(" 类型：").append(c.getContentType())
              .append(" 长度：").append(c.getHeaderField("Content-Length")).append('\n');
            sb.append("  收到：").append(n).append(" 字节\n");
            if (n >= 16) {
                StringBuilder hex = new StringBuilder();
                for (int i = 0; i < 16; i++) hex.append(String.format("%02x", buf[i]));
                sb.append("  开头 16 字节：").append(hex).append('\n');
                String head = new String(buf, 0, Math.min(n, 512), "ISO-8859-1");
                sb.append("  含 ftyp：").append(head.contains("ftyp") ? "是" : "否")
                  .append("  含 moov：").append(head.contains("moov") ? "是" : "否").append('\n');
                if (code >= 400) {
                    sb.append("  内容：").append(new String(buf, 0, Math.min(n, 120), "UTF-8")).append('\n');
                }
            }
            return sb.toString();
        } catch (Exception e) {
            return "  自检失败：" + e + "\n";
        }
    }

    /** 暂停/开始录制：立即生效，不依赖保存 */
    private void toggleRecording() {
        recPaused = !recPaused;
        updatePauseButton();
        applyPauseState(recPaused, ok -> host.runOnUiThread(() -> Toast.makeText(this,
                ok ? (recPaused ? "已暂停录制" : "已开始录制") : "操作失败，请重试",
                Toast.LENGTH_SHORT).show()));
        new Thread(() -> {
            try {
                Thread.sleep(1500);
            } catch (InterruptedException ignored) {
            }
            refreshRecordingState();
        }).start();
    }

    /** 从 /status 读真实录制状态，刷新按钮文案 */
    private void refreshRecordingState() {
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
            final boolean paused = (rec == 0);
            host.runOnUiThread(() -> {
                recPaused = paused;
                updatePauseButton();
            });
        }).start();
    }

    private void updatePauseButton() {
        if (btnPause != null) btnPause.setText(recPaused ? "开始录制" : "暂停录制");
    }

    /** 配置文件末尾追加的校验行，daemon 读到半截（截断写/掉电）时会整份忽略 */
    private static long crcOf(String body) {
        java.util.zip.CRC32 crc = new java.util.zip.CRC32();
        byte[] b = body.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        crc.update(b, 0, b.length);
        return crc.getValue();
    }

    private static void chmod666(File f) {
        try {
            Runtime.getRuntime().exec(new String[]{"/system/bin/chmod", "666",
                    f.getAbsolutePath()}).waitFor();
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
    }

    /**
     * 写配置：统一交给 ConfWriter（单线程串行 + 临时文件 rename 原子替换）。
     * 之前这里自己写文件，和 toggleRecording() 的读-改-写会互相覆盖。
     */
    private void writeConf(String content) {
        ConfWriter.write(CONF, content);
    }

    /** 暂停/开始：只改 paused（和 rec_mode）两行，走 ConfWriter 的同一队列，不会和整份写交错 */
    private void applyPauseState(boolean paused, ConfWriter.Done cb) {
        final int recModeNow = REC_MODES[spRecMode.getSelectedItemPosition()];
        // 手动模式：用标记文件控制（和配置写入无关，先做）
        try {
            File recOn = new File(getExternalFilesDir(null), "rec_on");
            if (recModeNow == 1) {
                if (paused) {
                    if (recOn.exists()) recOn.delete();
                } else if (!recOn.exists()) {
                    recOn.createNewFile();
                }
            } else if (recOn.exists()) {
                recOn.delete();
            }
        } catch (Exception e) {
            android.util.Log.w("DashCamSettings", "rec_on marker failed", e);
        }
        ConfWriter.patchPaused(CONF, paused, recModeNow, cb);
    }

    /** 当前界面所有可保存项的指纹 */
    private static int clamp60(int deg) {
        return Math.max(0, Math.min(120, deg + 60));
    }

    private void bindSeek(final android.widget.SeekBar sb, final TextView tv) {
        sb.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(android.widget.SeekBar s, int progress, boolean fromUser) {
                tv.setText((progress - 60) + "°");
            }

            @Override public void onStartTrackingTouch(android.widget.SeekBar s) {}
            @Override public void onStopTrackingTouch(android.widget.SeekBar s) {}
        });
    }

    private String snapshot() {
        String baidu = (getSharedPreferences("ui", MODE_PRIVATE)
                .getBoolean("auto_tether_on", false) ? "1" : "0") + "|";
        return baidu + spBlindSize.getSelectedItemPosition() + "|"
                + spBlindRot.getSelectedItemPosition() + "|"
                + spBlindView.getSelectedItemPosition() + "|"
                + sbBlindPitchL.getProgress() + "|" + sbBlindPitchR.getProgress()
                + "|" + sbBlindYawL.getProgress() + "|"
                + sbBlindYawR.getProgress() + "|"
                + (recPaused ? 1 : 0) + "|"
                + spBitrate.getSelectedItemPosition() + "|" + spRecMode.getSelectedItemPosition()
                + "|" + spSeg.getSelectedItemPosition()
                + "|" + maxMbInternal + "|" + spStorage.getSelectedItemPosition()
                + "|" + spEmerg.getSelectedItemPosition()
                + (cbWmSpeed.isChecked() ? 1 : 0) + (cbWmGear.isChecked() ? 1 : 0)
                + (cbWmBatt.isChecked() ? 1 : 0) + (cbWmFuel.isChecked() ? 1 : 0)
                + (cbWmTemp.isChecked() ? 1 : 0) + (cbWmTire.isChecked() ? 1 : 0)
                + "|" + sbBlindRollL.getProgress() + "|" + sbBlindRollR.getProgress()
                + "|" + spImpact.getSelectedItemPosition()
                + "|" + spBlindMin.getSelectedItemPosition()
                + "|" + (cbWatermark.isChecked() ? 1 : 0)
                + (cbEvent.isChecked() ? 1 : 0) + (cbBlind.isChecked() ? 1 : 0)
;
    }

    void onBackPressed() {
        // 改动已经自动保存，直接返回
        if (onClose != null) onClose.run();
    }

    void onDestroy() {
        ui.removeCallbacks(autoSaveTick);
    }

    /** 恢复初始设置（只重置录制/补盲参数，不碰飞书机器人配置） */
    private void confirmResetSettings() {
        new android.app.AlertDialog.Builder(this)
                .setTitle("恢复初始设置")
                .setMessage("录制参数、补盲参数、悬浮窗位置都会恢复默认。\n"
                        + "（不会动飞书机器人的配置，录像文件也不会删）\n\n确定吗？")
                .setPositiveButton("恢复", (d, w) -> {
                    applyDefaultSettings();
                    Toast.makeText(this, "已恢复初始设置", Toast.LENGTH_SHORT).show();
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void applyDefaultSettings() {
        spBitrate.setSelection(nearest(BITRATES, 3000000));
        spSeg.setSelection(nearest(SEGS, 60));
        if (etParkHours != null) etParkHours.setText("0");
        maxMbInternal = 8000;
        spMax.setSelection(nearest(MAXMB, 8000));
        cbWatermark.setChecked(true);
        cbEvent.setChecked(true);
        cbBlind.setChecked(false);
        cbWmSpeed.setChecked(true);
        cbWmGear.setChecked(false);
        cbWmBatt.setChecked(false);
        cbWmFuel.setChecked(false);
        cbWmTemp.setChecked(false);
        cbWmTire.setChecked(false);
        spImpact.setSelection(nearestImpact(0.30f));
        spBlindSize.setSelection(2);
        spBlindRot.setSelection(0);
        spBlindView.setSelection(2);      // 广角
        sbBlindPitchL.setProgress(66);   // 左后 6°（进度 = 角度 + 60）
        sbBlindPitchR.setProgress(72);   // 右后 12°
        sbBlindRollL.setProgress(80);   // 40°（进度 = 角度 + 40）
        sbBlindRollR.setProgress(0);    // -40°
        sbBlindYawL.setProgress(26);   // -34°（进度 = 角度 + 60）
        sbBlindYawR.setProgress(94);   // +34°
        spBlindMin.setSelection(1);
        spRecMode.setSelection(0);
        spEmerg.setSelection(1);      // 20%
        spStorage.setSelection(1);    // U 盘（不可用时 daemon 会自动回落内置）
        getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putInt("overlay_x", OverlayService.DEFAULT_X)
                .putInt("overlay_y", OverlayService.DEFAULT_Y)
                .apply();
        lastSavedSnapshot = snapshot();
        save();
    }

    private int nearestImpact(float v) {
        int best = 0;
        for (int i = 0; i < IMPACT_G.length; i++) {
            if (Math.abs(IMPACT_G[i] - v) < Math.abs(IMPACT_G[best] - v)) best = i;
        }
        return best;
    }

    /** 跳到厂商的 TBOX 调试界面 */
    private void openTbox() {
        try {
            Intent i = new Intent();
            i.setClassName("com.jsbd.debugtools", "com.jsbd.debugtools.tbox.tBoxActMain");
            startActivity(i);
            return;
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        try {
            Intent li = getPackageManager().getLaunchIntentForPackage("com.jsbd.debugtools");
            if (li != null) {
                startActivity(li);
                return;
            }
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        Toast.makeText(this, "没找到 TBOX 调试界面（com.jsbd.debugtools 未安装）",
                Toast.LENGTH_LONG).show();
    }

    /** 后台检测是否已启用 */
    private void refreshSysStatus(TextView tv) {
        tv.setText("检测中…");
        new Thread(() -> {
            boolean installed = Installer.isInstalled();
            host.runOnUiThread(() -> {
                tv.setText(installed ? "状态：已启用" : "状态：未启用");
                tv.setTextColor(installed ? 0xFF2ECC71 : 0xFFFFB020);
            });
        }).start();
    }

    /** 后台执行启用/恢复，实时显示进度 */
    private void runInstaller(boolean install, TextView tv) {
        tv.setText(install ? "正在启用…" : "正在恢复…");
        new Thread(() -> {
            String result;
            if (install) {
                // 注意：不要在这里先调 uninstall —— 恢复原厂的 daemon 路径会在响应后自退，
                // 紧接着的 install 就没 daemon 可用了（会退回 adb，甚至失败）。
                // 现在的 /ctl install 内部会先"完整恢复原厂"再装，一次调用搞定。
                host.runOnUiThread(() -> tv.setText("正在恢复原厂并写入组件…"));
                result = Installer.install(this, step -> host.runOnUiThread(() -> tv.setText(step)));
            } else {
                result = Installer.uninstall(this, step -> host.runOnUiThread(() -> tv.setText(step)));
            }
            host.runOnUiThread(() -> {
                tv.setText(result);
                refreshSysStatus(tv);
                if (install && result.startsWith("安装完成")) {
                    // 不再弹"需要重启车机"：现在引擎和录制进程都是就地重启，装完即生效
                    Toast.makeText(this, result, Toast.LENGTH_LONG).show();
                } else if (install && !result.startsWith("安装完成")) {
                    // 失败原因往往多行（含厂商路径指引），用弹窗才能看清
                    new android.app.AlertDialog.Builder(this)
                            .setTitle("启用失败")
                            .setMessage(result)
                            .setPositiveButton("知道了", null)
                            .show();
                } else {
                    Toast.makeText(this, result, Toast.LENGTH_LONG).show();
                }
            });
        }).start();
    }


    /** 左侧分组：只显示当前组 */ 
    private void showGroup(int idx) {
        int[] cards = {R.id.cardRecord, R.id.cardScreen, R.id.cardBot, R.id.cardTools};
        int[] navs = {R.id.navRecord, R.id.navScreen, R.id.navBot, R.id.navTools};
        for (int i = 0; i < cards.length; i++) {
            android.view.View v = root.findViewById(cards[i]);
            if (v != null) v.setVisibility(i == idx ? android.view.View.VISIBLE : android.view.View.GONE);
            android.view.View n = root.findViewById(navs[i]);
            if (n != null) {
                n.setSelected(i == idx);
                android.widget.TextView tv = (android.widget.TextView) n;
                tv.setTextColor(i == idx ? 0xFF007AFF : 0xFF6E6E73);
                tv.setTypeface(null, i == idx ? android.graphics.Typeface.BOLD
                                              : android.graphics.Typeface.NORMAL);
            }
        }
        // 录制模式（自动/手动）从 1.8.x 起又放回来了：手动模式配合 Dock 的暂停/开始
        if (spRecMode != null && spRecMode.getParent() instanceof android.view.View) {
            ((android.view.View) spRecMode.getParent()).setVisibility(android.view.View.VISIBLE);
        }
        android.view.View sys = root.findViewById(R.id.cardSystem);
        if (sys != null) sys.setVisibility(idx == 3 ? android.view.View.VISIBLE : android.view.View.GONE);
        android.widget.ScrollView sv = root.findViewById(R.id.settingsScroll);
        if (sv != null) sv.scrollTo(0, 0);
    }


    /** 字号：标准 / 大 / 特大（全局生效） */
    private void bindFontScale() {
        android.widget.Spinner sp = root.findViewById(R.id.sp_font);
        if (sp == null) return;
        final String[] labels = {"小", "标准", "大"};
        final float[] vals = {1f, 1.15f, 1.3f};
        android.widget.ArrayAdapter<String> a = new android.widget.ArrayAdapter<>(
                this, R.layout.spinner_item, labels);
        a.setDropDownViewResource(R.layout.spinner_dropdown_item);
        sp.setAdapter(a);
        float cur = BaseActivity.fontScale(this);
        int idx = 0;
        for (int i = 0; i < vals.length; i++) if (Math.abs(vals[i] - cur) < 0.02f) idx = i;
        final int start = idx;
        sp.setSelection(idx);
        final boolean[] first = {true};
        sp.setOnItemSelectedListener(new android.widget.AdapterView.OnItemSelectedListener() {
            @Override public void onItemSelected(android.widget.AdapterView<?> p, android.view.View v, int pos, long id) {
                if (first[0]) { first[0] = false; return; }
                if (pos == start) return;
                BaseActivity.setFontScale(SettingsPage.this, vals[pos]);
                host.recreate();
            }
            @Override public void onNothingSelected(android.widget.AdapterView<?> p) { }
        });
    }

    private void bindNav() {
        int[] navs = {R.id.navRecord, R.id.navScreen, R.id.navBot, R.id.navTools};
        for (int i = 0; i < navs.length; i++) {
            final int idx = i;
            android.view.View n = root.findViewById(navs[i]);
            if (n != null) n.setOnClickListener(v -> showGroup(idx));
        }
        showGroup(0);
    }

    /** 倾角滑块：进度 0..80 对应 -40..+40 度；松手才写配置，避免拖动中反复重建 LUT */
    private void bindRollSlider(int seekId, int labelId, final String key) {
        android.widget.SeekBar sb = root.findViewById(seekId);
        final android.widget.TextView label = root.findViewById(labelId);
        if (sb == null) return;
        int def = key.endsWith("_l") ? 40 : -40;   // 实车调好的默认值
        int deg = Math.max(-40, Math.min(40,
                getSharedPreferences("ui", MODE_PRIVATE).getInt(key, def)));
        sb.setProgress(deg + 40);
        if (label != null) label.setText((deg > 0 ? "+" : "") + deg + "°");
        sb.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(android.widget.SeekBar bar, int progress, boolean fromUser) {
                int d = progress - 40;
                if (label != null) label.setText((d > 0 ? "+" : "") + d + "°");
                if (!fromUser) return;
                getSharedPreferences("ui", MODE_PRIVATE).edit().putInt(key, d).apply();
            }
            @Override public void onStartTrackingTouch(android.widget.SeekBar bar) { }
            @Override public void onStopTrackingTouch(android.widget.SeekBar bar) {
                save();
            }
        });
    }

    private void save() {
        // 补盲最短显示时长（本地偏好，daemon 不关心）
        getSharedPreferences("ui", MODE_PRIVATE).edit()
                .putInt("blind_min_ms", BLIND_MIN_MS[spBlindMin.getSelectedItemPosition()])
                .apply();
        // 让补盲服务用新时长（服务启动时读取）。
        // 注意：这里只能用 startService —— 设置页在前台，允许后台服务；
        // 用 startForegroundService 的话，stop→start 的竞态里服务来不及 startForeground，
        // 系统会判 RemoteServiceException 把进程杀掉（改设置就崩，2026-11-20 实车踩到）。
        if (BlindSpotService.enabled(this)) {
            try {
                stopService(new Intent(this, BlindSpotService.class));
                startService(new Intent(this, BlindSpotService.class));
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        int bitrate = BITRATES[spBitrate.getSelectedItemPosition()];
        int seg = SEGS[spSeg.getSelectedItemPosition()];
        boolean usbSelected = spStorage.getSelectedItemPosition() == 1;
        int max = MAXMB.length == spMax.getAdapter().getCount()
                ? MAXMB[spMax.getSelectedItemPosition()] : maxMbInternal;

        try {
            CONF.getParentFile().mkdirs();
            {
                int recMode = REC_MODES[spRecMode.getSelectedItemPosition()];
                int blindSize = BLIND_SIZES[spBlindSize.getSelectedItemPosition()];
                String content = "bitrate=" + bitrate + "\nblind_size=" + blindSize
                        + "\nblind_view=" + BLIND_VIEWS[spBlindView.getSelectedItemPosition()]
                        + "\nblind_pitch_l=" + (sbBlindPitchL.getProgress() - 60)
                        + "\nblind_pitch_r=" + (sbBlindPitchR.getProgress() - 60)
                + "\nblind_roll_l=" + (sbBlindRollL.getProgress() - 40)
                + "\nblind_roll_r=" + (sbBlindRollR.getProgress() - 40)
                        + "\nblind_yaw_l=" + (sbBlindYawL.getProgress() - 60)
                        + "\nblind_yaw_r=" + (sbBlindYawR.getProgress() - 60)
                        + "\nrec_mode=" + recMode
                        + "\nseg=" + seg + "\nmax_mb=" + max
                        + "\npark_hours=" + parkHoursNow()
                        + "\npaused=" + (recPaused ? 1 : 0)
                        + "\nwatermark=" + (cbWatermark.isChecked() ? 1 : 0)
                        + "\nevent=" + (cbEvent.isChecked() ? 1 : 0)
                        + "\nimpact_g=" + IMPACT_G[spImpact.getSelectedItemPosition()]
                        + "\nstorage=" + STORAGE_VALUES[spStorage.getSelectedItemPosition()]
                        + "\nemerg_pct=" + EMERG_PCT[spEmerg.getSelectedItemPosition()]
                        + "\nwm_vi_speed=" + (cbWmSpeed.isChecked() ? 1 : 0)
                        + "\nwm_vi_gear=" + (cbWmGear.isChecked() ? 1 : 0)
                        + "\nwm_vi_batt=" + (cbWmBatt.isChecked() ? 1 : 0)
                        + "\nwm_vi_fuel=" + (cbWmFuel.isChecked() ? 1 : 0)
                        + "\nwm_vi_temp=" + (cbWmTemp.isChecked() ? 1 : 0)
                        + "\nwm_vi_tire=" + (cbWmTire.isChecked() ? 1 : 0)
                        + "\nblind_ms=" + BLIND_MIN_MS[spBlindMin.getSelectedItemPosition()]
                        + "\nauto_tether=" + (getSharedPreferences("ui", MODE_PRIVATE)
                                .getBoolean("auto_tether_on", false) ? 1 : 0) + "\n";
                // 原子写 + 末尾 #sum 校验（daemon 读到半截会忽略，不会把 paused=1 弄丢）
                writeConf(content);
            }
            // 手动模式：暂停勾选 = 停止录制；不勾 = 开始录制（靠标记文件，daemon 每轮检查）
            File recOn = new File(getExternalFilesDir(null), "rec_on");
            int recMode = REC_MODES[spRecMode.getSelectedItemPosition()];
            try {
                if (recMode == 1) {
                    if (recPaused) {
                        if (recOn.exists()) recOn.delete();
                    } else if (!recOn.exists()) {
                        recOn.createNewFile();
                    }
                } else if (recOn.exists()) {
                    recOn.delete();   // 切回自动/D挡时清掉，避免下次切回手动立刻开录
                }
            } catch (Exception e) {
                android.util.Log.w("DashCamSettings", "rec_on toggle failed", e);
            }

            // 转向补盲开关（纯 App 侧功能，不需要写录制配置）
            getSharedPreferences("ui", MODE_PRIVATE).edit()
                    .putBoolean("blind", cbBlind.isChecked()).apply();

            getSharedPreferences("ui", MODE_PRIVATE).edit()
                    .putInt("blind_size", BLIND_SIZES[spBlindSize.getSelectedItemPosition()]).apply();
            getSharedPreferences("ui", MODE_PRIVATE).edit()
                    .putInt("blind_rot", BLIND_ROTS[spBlindRot.getSelectedItemPosition()]).apply();
            // 窗口尺寸变了：重启补盲服务让它按新尺寸创建
            try {
                stopService(new Intent(this, BlindSpotService.class));
                if (cbBlind.isChecked()) startService(new Intent(this, BlindSpotService.class));
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }

            initialSnapshot = snapshot();
            Toast.makeText(this, "已保存，约 2 秒内生效", Toast.LENGTH_SHORT).show();
            if (cbBlind.isChecked() && !android.provider.Settings.canDrawOverlays(this)) {
                pendingBlindPerm = true;
                new android.app.AlertDialog.Builder(this)
                        .setTitle("需要悬浮窗权限")
                        .setMessage("转向补盲要在其它应用上层显示画面，请允许「显示在其他应用上层」。")
                        .setPositiveButton("去授权", (d, w) -> {
                            try {
                                startActivity(new android.content.Intent(
                                        android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                                        android.net.Uri.parse("package:" + getPackageName())));
                            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
                        })
                        .setNegativeButton("稍后", (d, w) -> pendingBlindPerm = false)
                        .show();
            } else if (cbBlind.isChecked()) {
                // 注意：不要在这里"每次保存都 apply()" —— 自动保存每 700ms 一次，
                // 会反复 startForegroundService，onStartCommand 来不及 startForeground，
                // 系统直接判 RemoteServiceException 把进程杀掉（改设置就把设置页崩掉）。
                // 补盲服务的启停交给下面的开关监听。
            }
        } catch (Exception e) {
            android.util.Log.e("DashCamSettings", "save failed", e);
            Toast.makeText(this, "保存失败：" + e.getMessage(), Toast.LENGTH_LONG).show();
        }
    }

}
