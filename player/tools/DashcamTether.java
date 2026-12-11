import android.content.Context;
import android.net.ConnectivityManager;
import android.os.Handler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;

/** 由 root（dashcamd）通过 app_process 调起：开/关 WiFi 热点。
 *  uid 0 通常能过 TETHER_PRIVILEGED 检查；这个类只在 root 下用。 */
public class DashcamTether {
    static volatile String cb = "";

    public static void main(String[] args) {
        String op = args.length > 0 ? args[0] : "on";
        try {
            android.os.Looper.prepareMainLooper();
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object th = at.getDeclaredMethod("systemMain").invoke(null);
            Context ctx = (Context) at.getDeclaredMethod("getSystemContext").invoke(th);
            ConnectivityManager cm =
                    (ConnectivityManager) ctx.getSystemService(Context.CONNECTIVITY_SERVICE);
            Class<?> cbCls = Class.forName("android.net.ConnectivityManager$OnStartTetheringCallback");
            // 它是 abstract class：用 Unsafe 分配实例（基类的两个回调都是空实现）
            Object cbObj;
            try {
                Class<?> u = Class.forName("sun.misc.Unsafe");
                java.lang.reflect.Field f = u.getDeclaredField("theUnsafe");
                f.setAccessible(true);
                Object unsafe = f.get(null);
                cbObj = u.getMethod("allocateInstance", Class.class).invoke(unsafe, cbCls);
                System.out.println("cb allocated");
            } catch (Throwable t2) {
                System.out.println("cb alloc failed: " + t2);
                cbObj = null;
            }
            Method md;
            if ("off".equals(op)) {
                md = ConnectivityManager.class.getDeclaredMethod("stopTethering", int.class);
                md.setAccessible(true);
                md.invoke(cm, 0);
            } else {
                md = ConnectivityManager.class.getDeclaredMethod("startTethering",
                        int.class, boolean.class, cbCls, Handler.class);
                md.setAccessible(true);
                md.invoke(cm, 0, false, cbObj, null);
            }
            Thread.sleep(2500);
            System.out.println("RESULT op=" + op + " cb=" + cb);
        } catch (Throwable t) {
            System.out.println("ERR " + t);
            t.printStackTrace();
        }
        System.exit(0);
    }
}
