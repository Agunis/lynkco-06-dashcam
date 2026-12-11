package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.util.AttributeSet;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.View;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * 时间轴：**网格流式布局**（按时间排序、一格一段、横向流式排列）。
 *
 * 设计要点（2026-11-21 重构）：
 * - 位置只由"第几格"决定：x(i) = i × (格宽 + 间距) - scrollX，不再按真实时间比例排布；
 * - **双指缩放只改格宽，格高固定**（不是整体等比缩放）；
 * - 只有一种渲染方式：不再有"条码 / 胶片条"两套模式，
 *   所以缩放过程中不会出现"到某个阈值一部分格子消失、换成另一批固定宽度格子"的跳变；
 * - 每段都画（不采样），缩略图拿不到就画纯色块。
 */
public class TimelineView extends View {
    public static final class Seg {
        public long startMs;
        public long durMs;
        public boolean emergency;
        public boolean recording;
        public String prefix;
        /** 真实开始时间（网格模式下用于显示时间文字） */
        public long realStartMs;
    }

    public interface OnSelectionDone {
        void onSelection(long startMs, long endMs, List<Seg> segs);
    }

    public interface ThumbProvider {
        Bitmap thumbFor(Seg seg);
    }

    /** 视口变化（拖动/缩放） */
    public interface OnViewportChanged {
        void onViewportChanged();
    }

    public interface OnBlankLongPress {
        void onBlankLongPress();
    }

    public interface OnUserZoom { void onUserZoom(float cellW); }

    public interface OnBlankDoubleTap {
        void onBlankDoubleTap();
    }

    public interface OnSegSelected {
        void onSelected(int index, Seg seg);
        void onActivated(int index, Seg seg);   // 双击 = 播放
    }

    public interface OnCursorChanged {
        void onCursor(Seg seg);                 // null = 游标处没有分段
    }

    // ---------------- 几何参数 ----------------
    private static final float MIN_CELL_W = 10f;     // dp，缩到最小
    private static final float MAX_CELL_W = 220f;    // dp，放到最大
    private static final float CELL_H = 96f;         // dp，**固定高度**
    private static final float GAP = 2f;             // dp

    private final List<Seg> segs = new ArrayList<>();
    private float cellW;         // px，当前格宽（缩放只改这个）
    private float cellH;         // px，固定
    private float gap;           // px
    private float scrollX;       // px
    private int selected = -1;
    private float cursorX = -1;  // 游标位置（px）

    // 触摸透镜：手指按在哪，附近的格子就以那里为中心"鼓"起来
    private float lensX = -1;      // 透镜中心（px）
    private float lensK = 0f;      // 透镜强度 0..1（抬起后回弹到 0）
    private android.animation.ValueAnimator lensAnim;

    private final Paint capsulePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint emerPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint recPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint selPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint labelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint cursorPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint cursorShadow = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint handlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint thumbPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final RectF rect = new RectF();
    private final Rect srcI = new Rect();
    private final Rect dstI = new Rect();
    private final Path clip = new Path();
    private final Path cardClip = new Path();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final java.text.SimpleDateFormat hm =
            new java.text.SimpleDateFormat("HH:mm", Locale.US);

    private ScaleGestureDetector scale;
    private GestureDetector gestures;
    private OnSegSelected listener;
    private OnBlankDoubleTap blankListener;
    private OnUserZoom userZoomListener;
    private OnBlankLongPress blankLongListener;
    private OnViewportChanged viewportListener;
    private OnCursorChanged cursorListener;
    private OnSelectionDone selListener;
    private ThumbProvider thumbs;

    // 手势状态
    private boolean dragging;
    private boolean selecting;
    private int selFrom = -1, selTo = -1;
    private float lastTwoX = -1;
    private float downX, downY;
    private long downMs;
    private long lastTapMs;

    public TimelineView(Context c) { this(c, null); }

