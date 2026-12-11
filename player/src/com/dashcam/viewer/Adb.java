package com.dashcam.viewer;

import android.util.Log;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.Base64;

/**
 * 极简 ADB 客户端：连本机 adbd（127.0.0.1:5555），拿到 root shell 并推送文件。
 *
 * 依赖车机 ro.adb.secure 为空（免授权）、service.adb.tcp.port=5555。
 * 只实现用得到的部分：CNXN 握手、OPEN shell、WRTE 写入、读取输出。
 */
final class Adb {

    /** 由 Activity 注入，用于持久化 adb 密钥 */
    static android.content.Context appCtx;
    private static final String TAG = "DashCamAdb";

    private static final int ID_CNXN = 0x4e584e43;  // CNXN
    private static final int ID_AUTH = 0x48545541;  // AUTH
    private static final int ID_OPEN = 0x4e45504f;  // OPEN
    private static final int ID_OKAY = 0x59414b4f;  // OKAY
    private static final int ID_CLSE = 0x45534c43;  // CLSE
    private static final int ID_WRTE = 0x45545257;  // WRTE

    private static final int VERSION = 0x01000000;
    private static final int MAXDATA = 4096;
    /** 单次 WRTE 的 base64 字符数（4 的倍数，避免组边界问题） */
    private static final int CHUNK = 2048;

    private Socket sock;
    private DataInputStream in;
    private OutputStream out;
    private int nextLocalId = 1;

    /** 连接并完成握手；失败抛异常 */
    void connect() throws Exception {
        sock = new Socket();
        try {
            sock.connect(new InetSocketAddress("127.0.0.1", 5555), 4000);
        } catch (IOException e) {
            throw new IOException("连不上车机 adb 端口（5555）\n请去 应用管家 → 实验室 → 开启「ADB 提权（adb Root）」并挂载写入权");
        }
        sock.setSoTimeout(60000);   // 大文件分块推送时每块要往返，20 秒不够（实测会 Read timed out）
        in = new DataInputStream(new BufferedInputStream(sock.getInputStream()));
        out = new BufferedOutputStream(sock.getOutputStream());

        writePacket(ID_CNXN, VERSION, MAXDATA, "host::\0".getBytes(StandardCharsets.US_ASCII));

        int sentPubKey = 0;
        while (true) {
            Packet p;
            try {
                p = readPacket();
            } catch (java.net.SocketTimeoutException e) {
                throw new IOException("车机没有响应：可能需要在车机屏幕上点「允许」");
            }
            if (p.cmd == ID_CNXN) return;
            if (p.cmd == ID_AUTH) {
                int type = p.arg0;
                if (type == AUTH_TOKEN) {
                    byte[] sig = sign(p.data);
                    if (sig != null) {
                        writePacket(ID_AUTH, AUTH_SIGNATURE, 0, sig);
                    } else {
                        sentPubKey++;
                        writePacket(ID_AUTH, AUTH_PUBKEY, 0, publicKeyPayload());
                        // 等用户在车机上点「允许」，最多 90 秒
                        sock.setSoTimeout(90000);
                    }
                    if (sentPubKey > 1) {
                        throw new IOException("车机未授权：请在车机屏幕上点「允许 USB 调试」后重试");
                    }
                } else if (type == AUTH_SIGNATURE) {
                    // 服务端回显，忽略
                } else if (type == AUTH_PUBKEY) {
                    // 忽略
                }
                continue;
            }
            // 其它包忽略
        }
    }

    // ---------------- ADB 授权（RSA） ----------------

    private static final int AUTH_TOKEN = 1;
    private static final int AUTH_SIGNATURE = 2;
    private static final int AUTH_PUBKEY = 3;

    /** 用本机固定私钥对 token 做 SHA1withRSA 签名；无密钥返回 null */
    private byte[] sign(byte[] token) {
        try {
            java.security.PrivateKey pk = loadPrivateKey();
            if (pk == null) return null;
            java.security.Signature sg = java.security.Signature.getInstance("SHA1withRSA");
            sg.initSign(pk);
            sg.update(token);
            return sg.sign();
        } catch (Exception e) {
            Log.w(TAG, "sign failed: " + e);
            return null;
        }
    }

