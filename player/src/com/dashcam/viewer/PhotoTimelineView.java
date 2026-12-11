package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.util.AttributeSet;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.View;
import android.widget.Scroller;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * 苹果相册「图库」效果：全宽平铺缩略图 + 顶部标题/日期区间。
 * 双指缩放切换范围：年（全年）→ 月（当月）→ 日（当天）；双击某张进入当天。
 */
public class PhotoTimelineView extends View {
    public interface Callback {
        /** 返回已缓存的缩略图；没有就顺手发起加载，加载完调 {@link #onThumbLoaded()} */
        Bitmap thumb(Remote.Seg seg, String ch);
        void onOpenSegment(Remote.Seg seg);
    }

    private static final int LV_YEAR = 0;
    private static final int LV_MONTH = 1;
    private static final int LV_DAY = 2;
    private static final int HEADER_H = 96;

    private final Paint bg = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint card = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint title = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint sub = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint label = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint scrim = new Paint(Paint.ANTI_ALIAS_FLAG);

    private TimelineBuckets buckets;
    private Callback cb;
    private final List<Cell> cells = new ArrayList<>();

    private int level = LV_YEAR;
    private int year;
    private int month;
    private long dayStartMs;
    private float scrollY;
    private float tile;
    private int columns = 7;
    private final Scroller scroller;
    private final GestureDetector gestures;
    private final ScaleGestureDetector pinch;
    private boolean zoomHandled;
    private float pinchStartSpan;
    private boolean thumbInvalidatePosted;

    private static final class Cell {
        String prefix;
        Remote.Seg seg;
        long timeMs;
        String timeLabel;
    }

    public PhotoTimelineView(Context c) { this(c, null); }