    public TimelineView(Context c, AttributeSet a) {
        super(c, a);
        float d = getResources().getDisplayMetrics().density;
        cellW = 72f * d;
        cellH = CELL_H * d;
        gap = GAP * d;

        capsulePaint.setColor(0xFF3A4454);
        emerPaint.setColor(0xE6FF9F0A);
        recPaint.setColor(0xFF30D158);
        selPaint.setColor(0xFFFFFFFF);
        selPaint.setStyle(Paint.Style.STROKE);
        selPaint.setStrokeWidth(2f * d);
        handlePaint.setColor(0xFFFFFFFF);
        labelPaint.setColor(0xFF8A8F98);
        labelPaint.setTextSize(12f * d);
        cursorPaint.setColor(0xFFFFFFFF);
        cursorPaint.setStrokeWidth(2f * d);
        cursorShadow.setColor(0xCC000000);
        cursorShadow.setStrokeWidth(5f * d);

        scale = new ScaleGestureDetector(c, new ScaleGestureDetector.SimpleOnScaleGestureListener() {
            @Override
            public boolean onScale(ScaleGestureDetector d2) {
                // 缩放只改格宽；以手指焦点下的"内容点"为锚，视觉上不跑
                float f = d2.getFocusX() + scrollX;
                int idx = indexAtContent(f);
                float frac = idx >= 0 ? (f - idx * step()) / step() : 0f;
                cellW = clampCell(cellW * d2.getScaleFactor());   // 张开手指 = 变大（原来写反了）
                if (idx >= 0) scrollX = clampScroll(idx * step() + frac * step() - d2.getFocusX());
                if (userZoomListener != null) userZoomListener.onUserZoom(cellW);
                invalidate();
                notifyViewport();
                return true;
            }
        });
        gestures = new GestureDetector(c, new GestureDetector.SimpleOnGestureListener() {
            @Override
            public void onLongPress(MotionEvent e) {
                int i = indexAtContent(e.getX() + scrollX);
                if (i < 0) {
                    if (blankLongListener != null) blankLongListener.onBlankLongPress();
                    return;
                }
                selecting = true;
                selFrom = i;
                selTo = i;
                invalidate();
            }

            @Override
            public boolean onDoubleTap(MotionEvent e) {
                int i = indexAtContent(e.getX() + scrollX);
                if (i >= 0) {
                    selected = i;
                    cursorX = cellX(i) + cellW / 2f;
                    if (listener != null) listener.onActivated(i, segs.get(i));
                    invalidate();
                } else if (blankListener != null) {
                    blankListener.onBlankDoubleTap();
                }
                return true;
            }

            @Override
            public boolean onSingleTapUp(MotionEvent e) {
                int i = indexAtContent(e.getX() + scrollX);
                if (i >= 0) {
                    clearSelection();
                    selected = i;
                    cursorX = cellX(i) + cellW / 2f;
                    if (cursorListener != null) cursorListener.onCursor(segs.get(i));
                    if (listener != null) listener.onSelected(i, segs.get(i));
                    invalidate();
                } else {
                    cursorX = e.getX();
                    if (cursorListener != null) cursorListener.onCursor(null);
                    invalidate();
                }
                return true;
            }
        });
    }

    // ---------------- 基础几何 ----------------
    private float dp(float v) { return v * getResources().getDisplayMetrics().density; }

    private float step() { return cellW + gap; }

    private float cellX(int i) { return i * step() - scrollX; }

    /** 内容坐标（已加 scrollX）→ 格子索引 */
    private int indexAtContent(float contentX) {
        if (segs.isEmpty()) return -1;
        int i = (int) Math.floor(contentX / step());
        if (i < 0 || i >= segs.size()) return -1;
        return i;
    }

    private float clampCell(float v) {
        return Math.max(dp(MIN_CELL_W), Math.min(dp(MAX_CELL_W), v));
    }

    private float clampScroll(float v) {
        float content = segs.size() * step();
        float max = Math.max(0, content - getWidth() + gap);
        return Math.max(0, Math.min(max, v));
    }

    private void notifyViewport() {
        if (viewportListener != null) viewportListener.onViewportChanged();
    }

    // ---------------- 外侧 API ----------------
    public void setListener(OnSegSelected l) { listener = l; }
    public void setOnBlankDoubleTap(OnBlankDoubleTap l) { blankListener = l; }
    public void setOnUserZoom(OnUserZoom l) { userZoomListener = l; }

    public void setOnBlankLongPress(OnBlankLongPress l) { blankLongListener = l; }
    public void setOnViewportChanged(OnViewportChanged l) { viewportListener = l; }
    public void setOnCursorChanged(OnCursorChanged l) { cursorListener = l; }
    public void setOnSelectionDone(OnSelectionDone l) { selListener = l; }
    public void setThumbProvider(ThumbProvider p) { thumbs = p; invalidate(); }

    /** 兼容旧接口：隐藏空白模式在网格布局里恒为"按时间排序紧排"，这里只留空实现 */
    public void setCompact(boolean v) { }