    /** adb 的 RSA 公钥结构（524 字节，base64 后加 \0） */
    private byte[] publicKeyPayload() {
        try {
            java.security.interfaces.RSAPublicKey pub = (java.security.interfaces.RSAPublicKey) loadPublicKey();
            if (pub == null) return new byte[]{0};
            java.math.BigInteger n = pub.getModulus();
            java.math.BigInteger e = pub.getPublicExponent();
            int len = (n.bitLength() + 7) / 8;

            byte[] mod = leBytes(n, len);
            // n0inv = -1 / n mod 2^32
            java.math.BigInteger r32 = java.math.BigInteger.ONE.shiftLeft(32);
            java.math.BigInteger n0inv = r32.subtract(n.mod(r32).modInverse(r32)).mod(r32);
            byte[] n0invLe = leBytes(n0inv, 4);
            // rr = (2^2048)^2 mod n
            java.math.BigInteger rr = java.math.BigInteger.ONE.shiftLeft(len * 8 * 2).mod(n);
            byte[] rrLe = leBytes(rr, len);

            java.io.ByteArrayOutputStream bos = new java.io.ByteArrayOutputStream();
            bos.write(intLe(len));
            bos.write(n0invLe);
            bos.write(mod);
            bos.write(rrLe);
            bos.write(intLe(e.intValue()));
            byte[] raw = bos.toByteArray();
            String b64 = Base64.getEncoder().encodeToString(raw);
            return (b64 + "\0").getBytes(StandardCharsets.US_ASCII);
        } catch (Exception ex) {
            Log.w(TAG, "pubkey failed: " + ex);
            return new byte[]{0};
        }
    }

    private static byte[] intLe(int v) {
        return new byte[]{(byte) v, (byte) (v >> 8), (byte) (v >> 16), (byte) (v >> 24)};
    }

    private static byte[] leBytes(java.math.BigInteger v, int len) {
        byte[] be = v.toByteArray();
        byte[] out = new byte[len];
        int n = Math.min(be.length, len);
        for (int i = 0; i < n; i++) out[i] = be[be.length - 1 - i];
        return out;
    }

    private java.security.PrivateKey loadPrivateKey() throws Exception {
        String b64 = keyPrefs().getString("priv", "");
        if (b64.isEmpty()) return null;
        byte[] der = Base64.getDecoder().decode(b64);
        return java.security.KeyFactory.getInstance("RSA")
                .generatePrivate(new java.security.spec.PKCS8EncodedKeySpec(der));
    }

    private java.security.PublicKey loadPublicKey() throws Exception {
        String b64 = keyPrefs().getString("pub", "");
        if (b64.isEmpty()) return null;
        byte[] der = Base64.getDecoder().decode(b64);
        return java.security.KeyFactory.getInstance("RSA")
                .generatePublic(new java.security.spec.X509EncodedKeySpec(der));
    }

    private android.content.SharedPreferences keyPrefs() {
        return android.preference.PreferenceManager.getDefaultSharedPreferences(appCtx);
    }

    /** 首次使用时生成固定密钥（存本地，避免每次都要重新授权） */
    static void ensureKey(android.content.Context ctx) {
        try {
            android.content.SharedPreferences sp =
                    android.preference.PreferenceManager.getDefaultSharedPreferences(ctx);
            if (!sp.getString("priv", "").isEmpty()) return;
            java.security.KeyPairGenerator kpg = java.security.KeyPairGenerator.getInstance("RSA");
            kpg.initialize(2048);
            java.security.KeyPair kp = kpg.generateKeyPair();
            sp.edit()
                    .putString("priv", Base64.getEncoder().encodeToString(kp.getPrivate().getEncoded()))
                    .putString("pub", Base64.getEncoder().encodeToString(kp.getPublic().getEncoded()))
                    .apply();
        } catch (Exception e) {
            Log.w(TAG, "keygen failed: " + e);
        }
    }

