package com.dashcam.viewer;

import android.content.Context;
import android.opengl.GLES20;
import android.opengl.GLSurfaceView;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;

import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

/**
 * 补盲画面的 GPU 渲染：引擎给的是原始鱼眼 RGB565，这里用片元着色器
 * 查「映射表」贴图（daemon 的 /blindlut 生成）完成去畸变，CPU 只做纹理上传。
 */
final class BlindGlView extends GLSurfaceView {

    private final Renderer r = new Renderer();

    BlindGlView(Context c) {
        super(c);
        setEGLContextClientVersion(2);
        setEGLConfigChooser(8, 8, 8, 8, 0, 0);
        setRenderer(r);
        setRenderMode(RENDERMODE_WHEN_DIRTY);
    }

    Renderer renderer() {
        return r;
    }

    /** 拖动调视角：回调 (dx, dy) 归一化增量；双击回调 reset */
    interface PanListener {
        void onPan(float dx, float dy, boolean done);
        void onReset();
    }

    private PanListener panListener;
    private float lastX, lastY;
    private long lastTapMs, downMs;
    private boolean moved;
    private volatile boolean adjustMode = false;

    /** 调整模式：只有菜单打开时才拦截拖动（否则让父布局拖动窗口） */
    void setAdjustMode(boolean on) {
        adjustMode = on;
    }

    boolean adjustMode() {
        return adjustMode;
    }
    private int dragPointer = -1;

    void setPanListener(PanListener l) {
        panListener = l;
    }

    @Override
    public boolean onTouchEvent(android.view.MotionEvent e) {
        if (!adjustMode) return false;      // 不在调整模式：交给窗口拖动
        switch (e.getActionMasked()) {
            case android.view.MotionEvent.ACTION_DOWN:
                android.util.Log.i("BlindGlTouch", "down w=" + getWidth() + " h=" + getHeight()
                        + " touchable=" + isShown());
                dragPointer = e.getPointerId(0);
                lastX = e.getX();
                lastY = e.getY();
                moved = false;
                downMs = System.currentTimeMillis();
                return true;
            case android.view.MotionEvent.ACTION_MOVE: {
                if (dragPointer < 0) return true;
                if (getWidth() < 50 || getHeight() < 50) return true;   // 还没布局好，别累加
                float x = e.getX(), y = e.getY();
                float dx = (x - lastX) / Math.max(1, getWidth());
                float dy = (y - lastY) / Math.max(1, getHeight());
                lastX = x;
                lastY = y;
                if (Math.abs(dx) + Math.abs(dy) > 0.002f) moved = true;
                if (panListener != null) panListener.onPan(dx, dy, false);
                requestRender();
                return true;
            }
            case android.view.MotionEvent.ACTION_UP:
            case android.view.MotionEvent.ACTION_CANCEL: {
                dragPointer = -1;
                long now = System.currentTimeMillis();
                boolean longPress = !moved && (now - downMs) > 700;
                if (longPress || (!moved && now - lastTapMs < 500)) {
                    lastTapMs = 0;
                    if (panListener != null) panListener.onReset();
                } else {
                    lastTapMs = moved ? 0 : now;
                }
                if (panListener != null) panListener.onPan(0, 0, true);
                return true;
            }
        }
        return true;
    }

    static final class Renderer implements GLSurfaceView.Renderer {
        /** LUT 的源坐标系：daemon 的 buildBlindLutForApp 固定按 1280x800（CAM_W x CAM_H）生成，
         *  LUT 里存的源坐标就以这个尺寸为单位，与帧实际分辨率无关（降采样时也一样）。 */
        private static final int LUT_SRC_W = 1280;
        private static final int LUT_SRC_H = 800;

        private static final String VS = "" +
                "attribute vec4 aPos;\n" +
                "uniform mat4 uMvp;\n" +
                "varying vec2 vUv;\n" +
                "void main() {\n" +
                "  gl_Position = uMvp * aPos;\n" +
                "  vUv = aPos.xy * 0.5 + 0.5;\n" +
                "}\n";

