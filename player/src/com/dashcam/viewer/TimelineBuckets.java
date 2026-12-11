package com.dashcam.viewer;

import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * 把录像分段聚合成 Photos 式时间轴的层级桶（干净版：只有录像，不含轨迹/里程）。
 *
 * Year  → 该年 12 个月（每月有录像的天数、段数）
 * Day   → 当天所有分段（含首段截图前缀）
 */
public final class TimelineBuckets {
    public static final class YearBucket {
        public int year;
        public int days;
        public int segments;
        public long durationMs;
        public String coverPrefix;
    }

    public static final class DayBucket {
        public long dayStartMs;
        public int segments;
        public long durationMs;
        public String coverPrefix;
        public final List<Remote.Seg> segs = new ArrayList<>();
    }

    public List<YearBucket> years = new ArrayList<>();
    /** key = "yyyyMMdd"；没有录像的日期不进 map（不伪造） */
    public Map<String, DayBucket> days = new HashMap<>();

    public static String dayKey(long ms) {
        return new SimpleDateFormat("yyyyMMdd", Locale.US).format(new java.util.Date(ms));
    }

    public static long dayStart(long ms) {
        Calendar c = Calendar.getInstance();
        c.setTimeInMillis(ms);
        c.set(Calendar.HOUR_OF_DAY, 0);
        c.set(Calendar.MINUTE, 0);
        c.set(Calendar.SECOND, 0);
        c.set(Calendar.MILLISECOND, 0);
        return c.getTimeInMillis();
    }

    public static long prefixToMs(String prefix) {
        try {
            java.util.Date d = new SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).parse(prefix);
            return d != null ? d.getTime() : 0;
        } catch (Exception e) {
            return 0;
        }
    }

    public static TimelineBuckets build(List<Remote.Seg> segments) {
        TimelineBuckets out = new TimelineBuckets();
        Map<Integer, YearBucket> ym = new HashMap<>();
        for (Remote.Seg sg : segments) {
            long start = prefixToMs(sg.prefix);
            if (start <= 0) continue;
            String key = dayKey(start);
            DayBucket d = out.days.get(key);
            if (d == null) {
                d = new DayBucket();
                Calendar c = Calendar.getInstance();
                c.setTimeInMillis(start);
                c.set(Calendar.HOUR_OF_DAY, 0);
                c.set(Calendar.MINUTE, 0);
                c.set(Calendar.SECOND, 0);
                c.set(Calendar.MILLISECOND, 0);
                d.dayStartMs = c.getTimeInMillis();
                out.days.put(key, d);
            }
            d.segments++;
            d.durationMs += Math.max(0, sg.durMs);
            d.segs.add(sg);
            if (d.coverPrefix == null) d.coverPrefix = sg.prefix;

            Calendar cc = Calendar.getInstance();
            cc.setTimeInMillis(start);
            int y = cc.get(Calendar.YEAR);
            YearBucket yb = ym.get(y);
            if (yb == null) {
                yb = new YearBucket();
                yb.year = y;
                ym.put(y, yb);
            }
            yb.segments++;
            yb.durationMs += Math.max(0, sg.durMs);
            if (yb.coverPrefix == null) yb.coverPrefix = sg.prefix;
        }
        for (DayBucket d : out.days.values()) {
            Calendar c = Calendar.getInstance();
            c.setTimeInMillis(d.dayStartMs);
            YearBucket yb = ym.get(c.get(Calendar.YEAR));
            if (yb != null) yb.days++;
        }
        out.years.addAll(ym.values());
        out.years.sort((a, b) -> Integer.compare(b.year, a.year));
        return out;
    }

    public String dump() {
        StringBuilder sb = new StringBuilder();
        sb.append("years=").append(years.size()).append(" days=").append(days.size()).append('\n');
        for (YearBucket y : years) {
            sb.append(String.format(Locale.US, "%d 天=%d 段=%d 时长=%.1fh%n",
                    y.year, y.days, y.segments, y.durationMs / 3600000.0));
        }
        return sb.toString();
    }
}