    public void setWindow(long startMs, long windowMs, List<Seg> list) { setDay(startMs, list); }

    public void setDay(long dayStartMs, List<Seg> list) {
        segs.clear();
        if (list != null) segs.addAll(list);
        selected = -1;
        cursorX = -1;
        scrollX = 0;
        invalidate();
        // 常显游标：数据加载后放到屏幕中间，之后一直保留
        post(() -> {
            if (cursorX >= 0 || segs.isEmpty()) return;
            int i = indexAtContent(scrollX + getWidth() / 2f);
            if (i < 0) i = segs.size() - 1;
            selected = i;
            cursorX = cellX(i) + cellW / 2f;
            if (cursorListener != null) cursorListener.onCursor(segs.get(i));
            if (listener != null) listener.onSelected(i, segs.get(i));
            invalidate();
        });
    }

    public float getViewportScrollX() { return scrollX; }

    /** 恢复视口：sx=scrollX，mpp=格宽（旧版本存的是 ms/px，值域不同但会被 clamp） */
    public void setViewport(float sx, float mpp) {
        if (mpp > 0) cellW = clampCell(mpp);
        scrollX = clampScroll(sx);
        invalidate();
    }

    public float getMsPerPx() { return cellW; }          // 现在表示"格宽 px"
    public void setMsPerPx(float v) {
        float anchor = scrollX + getWidth() / 2f;
        cellW = clampCell(v);
        scrollX = clampScroll(anchor - getWidth() / 2f);
        invalidate();
        notifyViewport();
    }

    public float maxZoomOut() { return dp(MAX_CELL_W); }
    public float minCellW() { return dp(MIN_CELL_W); }

    public void scrollByPx(float dx) {
        scrollX = clampScroll(scrollX + dx);
        invalidate();
        notifyViewport();
    }

    public int selectedIndex() { return selected; }

    public void clearSelection() {
        if (selFrom < 0 && selTo < 0) return;
        selFrom = -1;
        selTo = -1;
        selecting = false;
        invalidate();
    }

    /** 可视区第一个分段开始时间 */
    public long visibleStart() {
        int i = Math.max(0, (int) Math.floor(scrollX / step()));
        if (i >= segs.size()) return 0;
        Seg s = segs.get(i);
        return s.realStartMs > 0 ? s.realStartMs : s.startMs;
    }

    /** 可视区最后一个分段结束时间 */
    public long visibleEnd() {
        int i = Math.min(segs.size() - 1, (int) Math.ceil((scrollX + getWidth()) / step()));
        if (i < 0) return 0;
        Seg s = segs.get(i);
        long st = s.realStartMs > 0 ? s.realStartMs : s.startMs;
        return st + Math.max(1000, s.durMs);
    }

    public long realTimeAtCenter() {
        int i = indexAtContent(scrollX + getWidth() / 2f);
        if (i < 0) return visibleStart();
        Seg s = segs.get(i);
        return s.realStartMs > 0 ? s.realStartMs : s.startMs;
    }

    public List<Seg> segmentsBetween(long a, long b) {
        long lo = Math.min(a, b), hi = Math.max(a, b);
        List<Seg> out = new ArrayList<>();
        for (Seg s : segs) {
            long e = s.startMs + Math.max(1000, s.durMs);
            if (e > lo && s.startMs < hi) out.add(s);
        }
        return out;
    }

    /** 让 [startMs, endMs] 内的分段恰好铺满一屏 */
    public void fitRange(long startMs, long endMs) {
        int n = segmentsBetween(startMs, endMs).size();
        if (n <= 0) n = Math.max(1, segs.size());
        float w = Math.max(1, getWidth());
        float fit = (w - gap * (n - 1)) / n;
        cellW = clampCell(fit);
        int first = indexAt(startMs);
        scrollX = clampScroll(first >= 0 ? first * step() : 0);
        invalidate();
        notifyViewport();
    }

    public void fitWholeDay() { fitRange(0, Long.MAX_VALUE); }

    public void fitToSegments() { fitRange(0, Long.MAX_VALUE); }

    public void scrollToNow() {
        if (segs.isEmpty()) return;
        scrollX = clampScroll((segs.size() - 1) * step() - getWidth() + step());
        if (cursorX < 0) cursorX = getWidth() / 2f;
        // 滚到最右之后，把游标下那一段真正报出去。
        // 不然 setDay() 里"按旧 scrollX 取中间格"的回调会先设一次标题，
        // 滚动后标题/四路预览就停在旧分段上（表现为标题时间与游标位置不一致）。
        int i = indexAtContent(cursorX + scrollX);
        if (i < 0) i = segs.size() - 1;
        selected = i;
        if (cursorListener != null) cursorListener.onCursor(segs.get(i));
        if (listener != null) listener.onSelected(i, segs.get(i));
        invalidate();
        notifyViewport();
    }