        // 输出 uv -> 旋转/缩放 -> 每 pane 的 uv -> 查 LUT -> 采样 RGB565 帧
        // 输出 uv -> 旋转 -> 每 pane 的 uv -> 查 LUT -> 采样；YUYV 在这里做 YUV->RGB
        private static final String FS = "" +
                "precision mediump float;\n" +
                "varying vec2 vUv;\n" +
                "uniform sampler2D uFrame;\n" +
                "uniform sampler2D uLutL;\n" +
                "uniform sampler2D uLutR;\n" +
                "uniform int uSide;\n" +
                "uniform int uYuv;\n" +
                "uniform float uSrcW;\n" +
                "uniform vec2 uFit;\n" +
                "uniform vec2 uPan;\n" +
                "uniform float uRot;\n" +
                "void main() {\n" +
                "  vec2 uv = vec2(vUv.x, 1.0 - vUv.y);\n" +
                "  int pane = (uSide == 2) ? 1 : 0;\n" +
                "  if (uSide == 3) { pane = uv.x < 0.5 ? 0 : 1; uv.x = (uv.x < 0.5) ? uv.x*2.0 : (uv.x-0.5)*2.0; }\n" +
                "  vec2 p = (uv - 0.5 - uPan) / uFit;\n" +
                "  float c = cos(-uRot), s = sin(-uRot);\n" +
                "  p = vec2(c*p.x - s*p.y, s*p.x + c*p.y) + 0.5;\n" +
                "  p = clamp(p, vec2(0.0), vec2(1.0));   // 拖到边界外时拉伸边缘像素，不出现黑边\n" +
                "  vec4 d;\n" +
                "  if (pane == 0) d = texture2D(uLutL, p); else d = texture2D(uLutR, p);\n" +
                "  float sx = d.r*255.0 + d.g*255.0*256.0;\n" +
                "  float sy = d.b*255.0 + d.a*255.0*256.0;\n" +
                "  if (sx >= 65535.0) { gl_FragColor = vec4(0.0,0.0,0.0,1.0); return; }\n" +
                "  vec2 local = vec2(sx*0.25/" + LUT_SRC_W + ".0, sy*0.25/" + LUT_SRC_H + ".0);\n" +
                "  vec3 rgb;\n" +
                "  if (uYuv == 1) {\n" +
                "    float px = local.x * uSrcW;\n" +
                "    float pair = floor(px * 0.5);\n" +
                "    float texX = (pair + 0.5) / (uSrcW * 0.5);\n" +
                "    float paneOff = (uSide == 3) ? float(pane) : 0.0;\n" +
                "    float texY = (local.y + paneOff) / (uSide == 3 ? 2.0 : 1.0);\n" +
                "    vec4 t = texture2D(uFrame, vec2(texX, texY));\n" +
                "    float Y = (mod(px, 2.0) < 1.0) ? t.r : t.b;\n" +
                "    float U = t.g - 0.5;\n" +
                "    float V = t.a - 0.5;\n" +
                "    rgb = vec3(Y + 1.402*V, Y - 0.344136*U - 0.714136*V, Y + 1.772*U);\n" +
                "  } else {\n" +
                "    vec2 fuv = local;\n" +
                "    if (uSide == 3) fuv.x = fuv.x*0.5 + (pane == 0 ? 0.0 : 0.5);\n" +
                "    rgb = texture2D(uFrame, fuv).rgb;\n" +
                "  }\n" +
                "  gl_FragColor = vec4(rgb, 1.0);\n" +
                "}\n";

        private int prog, aPos, uMvp, uFrame, uLutL, uLutR, uSide, uFit, uRot, uYuv, uPan, uSrcW;
        private int texFrame, texLutL, texLutR;
        private FloatBuffer quad;
        private final float[] mvp = new float[16];

        private volatile byte[] pendFrame;
        private volatile int pendW, pendH, pendSide = 0;
        private volatile boolean pendYuv;
        private volatile Runnable pendConsumed;
        private volatile byte[] pendLutL, pendLutR;
        private volatile boolean texReady;
        private volatile boolean lutReady;
        private volatile Runnable onFirstFrame;
        private volatile float rotRad = 0f;
        private volatile float panX = 0f, panY = 0f;
        private volatile float fitX = 1f, fitY = 1f;

        private int dbg;
        private byte[] frame;
        private int frameW, frameH, side;
        private boolean yuv;

        @Override
        public void onSurfaceCreated(GL10 gl, EGLConfig config) {
            prog = build();
            aPos = GLES20.glGetAttribLocation(prog, "aPos");
            uMvp = GLES20.glGetUniformLocation(prog, "uMvp");
            uFrame = GLES20.glGetUniformLocation(prog, "uFrame");
            uLutL = GLES20.glGetUniformLocation(prog, "uLutL");
            uLutR = GLES20.glGetUniformLocation(prog, "uLutR");
            uSide = GLES20.glGetUniformLocation(prog, "uSide");
            uFit = GLES20.glGetUniformLocation(prog, "uFit");
            uRot = GLES20.glGetUniformLocation(prog, "uRot");
            uYuv = GLES20.glGetUniformLocation(prog, "uYuv");
            uSrcW = GLES20.glGetUniformLocation(prog, "uSrcW");
            uPan = GLES20.glGetUniformLocation(prog, "uPan");

            float[] v = {-1, -1, 1, -1, -1, 1, 1, 1};
            quad = ByteBuffer.allocateDirect(v.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
            quad.put(v).position(0);

            int[] t = new int[3];
            GLES20.glGenTextures(3, t, 0);
            texFrame = t[0];
            texLutL = t[1];
            texLutR = t[2];
            for (int i = 0; i < 3; i++) {
                GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, t[i]);
                GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
                GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
                GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
                GLES20.glTexParameteri(GLES20.GL_TEXTURE_2D, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);
            }
            texReady = true;
        }

