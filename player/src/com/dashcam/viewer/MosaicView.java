package com.dashcam.viewer;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.util.AttributeSet;
import android.view.View;

/** 把 2x2 马赛克 Bitmap 的四个象限画成四宫格（前/右/左/后），纯 GPU 缩放 */
public class MosaicView extends View {
    private Bitmap bitmap;
    private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Paint labelBg = new Paint();
    private final Paint labelFg = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Rect src = new Rect();
    private final Rect dst = new Rect();
    private static final String[] LABELS = {"前", "右", "左", "后"};
    // 引擎的马赛克是按摄像头编号排的：cam0=后 cam1=右 cam2=左 cam3=前，
    // 也就是「后在左上、前在右下」。这里按标签位置取对应的格子，把前后换回来。
    private static final int[] SRC_SLOT = {3, 1, 2, 0};

    public MosaicView(Context c, AttributeSet a) {
        super(c, a);
        labelBg.setColor(0xB3000000);
        labelFg.setColor(Color.WHITE);
        labelFg.setTextSize(28f);
    }

    public void setBitmap(Bitmap b) {
        bitmap = b;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        int w = getWidth(), h = getHeight();
        if (bitmap == null) return;
        int cw = w / 2, chh = h / 2;
        int hw = bitmap.getWidth() / 2, hh = bitmap.getHeight() / 2;
        for (int i = 0; i < 4; i++) {
            int col = i % 2, row = i / 2;
            int slot = SRC_SLOT[i];             // 标签 i 显示引擎的哪一格
            int scol = slot % 2, srow = slot / 2;
            src.set(scol * hw, srow * hh, (scol + 1) * hw, (srow + 1) * hh);
            dst.set(col * cw + 3, row * chh + 3, (col + 1) * cw - 3, (row + 1) * chh - 3);
            canvas.drawBitmap(bitmap, src, dst, paint);
            float tx = dst.left + 12, ty = dst.top + 34;
            float tw = labelFg.measureText(LABELS[i]);
            canvas.drawRect(tx - 8, ty - 30, tx + tw + 8, ty + 8, labelBg);
            canvas.drawText(LABELS[i], tx, ty, labelFg);
        }
    }
}
