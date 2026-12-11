package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.view.View;

/**
 * 悬浮窗里的「镜头」指示器：和状态栏图标用同一套画法（{@link StatusIcon#drawInto}），
 * 一眼能看出这是同一个东西。
 *
 * 底下压一层半透明黑盘：悬浮窗会浮在地图/视频/任意壁纸上，空心环压在浅色画面上会看不清。
 * 下面那行小字（REC / IDLE / OFF）保留原来悬浮窗的信息量 —— 它同时也是"点一下保留最近 5 段"
 * 的唯一文字提示，删掉就没人知道这个圆能点。
 */
final class LensView extends View {

    private final Paint plate = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Paint labelPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private int state = StatusIcon.STATE_REC;
    private String label = "REC";

    LensView(Context c) {
        super(c);
        plate.setStyle(Paint.Style.FILL);
        plate.setColor(0x99000000);
        labelPaint.setTextAlign(Paint.Align.CENTER);
        labelPaint.setFakeBoldText(true);
    }

    void setState(int state, String label) {
        if (this.state == state && label.equals(this.label)) return;
        this.state = state;
        this.label = label;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas cv) {
        final float w = getWidth();
        final float h = getHeight();
        if (w <= 0 || h <= 0) return;
        final float min = Math.min(w, h);
        cv.drawCircle(w / 2f, h / 2f, min * 0.48f, plate);
        // 镜头偏上一点，把下面那行字的位置让出来
        StatusIcon.drawInto(cv, w / 2f, h * 0.42f, h * 0.52f, state);
        labelPaint.setTextSize(h * 0.15f);
        labelPaint.setColor(StatusIcon.stateColor(state));
        cv.drawText(label, w / 2f, h * 0.80f, labelPaint);
    }
}
