package com.dashcam.viewer;

import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;

/**
 * 状态栏图标：一枚「镜头」——外圈 + 一圈镜头玻璃，录制时中心亮起红点（参考特斯拉）。
 *
 * 为什么自己画而不是用矢量图：宿主（SystemUI 插件）会把图标统一染色，RemoteViews 里的位图
 * 才不受影响，所以位图是唯一稳的路子（原来的相机图标也是走 tint→位图）。既然是位图，
 * 直接画比维护三张只差颜色的矢量图更省事，几何（内外圈半径、描边）也只在这里一处。
 *
 * 三种状态只靠**环的颜色 + 中心红点**区分：
 *   录制中：白环 + 红点      暂停：橙环（无点）      异常：红环（无点）
 */
final class StatusIcon {

    /** 与 StatusBarItem 的公开状态常量同值（那边直接引用这三个）。 */
    static final int STATE_REC = 0;
    static final int STATE_PAUSED = 1;
    static final int STATE_ERROR = 2;

    private static final int C_DOT = 0xFFFF3B30;          // 录制红点
    private static final int C_RING_REC = 0xFFFFFFFF;     // 白环：正常录制
    private static final int C_RING_PAUSED = 0xFFFFB020;  // 橙环：暂停
    private static final int C_RING_ERROR = 0xFFFF5C5C;   // 红环：异常

    /** 位图边长：槽位会等比缩放，96 在 1080p 车机上足够锐利 */
    private static final int SIZE_PX = 96;
    /**
     * 镜头外径占位图的比例。车上实测：0.66 时外环直径约 44px，比旁边系统图标（~24~30px）大一圈，
     * 用户反馈"有点大"，按 90% 收到 0.594（约 40px）。再小可以继续往下调，几何全是比例值，
     * 跟着一起缩，不会变形。
     */
    private static final float BOX_RATIO = 0.594f;

    private StatusIcon() {
    }

    /** 当前状态对应的环色（状态栏、悬浮窗共用，避免两处各写一份色值）。 */
    static int stateColor(int state) {
        return state == STATE_ERROR ? C_RING_ERROR
                : (state == STATE_PAUSED ? C_RING_PAUSED : C_RING_REC);
    }

    /** 生成一张可直接塞进 RemoteViews 的图标位图（居中、留边）。 */
    static Bitmap render(int state) {
        Bitmap bmp = Bitmap.createBitmap(SIZE_PX, SIZE_PX, Bitmap.Config.ARGB_8888);
        Canvas cv = new Canvas(bmp);
        drawInto(cv, SIZE_PX / 2f, SIZE_PX / 2f, SIZE_PX * BOX_RATIO, state);
        return bmp;
    }

    /** 以 (cx, cy) 为中心、box 为外径画镜头；调用方决定画布与位置。 */
    static void drawInto(Canvas cv, float cx, float cy, float box, int state) {
        final float ring = box / 2f;
        final int ringColor = stateColor(state);

        Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
        p.setStyle(Paint.Style.STROKE);

        // 外圈：描边居中在半径上会把外径撑大，所以半径先减半个描边。
        // 8.5% -> 6.5%（2026-12-10 用户反馈）：尺寸保持 42px，只把环变细一点，让它在状态栏里
        // "轻"一些，而不是再缩小 —— 缩到系统图标那么大时红点会看不清。
        final float outerStroke = box * 0.065f;
        p.setStrokeWidth(outerStroke);
        p.setColor(ringColor);
        cv.drawCircle(cx, cy, ring - outerStroke / 2f, p);

        // 内圈（镜头玻璃的边）：外圈变细后跟着收到 4%，保持"外环明显比内环粗"的层次，
        // 否则两者粗细接近，镜头会看起来像个双层面饼
        p.setStrokeWidth(box * 0.04f);
        p.setColor(withAlpha(ringColor, 0.45f));
        cv.drawCircle(cx, cy, ring * 0.60f, p);

        if (state == STATE_REC) {
            final float r = ring * 0.30f;
            p.setStyle(Paint.Style.FILL);
            p.setColor(C_DOT);
            cv.drawCircle(cx, cy, r, p);
            // 一点高光：让红点像玻璃而不是纯色块（偏左上，符合光照直觉）
            p.setColor(0xD9FFFFFF);
            cv.drawCircle(cx - r * 0.30f, cy - r * 0.30f, r * 0.32f, p);
        }
    }

    private static int withAlpha(int color, float alpha) {
        int a = Math.round(255 * Math.max(0f, Math.min(1f, alpha)));
        return (a << 24) | (color & 0x00FFFFFF);
    }
}