        private int viewW = 1, viewH = 1;

        @Override
        public void onSurfaceChanged(GL10 gl, int w, int h) {
            viewW = Math.max(1, w);
            viewH = Math.max(1, h);
            GLES20.glViewport(0, 0, viewW, viewH);
        }

        @Override
        public void onDrawFrame(GL10 gl) {
            GLES20.glClearColor(0f, 0f, 0f, 1f);
            GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
            if (!texReady) return;

            byte[] lL = pendLutL, lR = pendLutR;
            if (lL != null && lL.length >= 760 * 475 * 4) {
                uploadLut(texLutL, lL);
                pendLutL = null;
            }
            if (lR != null && lR.length >= 760 * 475 * 4) {
                uploadLut(texLutR, lR);
                pendLutR = null;
            }

            byte[] f = pendFrame;
            if (f != null) {
                frame = f;
                frameW = pendW;
                frameH = pendH;
                side = pendSide;
                yuv = pendYuv;
                pendFrame = null;
                uploadFrame(texFrame, frame, frameW, frameH, yuv, side);
                Runnable done = pendConsumed;
                pendConsumed = null;
                if (done != null) done.run();     // 上传完才把缓冲还给读线程
            }
            if (frame == null || frameW <= 0) return;
            // LUT（去畸变映射表）还没到就**不要画**：纹理里是未初始化数据，
            // 采样坐标会变成垃圾 → 画面出现横向杂条（车友反馈过，调一下视角重拉 LUT 就恢复）。
            if (!lutReady) return;
            if (dbg++ < 3) {
                android.util.Log.i("BlindGl", "draw " + frameW + "x" + frameH + " side=" + side
                        + " view=" + viewW + "x" + viewH + " err=" + GLES20.glGetError());
            }

            android.opengl.Matrix.setIdentityM(mvp, 0);
            GLES20.glUseProgram(prog);
            GLES20.glViewport(0, 0, viewW, viewH);
            GLES20.glUniformMatrix4fv(uMvp, 1, false, mvp, 0);
            GLES20.glUniform1i(uFrame, 0);
            GLES20.glUniform1i(uLutL, 1);
            GLES20.glUniform1i(uLutR, 2);
            GLES20.glUniform1i(uSide, side);
            GLES20.glUniform2f(uFit, fitX, fitY);
            GLES20.glUniform1f(uRot, rotRad);
            GLES20.glUniform1i(uYuv, yuv ? 1 : 0);
            GLES20.glUniform1f(uSrcW, (float)(texW * 2));
            GLES20.glUniform2f(uPan, panX, panY);
            GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, texFrame);
            GLES20.glActiveTexture(GLES20.GL_TEXTURE1);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, texLutL);
            GLES20.glActiveTexture(GLES20.GL_TEXTURE2);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, texLutR);
            GLES20.glEnableVertexAttribArray(aPos);
            GLES20.glVertexAttribPointer(aPos, 2, GLES20.GL_FLOAT, false, 0, quad);
            GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
            GLES20.glDisableVertexAttribArray(aPos);
            Runnable cb = onFirstFrame;
            if (cb != null && lutReady) {
                onFirstFrame = null;
                cb.run();
            }
        }

        /** 新的 RGB565 帧（由解码线程调用） */
        void submit(byte[] data, int w, int h, int side, boolean isYuv, Runnable onConsumed) {
            Runnable stale = pendConsumed;
            byte[] staleFrame = pendFrame;
            if (stale != null && staleFrame != data) stale.run();   // 归还被覆盖的旧帧
            pendFrame = data;
            pendW = w;
            pendH = h;
            pendSide = side;
            pendYuv = isYuv;
            pendConsumed = onConsumed;
        }

        /** 第一帧（且 LUT 就绪）画完后回调一次，用于把透明窗口淡入 */
        void setOnFirstFrame(Runnable r) {
            onFirstFrame = r;
        }

        void setLuts(byte[] left, byte[] right) {
            pendLutL = left;
            pendLutR = right;
        }

        /** 拖动平移（归一化坐标，±0.35 之间），GPU 端即时生效 */
        void panBy(float dx, float dy) {
            panX = clamp(panX + dx, -0.12f, 0.12f);
            panY = clamp(panY + dy, -0.12f, 0.12f);
        }

        void setPan(float x, float y) {
            panX = clamp(x, -0.12f, 0.12f);
            panY = clamp(y, -0.12f, 0.12f);
        }

        float panX() { return panX; }

        float panY() { return panY; }

        private static float clamp(float v, float lo, float hi) {
            return v < lo ? lo : (v > hi ? hi : v);
        }

        void setRotation(float rad, float fx, float fy) {
            rotRad = rad;
            fitX = fx;
            fitY = fy;
        }

        private ByteBuffer uploadBuf;
        private int texW = -1, texH = -1, texFmt = -1;

        private void uploadFrame(int tex, byte[] data, int w, int h, boolean isYuv, int side) {
            // 复用直缓冲：每帧 allocateDirect(2MB) 会造成 GC/缺页抖动
            if (uploadBuf == null || uploadBuf.capacity() < data.length) {
                uploadBuf = ByteBuffer.allocateDirect(data.length).order(ByteOrder.nativeOrder());
            }
            uploadBuf.clear();
            uploadBuf.put(data);
            uploadBuf.position(0);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex);
            final int nw, nh, nfmt;
            if (isYuv) {
                // YUYV：每 4 字节 = Y0,U,Y1,V 正好一个 RGBA texel，所以 texel 宽 = 像素宽/2。
                // 宽度按实际帧宽算，不写死 640：引擎给的是 1280x800 全分辨率
                // （1.4.5 试过 2:1 降采样到 640x400，因太糊已撤回），
                // 双路时帧宽是单路两倍，texel 按 pane 分。
                int panes = (side == 3) ? 2 : 1;
                int paneW = w / panes;
                nw = paneW / 2;
                nh = h * panes;
                nfmt = 1;
            } else {
                nw = w;
                nh = h;
                nfmt = 0;
            }
            final int needBytes = isYuv ? (nw * nh * 4) : (nw * nh * 2);
            if (data.length < needBytes) {
                android.util.Log.w("BlindGl", "frame too small: " + data.length + " < " + needBytes
                        + " (" + nw + "x" + nh + " side=" + side + ")");
                return;
            }
            if (nw != texW || nh != texH || nfmt != texFmt) {
                texW = nw; texH = nh; texFmt = nfmt;
                if (nfmt == 1) {
                    GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, nw, nh, 0,
                            GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, uploadBuf);
                } else {
                    GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGB, nw, nh, 0,
                            GLES20.GL_RGB, GLES20.GL_UNSIGNED_SHORT_5_6_5, uploadBuf);
                }
            } else if (nfmt == 1) {
                GLES20.glTexSubImage2D(GLES20.GL_TEXTURE_2D, 0, 0, 0, nw, nh,
                        GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, uploadBuf);
            } else {
                GLES20.glTexSubImage2D(GLES20.GL_TEXTURE_2D, 0, 0, 0, nw, nh,
                        GLES20.GL_RGB, GLES20.GL_UNSIGNED_SHORT_5_6_5, uploadBuf);
            }
        }

        private void uploadLut(int tex, byte[] data) {
            lutReady = true;
            ByteBuffer b = ByteBuffer.allocateDirect(data.length).order(ByteOrder.nativeOrder());
            b.put(data).position(0);
            GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, tex);
            GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, 760, 475, 0,
                    GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, b);
        }

        private static int build() {
            int vs = compile(GLES20.GL_VERTEX_SHADER, VS);
            int fs = compile(GLES20.GL_FRAGMENT_SHADER, FS);
            int p = GLES20.glCreateProgram();
            GLES20.glAttachShader(p, vs);
            GLES20.glAttachShader(p, fs);
            GLES20.glLinkProgram(p);
            int[] ok = new int[1];
            GLES20.glGetProgramiv(p, GLES20.GL_LINK_STATUS, ok, 0);
            if (ok[0] == 0) {
                android.util.Log.e("BlindGl", "program link failed: "
                        + GLES20.glGetProgramInfoLog(p));
            }
            return p;
        }

        private static int compile(int type, String src) {
            int s = GLES20.glCreateShader(type);
            GLES20.glShaderSource(s, src);
            GLES20.glCompileShader(s);
            int[] ok = new int[1];
            GLES20.glGetShaderiv(s, GLES20.GL_COMPILE_STATUS, ok, 0);
            if (ok[0] == 0) {
                android.util.Log.e("BlindGl", "shader compile failed: "
                        + GLES20.glGetShaderInfoLog(s));
            }
            return s;
        }
    }
}