    public PhotoTimelineView(Context c, AttributeSet a) {
        super(c, a);
        setFocusable(true);
        scroller = new Scroller(c);
        gestures = new GestureDetector(c, new GestureDetector.SimpleOnGestureListener() {
            @Override public boolean onDown(MotionEvent e) {
                if (!scroller.isFinished()) scroller.abortAnimation();
                return true;
            }
            @Override public boolean onScroll(MotionEvent e1, MotionEvent e2, float dx, float dy) {
                if (pinch.isInProgress()) return false;
                scrollY = clamp(scrollY + dy);
                invalidate();
                return true;
            }
            @Override public boolean onFling(MotionEvent e1, MotionEvent e2, float vx, float vy) {
                if (pinch.isInProgress()) return false;
                scroller.fling(0, (int) scrollY, 0, (int) -vy,
                        0, 0, Integer.MIN_VALUE, Integer.MAX_VALUE);
                invalidate();
                return true;
            }
            @Override public boolean onSingleTapUp(MotionEvent e) {
                Cell c = cellAt(e.getX(), e.getY());
                if (c != null && c.seg != null && cb != null) cb.onOpenSegment(c.seg);
                return true;
            }
            @Override public boolean onDoubleTap(MotionEvent e) {
                return false;      // 单击直接回放；层级只用双指缩放
            }
        });
        pinch = new ScaleGestureDetector(c, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override public boolean onScaleBegin(ScaleGestureDetector d) {
                zoomHandled = false;
                pinchStartSpan = Math.max(1f, d.getCurrentSpan());
                return true;
            }
            @Override public boolean onScale(ScaleGestureDetector d) {
                if (zoomHandled) return true;
                float span = d.getCurrentSpan();
                if (span <= 0 || pinchStartSpan <= 0) return true;
                float ratio = span / pinchStartSpan;   // 本次手势累计拉伸比例
                if (ratio > 1.15f) {
                    zoomHandled = true;
                    zoomIn();
                } else if (ratio < 0.87f) {
                    zoomHandled = true;
                    zoomOut();
                }
                return true;
            }
        });
    }

    public void setData(TimelineBuckets b, Callback c) {
        buckets = b;
        cb = c;
        Calendar cal = Calendar.getInstance();
        year = cal.get(Calendar.YEAR);
        month = cal.get(Calendar.MONTH) + 1;
        dayStartMs = TimelineBuckets.dayStart(cal.getTimeInMillis());
        if (b != null) {
            for (TimelineBuckets.YearBucket y : b.years) { year = y.year; break; }
            for (String k : b.days.keySet()) {
                if (k.startsWith(String.valueOf(year)) && k.length() >= 6) {
                    int mm = Integer.parseInt(k.substring(4, 6));
                    if (mm > month) month = mm;
                }
            }
        }
        level = LV_YEAR;
        scrollY = 0;
        rebuild();
        post(this::scrollToLatest);
    }

    private void rebuild() {
        cells.clear();
        if (buckets == null) { invalidate(); return; }
        columns = level == LV_YEAR ? 20 : level == LV_MONTH ? 16 : 10;
        String mk = String.format(Locale.US, "%04d%02d", year, month);
        String dk = new SimpleDateFormat("yyyyMMdd", Locale.US).format(new Date(dayStartMs));
        for (Map.Entry<String, TimelineBuckets.DayBucket> e : buckets.days.entrySet()) {
            String key = e.getKey();
            // 日视图也保持连续时间轴：不再只筛选中那一天，前后日继续接上。
            if (level != LV_DAY && !key.startsWith(String.valueOf(year))) continue;
            if (level == LV_MONTH && !key.startsWith(mk)) continue;
            for (Remote.Seg sg : e.getValue().segs) {
                Cell c = new Cell();
                c.seg = sg;
                c.prefix = sg.prefix;
                c.timeMs = TimelineBuckets.prefixToMs(sg.prefix);
                c.timeLabel = new SimpleDateFormat("HH:mm", Locale.US).format(new Date(c.timeMs));
                cells.add(c);
            }
        }
        // 正序：旧 → 新，最新落在右下
        cells.sort((a, b) -> Long.compare(a.timeMs, b.timeMs));
        scrollY = 0;
        invalidate();
    }

    private void scrollToTime(long timeMs) {
        pendingScrollToMs = timeMs;
        applyScrollToTime();
    }

    /** 首次布局前 getWidth()/tile() 还是 0，滚动要等拿到尺寸再做（否则会停在第一行） */
    private void applyScrollToTime() {
        if (pendingScrollToMs <= 0 || getWidth() <= 0 || getHeight() <= 0) return;
        long timeMs = pendingScrollToMs;
        pendingScrollToMs = -1;
        int idx = 0;
        for (int i = 0; i < cells.size(); i++) {
            if (cells.get(i).timeMs >= timeMs) { idx = i; break; }
            idx = i + 1;
        }
        int row = idx / Math.max(1, columns);
        scrollY = clamp(HEADER_H + row * tile() - getHeight() / 3f);
        invalidate();
    }

    private float tile() {
        return getWidth() / (float) columns;
    }

    private float contentHeight() {
        int rows = (cells.size() + columns - 1) / columns;
        return HEADER_H + rows * tile();
    }

    private float clamp(float y) {
        return Math.max(0, Math.min(Math.max(0, contentHeight() - getHeight()), y));
    }

    @Override
    protected void onDraw(Canvas canvas) {
        bg.setColor(0xFF0B0C0F);
        canvas.drawRect(0, 0, getWidth(), getHeight(), bg);
        // 顶部独立日期区，不铺缩略图，避免挡住第一行
        canvas.drawRect(0, 0, getWidth(), HEADER_H, bg);

        tile = tile();
        int rows = (cells.size() + columns - 1) / columns;
        int first = Math.max(0, (int) (scrollY / tile));
        int last = Math.min(rows - 1, (int) ((scrollY + getHeight() - HEADER_H) / tile) + 1);
        card.setColor(0xFF1B1D22);
        label.setColor(Color.WHITE);
        label.setFakeBoldText(false);
        Rect src = new Rect();
        Rect dst = new Rect();
        canvas.save();
        canvas.clipRect(0, HEADER_H, getWidth(), getHeight());
        for (int r = first; r <= last; r++) {
            for (int c = 0; c < columns; c++) {
                int i = r * columns + c;
                if (i >= cells.size()) break;
                Cell cell = cells.get(i);
                float x = c * tile;
                float y = HEADER_H + r * tile - scrollY;
                float right = x + tile - 1;
                float bottom = y + tile - 1;
                canvas.drawRect(x, y, right, bottom, card);
                // 相册格子统一用前视缩略图（和首页时间轴同一份缓存，不额外占空间）
                Bitmap bm = cell.seg != null && cb != null ? cb.thumb(cell.seg, "front") : null;
                if (bm != null) {
                    // center-crop，铺满方块
                    int w = bm.getWidth(), h = bm.getHeight();
                    int side = Math.min(w, h);
                    src.set((w - side) / 2, (h - side) / 2,
                            (w + side) / 2, (h + side) / 2);
                    dst.set((int) x, (int) y, (int) right, (int) bottom);
                    canvas.drawBitmap(bm, src, dst, null);
                }
                if (cell.timeLabel != null) {
                    float ts = Math.max(11f, Math.min(tile * 0.17f, 18f));
                    label.setTextSize(ts);
                    float barH = Math.max(16f, tile * 0.22f);
                    scrim.setColor(0x99000000);
                    canvas.drawRect(x, y + tile - barH, right, y + tile, scrim);
                    canvas.drawText(cell.timeLabel, x + 4, y + tile - 4, label);
                }
            }
        }
        canvas.restore();
        if (cells.isEmpty()) {
            sub.setTextSize(getWidth() * 0.02f);
            canvas.drawText("这个时间段没有录像", 28, HEADER_H + 40, sub);
        }

        // 日期区最后画，独立于缩略图
        title.setColor(Color.WHITE);
        title.setFakeBoldText(true);
        title.setTextSize(getWidth() * 0.024f);
        canvas.drawText(rangeText(), 28, 66, title);
    }

    private String rangeText() {
        if (cells.isEmpty()) {
            if (level == LV_YEAR) return year + " 年";
            if (level == LV_MONTH) return year + " 年 " + month + " 月";
            return new SimpleDateFormat("yyyy年M月d日", Locale.CHINA).format(new Date(dayStartMs));
        }
        // 只统计当前屏幕可见的格子，滚动时日期跟着变
        float t = tile();
        int firstRow = Math.max(0, (int) (scrollY / t));
        int lastRow = Math.min((cells.size() + columns - 1) / columns - 1,
                (int) ((scrollY + getHeight() - HEADER_H) / t));
        int from = firstRow * columns;
        int to = Math.min(cells.size() - 1, (lastRow + 1) * columns - 1);
        long a = Long.MAX_VALUE, b = Long.MIN_VALUE;
        for (int i = from; i <= to; i++) {
            a = Math.min(a, cells.get(i).timeMs);
            b = Math.max(b, cells.get(i).timeMs);
        }
        SimpleDateFormat full = new SimpleDateFormat("yyyy年M月d日", Locale.CHINA);
        SimpleDateFormat md = new SimpleDateFormat("M月d日", Locale.CHINA);
        if (TimelineBuckets.dayKey(a).equals(TimelineBuckets.dayKey(b))) {
            return full.format(new Date(a));
        }
        return full.format(new Date(a)) + " – " + md.format(new Date(b));
    }

    private Cell cellAt(float x, float y) {
        if (y < HEADER_H) return null;   // 顶部日期区不参与播放点击
        int c = (int) (x / tile());
        int r = (int) ((y + scrollY - HEADER_H) / tile());
        if (c < 0 || c >= columns || r < 0) return null;
        int i = r * columns + c;
        return i >= 0 && i < cells.size() ? cells.get(i) : null;
    }

    private void zoomIn() {
        if (level == LV_YEAR) {
            // 进入当前屏幕中间那张所在的月份
            Cell c = cellAt(getWidth() / 2f, HEADER_H + (getHeight() - HEADER_H) / 2f);
            long t = c != null ? c.timeMs : System.currentTimeMillis();
            Calendar cal = Calendar.getInstance();
            cal.setTimeInMillis(t);
            year = cal.get(Calendar.YEAR);
            month = cal.get(Calendar.MONTH) + 1;
            level = LV_MONTH;
            rebuild();
        } else if (level == LV_MONTH) {
            Cell c = cellAt(getWidth() / 2f, HEADER_H + (getHeight() - HEADER_H) / 2f);
            long t = c != null ? c.timeMs : System.currentTimeMillis();
            Calendar cal = Calendar.getInstance();
            cal.setTimeInMillis(t);
            dayStartMs = TimelineBuckets.dayStart(t);
            level = LV_DAY;
            rebuild();
            post(() -> scrollToTime(dayStartMs));
        }
    }

    private void zoomOut() {
        if (level == LV_DAY) { level = LV_MONTH; rebuild(); }
        else if (level == LV_MONTH) { level = LV_YEAR; rebuild(); }
    }

    public void setLevel(int l) {
        if (l == LV_YEAR) {
            level = LV_YEAR;
        } else if (l == LV_MONTH) {
            if (cells.isEmpty()) {
                Calendar c = Calendar.getInstance();
                year = c.get(Calendar.YEAR);
                month = c.get(Calendar.MONTH) + 1;
            } else if (level == LV_YEAR) {
                Calendar c = Calendar.getInstance();
                c.setTimeInMillis(cells.get(cells.size() - 1).timeMs);  // 最新月份
                year = c.get(Calendar.YEAR);
                month = c.get(Calendar.MONTH) + 1;
            }
            level = LV_MONTH;
        } else {
            if (!cells.isEmpty()) {
                Calendar c = Calendar.getInstance();
                c.setTimeInMillis(cells.get(cells.size() - 1).timeMs);  // 最新一天
                year = c.get(Calendar.YEAR);
                month = c.get(Calendar.MONTH) + 1;
                dayStartMs = TimelineBuckets.dayStart(cells.get(cells.size() - 1).timeMs);
            }
            level = LV_DAY;
        }
        scrollY = 0;
        rebuild();
        if (l == LV_DAY) post(() -> scrollToTime(dayStartMs));
    }

    private boolean pendingScrollLatest;
    private long pendingScrollToMs = -1;

    private void scrollToLatest() {
        pendingScrollLatest = true;
        applyScrollLatest();
    }

    private void applyScrollLatest() {
        if (!pendingScrollLatest || getWidth() <= 0 || getHeight() <= 0) return;
        pendingScrollLatest = false;
        scrollY = Math.max(0, contentHeight() - getHeight());
        invalidate();
    }

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        super.onSizeChanged(w, h, ow, oh);
        if (pendingScrollLatest) post(this::applyScrollLatest);
        if (pendingScrollToMs > 0) post(this::applyScrollToTime);
    }

    /** 缩略图加载完成后合并重绘，避免几十张图各自 invalidate 造成闪烁 */
    public void onThumbLoaded() {
        if (thumbInvalidatePosted) return;
        thumbInvalidatePosted = true;
        postDelayed(() -> {
            thumbInvalidatePosted = false;
            invalidate();
        }, 200);
    }

    public boolean back() {
        if (level == LV_DAY) { level = LV_MONTH; rebuild(); return true; }
        if (level == LV_MONTH) { level = LV_YEAR; rebuild(); return true; }
        return false;
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        pinch.onTouchEvent(e);
        if (!pinch.isInProgress()) gestures.onTouchEvent(e);
        if (e.getActionMasked() == MotionEvent.ACTION_UP) performClick();
        return true;
    }

    @Override public boolean performClick() { return super.performClick(); }

    @Override
    public void computeScroll() {
        if (scroller.computeScrollOffset()) {
            scrollY = clamp(scroller.getCurrY());
            invalidate();
        }
    }
}