    /** 时间轴滚到最右最新，但白色悬浮游标默认固定在屏幕中间 */
    public void focusLatest() {
        if (segs.isEmpty()) return;
        scrollX = clampScroll((segs.size() - 1) * step() - getWidth() + step());
        cursorX = getWidth() / 2f;
        int i = indexAtContent(cursorX + scrollX);
        if (i < 0) {
            // 中间落在空隙：找离中心最近的格子
            int best = 0;
            float bestD = Float.MAX_VALUE;
            for (int k = 0; k < segs.size(); k++) {
                float d = Math.abs(cellX(k) + cellW / 2f - cursorX);
                if (d < bestD) { bestD = d; best = k; }
            }
            i = best;
        }
        selected = i;
        cursorX = getWidth() / 2f;   // 默认固定在正中间
        if (cursorListener != null) cursorListener.onCursor(segs.get(i));
        if (listener != null) listener.onSelected(i, segs.get(i));
        invalidate();
        notifyViewport();
    }

    /** 让指定分段的格子回到游标下（重启恢复上次选中时用；位置按索引算，不受分段增减影响） */
    public boolean focusSegment(String prefix) {
        if (prefix == null) return false;
        if (getWidth() <= 0) {           // 还没布局：等一帧再定位
            post(() -> focusSegment(prefix));
            return false;
        }
        for (int i = 0; i < segs.size(); i++) {
            if (!prefix.equals(segs.get(i).prefix)) continue;
            selected = i;
            cursorX = getWidth() / 2f;
            scrollX = clampScroll(i * step() + cellW / 2f - cursorX);
            if (cursorListener != null) cursorListener.onCursor(segs.get(i));
            if (listener != null) listener.onSelected(i, segs.get(i));
            invalidate();
            notifyViewport();
            return true;
        }
        return false;
    }

    /** 时间 → 索引（找不到返回 -1） */
    private int indexAt(long t) {
        for (int i = 0; i < segs.size(); i++) {
            Seg s = segs.get(i);
            if (t >= s.startMs && t < s.startMs + Math.max(1000, s.durMs)) return i;
        }
        return -1;
    }

