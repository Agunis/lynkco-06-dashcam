package com.dashcam.viewer;

import android.app.Dialog;
import android.content.Context;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.view.Gravity;
import android.view.ViewGroup;
import android.view.Window;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.util.Calendar;
import java.util.Locale;

/**
 * 日历选择：点日期直接出日历，支持"单日期"和"区间日期"。
 *
 * - 第一次点某天 = 开始，第二次点 = 结束（早于开始会自动交换），再点 = 重新开始；
 * - 同一天点两次 = 只看这一天；
 * - 点顶部「2026年11月」→ 切到**月份选择**，点月份回到该月的日视图；
 * - ‹ › 换月/换年，右上角「今天」。
 */
class DateRangeDialog extends Dialog {

    interface OnPick {
        /** [startMs, endMs)，endMs 是最后一天的次日 0 点 */
        void onPick(long startMs, long endMs);
    }

    private static final int MODE_DAY = 0, MODE_MONTH = 1;

    private final Calendar shown = Calendar.getInstance();
    private Long start, end;
    private final OnPick onPick;
    private int mode = MODE_DAY;
    private TextView title;
    private LinearLayout grid;
    private float dp;

    DateRangeDialog(Context c, long startMs, long endMs, OnPick p) {
        super(c);
        this.onPick = p;
        this.start = dayStart(startMs);
        this.end = endMs > startMs ? dayStart(endMs - 1) : dayStart(startMs);
        shown.setTimeInMillis(this.start);
        shown.set(Calendar.DAY_OF_MONTH, 1);
        build();
    }

    private static long dayStart(long ms) {
        Calendar c = Calendar.getInstance();
        c.setTimeInMillis(ms);
        c.set(Calendar.HOUR_OF_DAY, 0);
        c.set(Calendar.MINUTE, 0);
        c.set(Calendar.SECOND, 0);
        c.set(Calendar.MILLISECOND, 0);
        return c.getTimeInMillis();
    }

    private void build() {
        dp = getContext().getResources().getDisplayMetrics().density;

        LinearLayout root = new LinearLayout(getContext());
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding((int) (22 * dp), (int) (16 * dp), (int) (22 * dp), (int) (12 * dp));
        root.setBackgroundColor(0xFFF7F8FA);

        // 顶栏：‹ 标题 ›   今天
        LinearLayout bar = new LinearLayout(getContext());
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);