    void close() {
        try {
            if (sock != null) sock.close();
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
    }

    /**
     * 让 adbd 以 root 运行（userdebug 版支持，重启车机后会退回 shell）。
     * 已有 root 直接返回 true；否则发 "root:" 服务，adbd 会重启，然后重连确认。
     */
    boolean ensureRoot() {
        try {
            if (exec("id").contains("uid=0")) return true;
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        try {
            Shell sh = openShellRaw("root:");
            byte[] buf = new byte[256];
            int n = sh.read(buf);
            sh.close();
            Log.i(TAG, "root service: " + (n > 0 ? new String(buf, 0, n).trim() : "(no reply)"));
        } catch (Exception e) {
            Log.w(TAG, "root service failed: " + e.getMessage());
        }
        for (int i = 0; i < 12; i++) {
            try {
                Thread.sleep(1500);
            } catch (InterruptedException ignored) {
            }
            try {
                close();
                connect();
                if (exec("id").contains("uid=0")) {
                    Log.i(TAG, "adbd is root now");
                    return true;
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
        Log.w(TAG, "ensureRoot failed");
        return false;
    }

    /** 探测不同服务写法：返回成功的服务前缀 */
    String probeService() {
        String[] candidates = {"shell:id", "exec:id", "shell:", "exec:"};
        for (String svc : candidates) {
            try {
                Shell sh = openShellRaw(svc);
                byte[] buf = new byte[1024];
                int n = sh.read(buf);
                sh.close();
                if (n > 0) return svc + " -> " + new String(buf, 0, n).trim();
            } catch (Exception e) {
                Log.i(TAG, "service " + svc + " failed: " + e.getMessage());
            }
        }
        return "none";
    }

    /** 清掉上一条命令残留的 OKAY/CLSE，避免打乱下一条流的流控 */
    private void drainIncoming(int ms) {
        try {
            int old = sock.getSoTimeout();
            sock.setSoTimeout(ms);
            try {
                while (true) readPacket();
            } catch (java.net.SocketTimeoutException ignored) {
            } finally {
                sock.setSoTimeout(old);
            }
        } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
    }

    private Shell openShellRaw(String service) throws IOException {
        int local = nextLocalId++;
        writePacket(ID_OPEN, local, 0, (service + "\0").getBytes(StandardCharsets.UTF_8));
        while (true) {
            Packet p = readPacket();
            if (p.arg1 != local) continue;   // 其它流的残留包，跳过
            if (p.cmd == ID_OKAY) return new Shell(local, p.arg0);
            if (p.cmd == ID_CLSE) throw new IOException("服务被拒绝：" + service);
            if (p.cmd == ID_WRTE) throw new IOException("意外的 WRTE");
        }
    }

    /** 直接执行一条命令，返回输出（走 shell:<cmd>，不需要 stdin） */
    String exec(String command) throws IOException {
        drainIncoming(120);
        Shell sh = openShellRaw("exec:" + command);
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        try {
            byte[] buf = new byte[4096];
            int n;
            while ((n = sh.read(buf)) > 0) bos.write(buf, 0, n);
        } finally {
            sh.close();
        }
        return bos.toString("UTF-8");
    }

    /** 交互式 shell：把命令写进 pty，等价于 adb shell "<cmd>"（后台驻留最可靠） */
    String shellInput(String command) throws IOException {
        drainIncoming(200);
        Shell sh = openShellRaw("shell:");
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        try {
            byte[] inp = (command + "\nexit\n").getBytes(StandardCharsets.UTF_8);
            sh.write(inp, 0, inp.length);
            byte[] buf = new byte[2048];
            int n;
            while ((n = sh.read(buf)) > 0) bos.write(buf, 0, n);
        } catch (java.net.SocketTimeoutException ignored) {
        } finally {
            sh.close();
        }
        return bos.toString("UTF-8");
    }

    /** 用 shell: 服务执行命令。和 exec: 不同，这里允许后台驻留（setsid ... &）。 */
    String execShell(String command) throws IOException {
        drainIncoming(150);
        Shell sh = openShellRaw("shell:" + command);
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        try {
            byte[] buf = new byte[2048];
            int n;
            while ((n = sh.read(buf)) > 0) bos.write(buf, 0, n);
        } catch (java.net.SocketTimeoutException ignored) {
        } finally {
            sh.close();
        }
        return bos.toString("UTF-8");
    }

    /** 用 base64 把二进制推到车机（避免二进制经 shell 被破坏） */
    /** 推送文件（不读回执，避免掐死流控）；随后由调用方轮询确认大小 */
    void push(String remotePath, byte[] data) throws IOException {
        // 以前是开一个 shell 跑 `base64 -d > path`，把整份数据一路写进去，最后关连接。
        // 实测：关闭连接会把**最后一段**丢掉（205560 字节只到 204314），重试 3 次都一样。
        // 改成：分块用独立命令追加，每块都等命令回显确认，最后再核对总大小。
        final int CHUNK_BYTES = 8000;           // 每块原始字节：块小、往返少、不会把 OKAY 等丢
        final String MARK = "OK7f3a";
        exec("rm -f " + remotePath + " 2>/dev/null; : > " + remotePath);
        String b64 = Base64.getEncoder().encodeToString(data);
        final int chunkChars = (CHUNK_BYTES / 3) * 4;   // 4 的倍数，避免组边界
        int off = 0;
        int idx = 0;
        while (off < b64.length()) {
            int n = Math.min(chunkChars, b64.length() - off);
            String part = b64.substring(off, off + n);
            off += n;
            idx++;
            boolean okPart = false;
            for (int attempt = 1; attempt <= 3 && !okPart; attempt++) {
                String out = exec("printf '%s' '" + part + "' | base64 -d >> " + remotePath
                        + " 2>/dev/null && echo " + MARK);
                okPart = out != null && out.contains(MARK);
                if (!okPart) {
                    Log.w(TAG, "push " + remotePath + " chunk " + idx + " attempt " + attempt
                            + " failed: " + out);
                }
            }
            if (!okPart) {
                removeRemote(remotePath);
                throw new IOException("写入车机失败（第 " + idx + " 段校验失败），请重试");
            }
            long expect = Math.min(data.length, (long) idx * CHUNK_BYTES);
            long got = remoteSize(remotePath);
            if (got != expect) {
                Log.w(TAG, "chunk " + idx + " size mismatch got=" + got + " expect=" + expect);
                removeRemote(remotePath);
                throw new IOException("写入车机失败（第 " + idx + " 段大小不符），请重试");
            }
        }
        long remote = remoteSize(remotePath);
        Log.i(TAG, "pushed " + remotePath + " (" + data.length + " bytes, remote=" + remote + ")");
        if (remote != data.length) {
            removeRemote(remotePath);
            throw new IOException("写入车机失败（远端 " + remote + "/" + data.length
                    + " 字节，可能空间不足），请重试");
        }
    }

    /**
     * 大文件推送：先由 App 写到自己的外部目录（普通文件写，不经 adb），
     * 再用一条短命令 cp 到目标路径并校验大小。
     * 自定义 adb 客户端在"命令超过一个包"时会丢 OKAY、直接 Read timed out，
     * 所以大文件不能再走 exec 传数据。
     */
    boolean pushViaLocal(android.content.Context ctx, String remotePath, byte[] data, String mode)
            throws IOException {
        java.io.File dir = new java.io.File(ctx.getExternalFilesDir(null), "inst");
        if (!dir.exists() && !dir.mkdirs()) return false;
        java.io.File local = new java.io.File(dir, new java.io.File(remotePath).getName());
        try (java.io.FileOutputStream fo = new java.io.FileOutputStream(local)) {
            fo.write(data);
            fo.getFD().sync();
        }
        String src = local.getAbsolutePath();
        String cmd = "cp -f '" + src + "' " + remotePath + " && chmod " + mode + " " + remotePath
                + " && restorecon " + remotePath + " 2>/dev/null && stat -c %s " + remotePath;
        String out = exec(cmd);
        long remote = remoteSize(remotePath);
        Log.i(TAG, "pushViaLocal " + remotePath + " local=" + data.length + " remote=" + remote
                + " out=" + out.trim());
        if (remote != data.length) return false;
        try {
            local.delete();
        } catch (Exception ignored) {
        }
        return true;
    }

    /** 远端文件大小；取不到返回 -1 */
    long remoteSize(String remotePath) {
        try {
            String s = exec("stat -c %s " + remotePath + " 2>/dev/null || wc -c < " + remotePath);
            if (s == null) return -1;
            s = s.trim();
            if (s.isEmpty()) return -1;
            String first = s.split("\\s+")[0];
            return Long.parseLong(first);
        } catch (Exception e) {
            Log.w(TAG, "remoteSize: " + e);
            return -1;
        }
    }

    /** 删远端临时文件（安装失败/校验失败时清掉，别留个坏包给下次） */
    void removeRemote(String remotePath) {
        try {
            exec("rm -f " + remotePath);
        } catch (Exception e) {
            Log.w(TAG, "removeRemote: " + e);
        }
    }

    // ---------------- 协议基础 ----------------

    private static final class Packet {
        int cmd;
        int arg0;
        int arg1;
        byte[] data;
    }

    private Packet readPacket() throws IOException {
        byte[] head = new byte[24];
        in.readFully(head);
        ByteBuffer b = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
        Packet p = new Packet();
        p.cmd = b.getInt();
        p.arg0 = b.getInt();
        p.arg1 = b.getInt();
        int len = b.getInt();
        b.getInt();  // crc（不校验）
        b.getInt();  // magic
        if (len < 0 || len > 1024 * 1024) throw new IOException("非法包长度 " + len);
        p.data = new byte[len];
        if (len > 0) in.readFully(p.data);
        Log.i(TAG, "pkt " + cmdName(p.cmd) + " a0=" + p.arg0 + " a1=" + p.arg1 + " len=" + len);
        return p;
    }

    private void writePacket(int cmd, int arg0, int arg1, byte[] data) throws IOException {
        ByteBuffer b = ByteBuffer.allocate(24 + data.length).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(cmd);
        b.putInt(arg0);
        b.putInt(arg1);
        b.putInt(data.length);
        java.util.zip.CRC32 crc = new java.util.zip.CRC32();
        crc.update(data, 0, data.length);
        b.putInt((int) crc.getValue());
        b.putInt(cmd ^ 0xffffffff);
        b.put(data);
        out.write(b.array());
        out.flush();
    }

    private static String cmdName(int c) {
        switch (c) {
            case ID_CNXN: return "CNXN";
            case ID_AUTH: return "AUTH";
            case ID_OPEN: return "OPEN";
            case ID_OKAY: return "OKAY";
            case ID_CLSE: return "CLSE";
            case ID_WRTE: return "WRTE";
            default: return String.format("0x%08x", c);
        }
    }

    /** 一个 shell 流：写 stdin、读 stdout/stderr */
    final class Shell {
        private final int localId;
        private final int remoteId;
        private boolean closed = false;

        Shell(int localId, int remoteId) {
            this.localId = localId;
            this.remoteId = remoteId;
        }

        void write(byte[] data, int off, int len) throws IOException {
            byte[] chunk = new byte[len];
            System.arraycopy(data, off, chunk, 0, len);
            writePacket(ID_WRTE, localId, remoteId, chunk);
            waitOkay();
        }

        /** 等本流的流控 OKAY（每片必回，阻塞等，速度快） */
        private void waitOkay() throws IOException {
            while (true) {
                Packet p = readPacket();
                if (p.arg1 != localId) continue;
                if (p.cmd == ID_OKAY) return;
                if (p.cmd == ID_WRTE) {
                    writePacket(ID_OKAY, localId, remoteId, new byte[0]);
                    continue;
                }
                if (p.cmd == ID_CLSE) throw new IOException("连接被关闭");
            }
        }

        void closeWrite() throws IOException {
            writePacket(ID_CLSE, localId, remoteId, new byte[0]);
        }

        int read(byte[] buf) throws IOException {
            while (true) {
                Packet p;
                try {
                    p = readPacket();
                } catch (EOFException e) {
                    return -1;
                }
                // 只处理属于本流的包，其它流（可能还有别的 adb 客户端）丢弃
                if (p.cmd == ID_WRTE && p.arg0 == remoteId && p.arg1 == localId) {
                    writePacket(ID_OKAY, localId, remoteId, new byte[0]);
                    int len = Math.min(buf.length, p.data.length);
                    System.arraycopy(p.data, 0, buf, 0, len);
                    return len;
                }
                if (p.cmd == ID_CLSE && p.arg1 == localId) return -1;
            }
        }

        void drain() {
            byte[] buf = new byte[4096];
            try {
                while (read(buf) > 0) {
                    // 丢弃
                }
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }

        void close() {
            if (closed) return;
            closed = true;
            try {
                writePacket(ID_CLSE, localId, remoteId, new byte[0]);
            } catch (Exception e) {
            android.util.Log.w(TAG, e.toString(), e);
        }
        }
    }
}