    // ---------------- 绘制 ----------------
    @Override
    protected void onDraw(Canvas c) {
        super.onDraw(c);
        int w = getWidth(), h = getHeight();
        float cy = h * 0.44f;
        float top = cy - cellH / 2f, bot = cy + cellH / 2f;
        int n = segs.size();

        int first = Math.max(0, (int) Math.floor(scrollX / step()));
        int last = Math.min(n - 1, (int) Math.ceil((scrollX + w) / step()));

        // 尺子附近放大：焦点是白色游标，不是手指
        float lensR = Math.max(dp(100), Math.min(dp(300), cellW * 5f));
        float focusX = cursorX >= 0 ? cursorX : lensX;
        float focusK = cursorX >= 0 ? 1f : lensK;

        // **累加布局**：格宽受透镜影响后，后面的格子整体往后推 ——
        // 这样手指按上去时整条带子会被"撑开"，而不是各自变大互相压住。
        // 内容裁剪到时间轴圆角卡片内，放大的缩略图也不能顶破白框
        cardClip.reset();
        cardClip.addRoundRect(new RectF(0, 0, w, h), dp(16), dp(16), Path.Direction.CW);
        c.save();
        c.clipPath(cardClip);

        float x = gap - scrollX;
        for (int i = 0; i < n; i++) {
            Seg s = segs.get(i);
            float lk = 0f;
            if (focusX >= 0 && focusK > 0.01f) {
                // 用"未变形"的位置算距离：否则格子变宽后位置自己往后跑，鼓包会被拉偏
                float cxFlat = i * step() - scrollX + cellW / 2f;
                float dd = Math.abs(cxFlat - focusX);
                lk = Math.max(0f, 1f - dd / lensR);
                lk = lk * lk * focusK;
            }
            float cw = cellW * (1f + 0.35f * lk);
            float chh = cellH * (1f + 0.65f * lk);
            if (lk > 0.30f) chh = Math.max(chh, dp(120));
            chh = Math.min(chh, h - dp(36));   // 给时间标签留位置，避免顶出卡片
            if (i == selected) cw = Math.min(dp(MAX_CELL_W) * 1.2f, cw * 1.06f);

            if (x + cw >= -dp(40) && x <= w + dp(40)) {
                rect.set(x, cy - chh / 2f, x + cw, cy + chh / 2f);
                Bitmap bmp = thumbs != null ? thumbs.thumbFor(s) : null;
                if (bmp != null) {
                    clip.reset();
                    clip.addRoundRect(rect, dp(8), dp(8), Path.Direction.CW);
                    c.save();
                    c.clipPath(clip);
                    float sc = Math.max(rect.width() / bmp.getWidth(), rect.height() / bmp.getHeight());
                    float dw = bmp.getWidth() * sc, dh = bmp.getHeight() * sc;
                    dstI.set(Math.round(rect.centerX() - dw / 2), Math.round(rect.centerY() - dh / 2),
                            Math.round(rect.centerX() + dw / 2), Math.round(rect.centerY() + dh / 2));
                    srcI.set(0, 0, bmp.getWidth(), bmp.getHeight());
                    c.drawBitmap(bmp, srcI, dstI, thumbPaint);
                    c.restore();
                } else {
                    Paint p = s.emergency ? emerPaint : (s.recording ? recPaint : capsulePaint);
                    c.drawRoundRect(rect, dp(8), dp(8), p);
                }
                if (s.emergency || s.recording) {
                    Paint p = s.emergency ? emerPaint : recPaint;
                    c.drawRect(rect.left, rect.bottom - dp(4), rect.right, rect.bottom, p);
                }
                if (i == selected) {
                    c.drawRoundRect(rect, dp(8), dp(8), selPaint);
                }

                if (cellW >= dp(56)) {
                    long t = s.realStartMs > 0 ? s.realStartMs : s.startMs;
                    c.drawText(hm.format(new java.util.Date(t)), rect.left + dp(4),
                            rect.bottom + dp(16), labelPaint);
                }
            }
            x += cw + gap;
        }

        // 长按选中的区间：按索引范围描边
        if (selFrom >= 0 && selTo >= 0) {
            int a = Math.min(selFrom, selTo), b = Math.max(selFrom, selTo);
            float x1 = cellX(a), x2 = cellX(b) + cellW;
            Paint band = new Paint(Paint.ANTI_ALIAS_FLAG);
            band.setColor(0x22307AFF);
            c.drawRoundRect(new RectF(x1 - dp(2), top - dp(6), x2 + dp(2), bot + dp(6)),
                    dp(10), dp(10), band);
            Paint edge = new Paint(Paint.ANTI_ALIAS_FLAG);
            edge.setColor(0xFF007AFF);
            edge.setStyle(Paint.Style.STROKE);
            edge.setStrokeWidth(dp(2));
            c.drawRoundRect(new RectF(x1 - dp(2), top - dp(6), x2 + dp(2), bot + dp(6)),
                    dp(10), dp(10), edge);
            Paint txt = new Paint(Paint.ANTI_ALIAS_FLAG);
            txt.setColor(0xFF007AFF);
            txt.setTextSize(dp(12));
            c.drawText((b - a + 1) + " 段", Math.max(x1, dp(8)), top - dp(10), txt);
        }
        c.restore();

        // 游标卡尺：白色竖线 + 顶部手柄，常显（松手后保留）
        if (cursorX >= 0) {
            float cx = Math.max(dp(1), Math.min(w - dp(1), cursorX));
            // 浅色卡片上白线会消失：先画深色描边，再叠白色主线
            c.drawLine(cx, 0, cx, h, cursorShadow);
            c.drawLine(cx, 0, cx, h, cursorPaint);
            rect.set(cx - dp(8), 0, cx + dp(8), dp(12));
            c.drawRoundRect(rect, dp(4), dp(4), cursorShadow);
            rect.set(cx - dp(6), dp(1), cx + dp(6), dp(10));
            c.drawRoundRect(rect, dp(3), dp(3), handlePaint);
        }
    }