        Button prev = navBtn("‹");
        prev.setOnClickListener(v -> {
            if (mode == MODE_DAY) shown.add(Calendar.MONTH, -1);
            else shown.add(Calendar.YEAR, -1);
            refresh();
        });
        title = new TextView(getContext());
        title.setTextSize(20);
        title.setTextColor(0xFF111418);
        title.setGravity(Gravity.CENTER);
        title.setPadding((int) (8 * dp), (int) (6 * dp), (int) (8 * dp), (int) (6 * dp));
        // 点标题 → 月份选择（再点回到日视图）
        title.setOnClickListener(v -> {
            mode = (mode == MODE_DAY) ? MODE_MONTH : MODE_DAY;
            refresh();
        });
        LinearLayout.LayoutParams tp = new LinearLayout.LayoutParams(
                0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        Button next = navBtn("›");
        next.setOnClickListener(v -> {
            if (mode == MODE_DAY) shown.add(Calendar.MONTH, 1);
            else shown.add(Calendar.YEAR, 1);
            refresh();
        });
        Button today = navBtn("今天");
        today.setTextSize(15);
        today.setOnClickListener(v -> {
            long now = System.currentTimeMillis();
            shown.setTimeInMillis(now);
            shown.set(Calendar.DAY_OF_MONTH, 1);
            mode = MODE_DAY;
            start = dayStart(now);      // "今天"= 直接选中今天这一整天
            end = start;
            refresh();
        });
        bar.addView(prev);
        bar.addView(title, tp);
        bar.addView(next);
        bar.addView(today);
        root.addView(bar);

        grid = new LinearLayout(getContext());
        grid.setOrientation(LinearLayout.VERTICAL);
        grid.setPadding(0, (int) (8 * dp), 0, (int) (8 * dp));
        root.addView(grid);

        LinearLayout foot = new LinearLayout(getContext());
        foot.setOrientation(LinearLayout.HORIZONTAL);
        foot.setGravity(Gravity.END);
        Button cancel = navBtn("取消");
        cancel.setTextSize(16);
        cancel.setOnClickListener(v -> dismiss());
        Button ok = navBtn("查看");
        ok.setTextSize(16);
        ok.setTextColor(0xFF007AFF);
        ok.setOnClickListener(v -> {
            if (onPick != null) {
                // 只点了一天（end 还是 null）→ 当单日期处理；一天都没点 → 用今天
                long a = start != null ? start : dayStart(System.currentTimeMillis());
                long b = end != null ? end : a;
                long lo = Math.min(a, b);
                long hi = Math.max(a, b);
                onPick.onPick(lo, hi + 24L * 3600 * 1000);
            }
            dismiss();
        });
        foot.addView(cancel);
        foot.addView(ok);
        root.addView(foot);

        setContentView(root);
        Window w = getWindow();
        if (w != null) {
            // 固定宽度：七列必须能排在同一行（31 号不能再掉到单独一行）
            w.setLayout((int) (520 * dp), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
        refresh();
    }

    private Button navBtn(String text) {
        Button b = new Button(getContext());
        b.setText(text);
        b.setAllCaps(false);
        b.setTextSize(19);
        b.setTextColor(0xFF007AFF);
        b.setBackgroundColor(Color.TRANSPARENT);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding((int) (12 * dp), 0, (int) (12 * dp), 0);
        return b;
    }

    private void refresh() {
        if (mode == MODE_MONTH) {
            title.setText(shown.get(Calendar.YEAR) + "年");
            buildMonthGrid();
        } else {
            title.setText(String.format(Locale.CHINA, "%d年%d月",
                    shown.get(Calendar.YEAR), shown.get(Calendar.MONTH) + 1));
            buildDayGrid();
        }
    }

    /** 月份选择：3 列 × 4 行 */
    private void buildMonthGrid() {
        grid.removeAllViews();
        LinearLayout row = null;
        for (int m = 0; m < 12; m++) {
            if (m % 3 == 0) {
                row = newRow();
                grid.addView(row);
            }
            final int month = m;
            TextView t = new TextView(getContext());
            t.setText((m + 1) + "月");
            t.setGravity(Gravity.CENTER);
            t.setTextSize(17);
            t.setTextColor(0xFF111418);
            boolean cur = shown.get(Calendar.MONTH) == m;
            GradientDrawable bg = new GradientDrawable();
            bg.setCornerRadius(10 * dp);
            bg.setColor(cur ? 0x33007AFF : Color.TRANSPARENT);
            t.setBackground(bg);
            t.setOnClickListener(v -> {
                shown.set(Calendar.MONTH, month);
                shown.set(Calendar.DAY_OF_MONTH, 1);
                mode = MODE_DAY;
                refresh();
            });
            row.addView(t, new LinearLayout.LayoutParams(0, (int) (56 * dp), 1f));
        }
    }

    private void buildDayGrid() {
        grid.removeAllViews();

        LinearLayout head = newRow();
        String[] wd = {"日", "一", "二", "三", "四", "五", "六"};
        for (String w : wd) {
            TextView t = new TextView(getContext());
            t.setText(w);
            t.setTextSize(13);
            t.setTextColor(0xFF8A94A6);
            t.setGravity(Gravity.CENTER);
            head.addView(t, new LinearLayout.LayoutParams(0,
                    ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        }
        grid.addView(head);

        Calendar c = (Calendar) shown.clone();
        c.set(Calendar.DAY_OF_MONTH, 1);
        int firstDow = c.get(Calendar.DAY_OF_WEEK) - 1;
        int maxDay = c.getActualMaximum(Calendar.DAY_OF_MONTH);

        LinearLayout row = newRow();
        grid.addView(row);
        int col = 0;
        for (int i = 0; i < firstDow; i++) {
            row.addView(cell("", 0), cellParams());
            col++;
        }
        for (int day = 1; day <= maxDay; day++) {
            if (col == 7) {
                row = newRow();
                grid.addView(row);
                col = 0;
            }
            final long dayMs = dayStart(c.getTimeInMillis());
            row.addView(cell(String.valueOf(day), dayMs), cellParams());
            col++;
            c.add(Calendar.DAY_OF_MONTH, 1);
        }
    }

    private LinearLayout newRow() {
        LinearLayout r = new LinearLayout(getContext());
        r.setOrientation(LinearLayout.HORIZONTAL);
        return r;
    }

    private LinearLayout.LayoutParams cellParams() {
        return new LinearLayout.LayoutParams(0, (int) (46 * dp), 1f);
    }

    private TextView cell(String text, long dayMs) {
        TextView t = new TextView(getContext());
        t.setText(text);
        t.setGravity(Gravity.CENTER);
        t.setTextSize(16);
        t.setTextColor(0xFF111418);
        if (text.isEmpty()) return t;

        boolean isStart = start != null && dayMs == start;
        boolean isEnd = end != null && dayMs == end;
        boolean inRange = start != null && end != null
                && dayMs >= Math.min(start, end) && dayMs <= Math.max(start, end);
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(10 * dp);
        if (isStart || isEnd) {
            bg.setColor(0xFF007AFF);
            t.setTextColor(Color.WHITE);
        } else if (inRange) {
            bg.setColor(0x33007AFF);
        } else {
            bg.setColor(Color.TRANSPARENT);
        }
        t.setBackground(bg);
        t.setOnClickListener(v -> {
            if (start == null || (start != null && end != null)) {
                start = dayMs;
                end = null;
            } else if (dayMs < start) {
                end = start;
                start = dayMs;
            } else {
                end = dayMs;
            }
            refresh();
        });
        return t;
    }
}
