package com.dashcam.viewer;

import android.app.Activity;
import android.content.Context;
import android.content.res.Configuration;

/** 所有界面基类：按设置里的「字号」缩放全局字体 */
public class BaseActivity extends Activity {
    public static final String PREF = "ui";
    public static final String KEY_FONT = "fontScale";

    @Override
    protected void attachBaseContext(Context base) {
        float scale = base.getSharedPreferences(PREF, 0).getFloat(KEY_FONT, 1f);
        Configuration c = new Configuration(base.getResources().getConfiguration());
        c.fontScale = scale;
        super.attachBaseContext(base.createConfigurationContext(c));
    }

    public static float fontScale(Context ctx) {
        return ctx.getSharedPreferences(PREF, 0).getFloat(KEY_FONT, 1.15f);   // 默认"标准"字号
    }

    public static void setFontScale(Context ctx, float v) {
        ctx.getSharedPreferences(PREF, 0).edit().putFloat(KEY_FONT, v).apply();
    }
}