    // ---------------- 手势 ----------------
    @Override
    public boolean onTouchEvent(MotionEvent e) {
        gestures.onTouchEvent(e);
        scale.onTouchEvent(e);

        // 惯性跑动中只要有手指按下，立刻停止惯性、接管手势
        if (flinging && e.getActionMasked() == MotionEvent.ACTION_DOWN) stopFling();

        if (e.getPointerCount() > 1) {
            dragging = false;
            state = ST_DRAG2;
            float f = (e.getX(0) + e.getX(1)) / 2f;
            if (e.getActionMasked() == MotionEvent.ACTION_POINTER_DOWN || lastTwoX < 0) {
                lastTwoX = f;
                velTwo.reset();
                velTwo.add(System.nanoTime(), f);
                lensX = f;                 // 双指时也以两指中点为形变中心
            } else if (e.getActionMasked() == MotionEvent.ACTION_MOVE) {
                long ns = System.nanoTime();
                velTwo.add(ns, f);
                float d = f - lastTwoX;
                if (Math.abs(d) > 0.5f) {
                    float maxS = maxScroll();
                    float nx = scrollX - d;
                    // 越界阻尼（rubber-band）
                    if (nx < 0) {
                        over = nx;
                        nx = 0;
                    } else if (nx > maxS) {
                        over = nx - maxS;
                        nx = maxS;
                    } else {
                        over = 0;
                    }
                    float damped = d;
                    if (over != 0 && Math.abs(over) > 1) damped = d * rubberFactor();
                    scrollX = Math.max(0, Math.min(maxS, scrollX - damped));
                    notifyViewport();
                }
                lastTwoX = f;
                lensX = f;                 // 拖动中：形变实时跟随
            }
            if (e.getActionMasked() == MotionEvent.ACTION_POINTER_UP
                    || e.getActionMasked() == MotionEvent.ACTION_UP
                    || e.getActionMasked() == MotionEvent.ACTION_CANCEL) {
                lastTwoX = -1;
                if (e.getPointerCount() == 2 && e.getActionMasked() == MotionEvent.ACTION_POINTER_UP) {
                    // 还剩一根手指：先把此刻的速度存下来 —— 最后一根手指往往过一两百毫秒才抬起，
                    // 光靠采样窗口会过期，导致"抬手没有惯性"（2026-11-21 用户反馈）
                    pendingV = velTwo.velocity();
                    pendingVNs = System.nanoTime();
                } else {
                    startFling();
                }
            }
            invalidate();
            return true;
        }
        lastTwoX = -1;

        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                dragging = true;
                velOne.reset();
                velOne.add(System.nanoTime(), e.getX());
                downX = e.getX();
                downY = e.getY();
                downMs = System.currentTimeMillis();
                if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(true);
                boolean grabCaliper = cursorX >= 0 && Math.abs(e.getX() - cursorX) <= dp(36);
                if (grabCaliper) {
                    state = ST_SCRUB;
                    lensX = cursorX;
                    startLens(1f, 120);
                    moveCursor(e.getX());    // 抓住尺子：拖游标
                } else {
                    state = ST_SCROLL;
                    lensX = cursorX;
                    startLens(1f, 120);
                }
                return true;

            case MotionEvent.ACTION_MOVE:
                if (selecting) {
                    lensX = e.getX();
                    int i = indexAtContent(e.getX() + scrollX);
                    if (i >= 0) selTo = i;
                    invalidate();
                    return true;
                }
                if (dragging) {
                    if (state == ST_DRAG2) {
                        velTwo.add(System.nanoTime(), e.getX());
                        pendingV = velTwo.velocity();
                        pendingVNs = System.nanoTime();
                    }
                    velOne.add(System.nanoTime(), e.getX());
                    if (state == ST_SCROLL) {
                        float dx = e.getX() - downX;
                        downX = e.getX();
                        scrollX = clampScroll(scrollX - dx);
                        syncCursorSelection();
                        notifyViewport();
                        invalidate();
                        return true;
                    }
                    lensX = cursorX;         // 放大中心始终跟随尺子
                    moveCursor(e.getX());    // 抓住尺子时，尺子跟手
                    // 手指贴边时自动滚动，方便一路拖到远处
                    if (cursorX < dp(48)) {
                        scrollX = clampScroll(scrollX - dp(6));
                        syncCursorSelection();
                        notifyViewport();
                        invalidate();
                    } else if (cursorX > getWidth() - dp(48)) {
                        scrollX = clampScroll(scrollX + dp(6));
                        syncCursorSelection();
                        notifyViewport();
                        invalidate();
                    }
                }
                return true;

            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                if (selecting) {
                    selecting = false;
                    if (selFrom >= 0 && selTo >= 0 && selListener != null) {
                        int a = Math.min(selFrom, selTo), b = Math.max(selFrom, selTo);
                        long sa = segs.get(a).startMs;
                        Seg sb = segs.get(b);
                        long sbEnd = sb.startMs + Math.max(1000, sb.durMs);
                        selListener.onSelection(sa, sbEnd, segs.subList(a, b + 1));
                    }
                    dragging = false;
                    return true;
                }
                dragging = false;
                if (getParent() != null) getParent().requestDisallowInterceptTouchEvent(false);
                if (state == ST_DRAG2) {
                    // 双指手势的"最后一根手指抬起"会走这里（此时 pointerCount 已经是 1），
                    // 必须在这里启动惯性，否则双指甩动永远不会继续滑（2026-11-21 用户反馈）
                    startFling();
                } else if (state == ST_SCROLL) {
                    startFling();            // 单指拖时间轴：惯性继续滚
                } else {
                    snapCursor();            // 拖尺子：松手吸附到最近分段中点
                    startLens(0f, 260);      // 抬起：带过冲的回弹
                }
                return true;
            default:
                return super.onTouchEvent(e);
        }
    }

    /** 时间轴滚动时，游标下方的分段跟着更新 */
    private void syncCursorSelection() {
        if (cursorX < 0) return;
        int i = indexAtContent(cursorX + scrollX);
        if (i == selected) return;
        selected = i;
        if (cursorListener != null) cursorListener.onCursor(i >= 0 ? segs.get(i) : null);
        if (listener != null) listener.onSelected(i, i >= 0 ? segs.get(i) : null);
    }

    /** 单指移动白色游标；游标位置自由，不强行吸到格子中心 */
    private void moveCursor(float x) {
        cursorX = Math.max(0, Math.min(getWidth(), x));
        int i = indexAtContent(cursorX + scrollX);
        if (i != selected) {
            selected = i;
            if (cursorListener != null) cursorListener.onCursor(i >= 0 ? segs.get(i) : null);
            if (listener != null) listener.onSelected(i, i >= 0 ? segs.get(i) : null);
        }
        invalidate();
    }

    /** 松手吸附到最近分段中点（2 分钟内），游标保留 */
    private void snapCursor() {
        if (segs.isEmpty()) return;
        int best = -1;
        float bestDist = Float.MAX_VALUE;
        for (int i = 0; i < segs.size(); i++) {
            float cx = cellX(i) + cellW / 2f;
            float d = Math.abs(cx - cursorX);
            if (d < bestDist) { bestDist = d; best = i; }
        }
        if (best >= 0) {
            selected = best;
            cursorX = cellX(best) + cellW / 2f;
            if (cursorListener != null) cursorListener.onCursor(segs.get(best));
            if (listener != null) listener.onSelected(best, segs.get(best));
        }
        invalidate();
    }

    // ---- 手势状态机 / 惯性滚动 ----
    private static final int ST_IDLE = 0, ST_SCRUB = 1, ST_DRAG2 = 2, ST_FLING = 3, ST_SCROLL = 4;
    private int state = ST_IDLE;

    /** 速度采样器：最近 120ms 的 (时间, 位置)，带 EMA 平滑；单指/双指各一个，互不干扰 */
    private static final class VelTracker {
        private final long[] ts = new long[12];
        private final float[] xs = new float[12];
        private int n, head;
        private float ema;

        void reset() { n = 0; head = 0; ema = 0f; }

        void add(long ns, float px) {
            ts[head] = ns;
            xs[head] = px;
            head = (head + 1) % ts.length;
            if (n < ts.length) n++;
        }

        float velocity() {
            if (n < 2) return 0f;
            long now = ts[(head - 1 + ts.length) % ts.length];
            // 手指停住超过 120ms 再抬：没有惯性（否则"停一会儿再抬手"也会飞出去）
            if (System.nanoTime() - now > 200_000_000L) return 0f;
            int oldest = -1;
            for (int i = 1; i < n; i++) {
                int idx = (head - 1 - i + ts.length * 2) % ts.length;
                if (now - ts[idx] > 120_000_000L) break;
                oldest = idx;
            }
            if (oldest < 0) return 0f;
            int last = (head - 1 + ts.length) % ts.length;
            long dt = now - ts[oldest];
            if (dt < 8_000_000L) return ema;
            float v = (xs[last] - xs[oldest]) * 1e9f / dt;
            if (Math.abs(v) > 8000f) v = Math.signum(v) * 8000f;
            ema = ema * 0.65f + v * 0.35f;
            return ema;
        }
    }

    private final VelTracker velTwo = new VelTracker();
    private final VelTracker velOne = new VelTracker();
    private long flingStartNs, flingLastNs;
    private float flingV0;
    private float pendingV;
    private long pendingVNs;
    private boolean flinging;
    private float over = 0f;

    // ---------------- 惯性滚动（苹果风格） ----------------

    private float maxScroll() {
        float content = segs.size() * step();
        return Math.max(0, content - getWidth() + gap);
    }

    /** 越界阻尼系数：越拉越沉 */
    private float rubberFactor() {
        float r = Math.min(1f, Math.abs(over) / 160f);
        return 1f - 0.75f * r;
    }

    /** 抬手：按当时横向速度启动惯性；形变在这一刻关闭（胶囊恢复原始大小） */
    private void startFling() {
        state = ST_IDLE;
        float v = velTwo.velocity();          // px/s，向右为正
        if (Math.abs(v) < 60f) v = velOne.velocity();
        if (Math.abs(v) < 60f && pendingV != 0
                && System.nanoTime() - pendingVNs < 400_000_000L) {
            v = pendingV;                     // 用第一根手指抬起时存下的速度
        }
        pendingV = 0;
        lensX = -1;
        startLens(0f, 160);
        if (Math.abs(v) < 60f) {              // 太小不动
            flinging = false;
            springBackIfNeeded();
            return;
        }
        flinging = true;
        flingV0 = v;
        flingStartNs = flingLastNs = System.nanoTime();
        postOnAnimation(flingStep);
    }

    private void stopFling() {
        flinging = false;
    }

    /** 苹果式曲线：v(t) = v0 · ramp(t) · e^(−t/τ)，ramp 让高初速有一下"推"的感觉，低初速慢慢衰减 */
    private final Runnable flingStep = new Runnable() {
        @Override
        public void run() {
            if (!flinging) return;
            long now = System.nanoTime();
            float dt = (now - flingLastNs) / 1e9f;
            flingLastNs = now;
            float t = (now - flingStartNs) / 1e9f;
            if (dt <= 0f || dt > 0.1f) dt = 0.016f;

            final float TAU = 0.325f;         // 衰减时间常数
            float ramp = Math.min(1f, t / 0.05f);       // 50ms 起步
            float v = flingV0 * ramp * (float) Math.exp(-t / TAU);
            if (Math.abs(v) < 25f) {                    // 收尾
                flinging = false;
                springBackIfNeeded();
                return;
            }
            float maxS = maxScroll();
            // 与拖动同向：v>0（手指右移）时 scrollX 应减小
            float nx = scrollX - v * dt;
            if (nx < 0) {
                scrollX = 0;
                over = nx;
                flinging = false;
                springBackIfNeeded();
            } else if (nx > maxS) {
                scrollX = maxS;
                over = nx - maxS;
                flinging = false;
                springBackIfNeeded();
            } else {
                scrollX = nx;
            }
            syncCursorSelection();
            invalidate();
            notifyViewport();
            if (flinging) postOnAnimation(this);
        }
    };

    /** 越界回弹：吸附回边界 */
    private void springBackIfNeeded() {
        if (Math.abs(over) < 1f) { over = 0; return; }
        final float from = scrollX;
        final float to = Math.max(0, Math.min(maxScroll(), scrollX));
        over = 0;
        android.animation.ValueAnimator a =
                android.animation.ValueAnimator.ofFloat(from, to);
        a.setDuration(260);
        a.setInterpolator(new android.view.animation.OvershootInterpolator(1.6f));
        a.addUpdateListener(x -> { scrollX = (float) x.getAnimatedValue(); invalidate(); });
        a.start();
    }

    /** 透镜强度动画：to=1 鼓起，to=0 回弹（带过冲） */
    private void startLens(float to, long durMs) {
        if (lensAnim != null) lensAnim.cancel();
        float from = lensK;
        lensAnim = android.animation.ValueAnimator.ofFloat(from, to);
        lensAnim.setDuration(durMs);
        if (to == 0f) {
            lensAnim.setInterpolator(new android.view.animation.OvershootInterpolator(2.2f));
        } else {
            lensAnim.setInterpolator(new android.view.animation.DecelerateInterpolator());
        }
        lensAnim.addUpdateListener(a -> {
            lensK = (float) a.getAnimatedValue();
            invalidate();
        });
        lensAnim.start();
    }

    /** 外部刷新（数据/缩略图变化时） */
    public void refresh() { invalidate(); }
}
