package com.dashcam.viewer;

import android.content.Context;

import org.json.JSONArray;
import android.util.Log;

import java.util.ArrayList;
import java.util.List;

/**
 * 导出（导入手机）的历史记录。
 *
 * 为什么要存：daemon 生成好的 MP4 只在 /data/local/tmp 留 10 分钟，
 * 二维码弹窗一关就再也找不到入口了。这里把每次导出的「id / 文件名 / 分段 / 时长大小 / 时间」
 * 落盘，首页和导出弹窗都能再打开，10 分钟内直接重新出二维码，过期了还能用原来的分段重新导出。
 */
final class ExportHistory {
    private static final String TAG = "DashCamExportHist";
    private static final String PREF = "ui";
    private static final String KEY = "export_history";
    private static final int MAX = 20;

    /** daemon 那边文件的存活时间（和 dashcamd 的 EXP_TTL_MS 保持一致） */
    static final long TTL_MS = 10 * 60 * 1000L;

    static final class Item {
        String id = "";
        String name = "";
        String prefixes = "";
        long durSec = 0;
        long bytes = 0;
        long atMs = 0;

        boolean valid() {
            return !id.isEmpty() && System.currentTimeMillis() - atMs < TTL_MS;
        }

        long remainMs() {
            long left = TTL_MS - (System.currentTimeMillis() - atMs);
            return left > 0 ? left : 0;
        }
    }

    private ExportHistory() {}

    static List<Item> list(Context c) {
        List<Item> out = new ArrayList<>();
        try {
            String raw = c.getSharedPreferences(PREF, Context.MODE_PRIVATE).getString(KEY, "");
            if (raw == null || raw.isEmpty()) return out;
            JSONArray arr = new JSONArray(raw);
            for (int i = 0; i < arr.length(); i++) {
                org.json.JSONObject o = arr.optJSONObject(i);
                if (o == null) continue;
                Item it = new Item();
                it.id = o.optString("id", "");
                it.name = o.optString("name", "");
                it.prefixes = o.optString("prefixes", "");
                it.durSec = o.optLong("dur", 0);
                it.bytes = o.optLong("bytes", 0);
                it.atMs = o.optLong("at", 0);
                if (!it.id.isEmpty()) out.add(it);
            }
        } catch (Exception e) {
            Log.w(TAG, "load failed: " + e);
        }
        return out;
    }

    /** 最新的那条（没有就 null） */
    static Item latest(Context c) {
        List<Item> l = list(c);
        return l.isEmpty() ? null : l.get(0);
    }

    static void add(Context c, Item it) {
        if (it.id.isEmpty()) return;
        List<Item> l = list(c);
        l.removeIf(x -> x.id.equals(it.id));
        l.add(0, it);
        while (l.size() > MAX) l.remove(l.size() - 1);
        save(c, l);
    }

    static void remove(Context c, String id) {
        List<Item> l = list(c);
        l.removeIf(x -> x.id.equals(id));
        save(c, l);
    }

    static void clear(Context c) {
        c.getSharedPreferences(PREF, Context.MODE_PRIVATE).edit().remove(KEY).apply();
    }

    private static void save(Context c, List<Item> items) {
        JSONArray arr = new JSONArray();
        for (Item it : items) {
            try {
                org.json.JSONObject o = new org.json.JSONObject();
                o.put("id", it.id);
                o.put("name", it.name);
                o.put("prefixes", it.prefixes);
                o.put("dur", it.durSec);
                o.put("bytes", it.bytes);
                o.put("at", it.atMs);
                arr.put(o);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        c.getSharedPreferences(PREF, Context.MODE_PRIVATE).edit()
                .putString(KEY, arr.toString()).apply();
    }
}
