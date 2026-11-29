package com.dastool;

import android.app.Activity;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.text.method.ScrollingMovementMethod;
import android.view.View;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

public class MainActivity extends Activity {

    private static final int REQ_KO = 1001;

    /* 静默兜底通道（仅当 su 无法执行时才用，界面上不出现） */
    private static final File CH_DIR = new File("/data/local/tmp/dastool");
    private static final File CH_REQ = new File(CH_DIR, "req");
    private static final File CH_TMP = new File(CH_DIR, "req.tmp");
    private static final File CH_OUT = new File(CH_DIR, "out");

    private static final int MODE_UNKNOWN = 0;
    private static final int MODE_SU = 1;
    private static final int MODE_CHANNEL = 2;

    private TextView logView;
    private TextView chip;
    private ScrollView scrollView;
    private int rootMode = MODE_UNKNOWN;

    /* 一项任务执行期间锁住所有按钮，避免用户抢在装载完成前点保存 */
    private volatile boolean busy = false;
    private final java.util.List<View> actionViews = new java.util.ArrayList<>();

    /* 保存前先等缓冲区有数据（最多 30 秒），避免"点太早"报空 */
    private static final String WAIT_AND_SAVE =
            "i=0; while [ $i -lt 30 ]; do "
                    + "n=$(cat /proc/opensesame_cap 2>/dev/null | wc -c); "
                    + "if [ \"$n\" -gt 0 ]; then break; fi; "
                    + "sleep 1; i=$((i+1)); done; "
                    + "sh /data/adb/dastool.sh cap save";

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        setContentView(R.layout.activity_main);

        logView = findViewById(R.id.log);
        chip = findViewById(R.id.chip);
        scrollView = findViewById(R.id.scroll);
        logView.setMovementMethod(new ScrollingMovementMethod());

        int[] ids = {R.id.btnRecheck, R.id.btnInstall, R.id.btnLoad,
                R.id.btnCapOn, R.id.btnCapSave, R.id.btnCapOff, R.id.btnExport};
        for (int id : ids) {
            actionViews.add(findViewById(id));
        }

        findViewById(R.id.btnRecheck).setOnClickListener(v -> checkRoot());
        findViewById(R.id.btnInstall).setOnClickListener(v -> releaseTools());
        findViewById(R.id.btnLoad).setOnClickListener(v -> pickKo());
        findViewById(R.id.btnCapOn).setOnClickListener(v -> run("开启捕获",
                "sh /data/adb/dastool.sh cap on"));
        findViewById(R.id.btnCapSave).setOnClickListener(v -> run("保存捕获", WAIT_AND_SAVE));
        findViewById(R.id.btnCapOff).setOnClickListener(v -> run("关闭捕获",
                "sh /data/adb/dastool.sh cap off"));
        findViewById(R.id.btnExport).setOnClickListener(v -> run("导出",
                "mkdir -p /sdcard/Download; cp -f /data/adb/ko_capture/*.ko /sdcard/Download/ 2>/dev/null; "
                        + "ls -l /sdcard/Download/*.ko 2>/dev/null || echo '(还没有捕获文件)'"));
        findViewById(R.id.btnClear).setOnClickListener(v -> logView.setText(""));

        log("dastool 1.1\n");
        log("① 释放工具 → ② 装驱动 / ③ 抓镜像\n\n");
        checkRoot();
    }

    // ------------------------------------------------------------ root 检测 --

    private void checkRoot() {
        if (!beginBusy()) {
            return;
        }
        log("检测 root…\n");
        new Thread(() -> {
            try {
                String r = execSu("id -u", 40000);
                boolean ok = r != null && "0".equals(firstLine(r));
                if (ok) {
                    rootMode = MODE_SU;
                    setChip(true, "root 已授权");
                    log("[ok] root 已授权（uid 0）\n");
                    String st = exec("sh /data/adb/dastool.sh state", 10000);
                    if (st != null && !st.contains("[exit 127]")) {
                        log(st + "\n");
                    } else {
                        log("[!] 工具文件还没释放，点 ① 释放一次\n");
                    }
                } else if (r != null) {
                    setChip(false, "root 被拒绝");
                    log("[x] su 有响应但不是 root：" + r.trim() + "\n"
                            + "    在 KernelSU 管理器里给 dastool 授权后点「重新检测」\n");
                } else {
                    // su 执行不了，试静默通道
                    String c = execChannel("echo pong", 3000);
                    if (c != null && c.contains("pong")) {
                        rootMode = MODE_CHANNEL;
                        setChip(true, "root 已就绪");
                        log("[ok] 已通过后台通道获得 root\n");
                    } else {
                        setChip(false, "未获得 root");
                        log("[x] 拿不到 root。确认 KernelSU 已给本应用授权，然后点「重新检测」。\n");
                    }
                }
            } finally {
                endBusy();
            }
        }).start();
    }

    private void setChip(final boolean good, final String text) {
        runOnUiThread(() -> {
            chip.setText(text);
            chip.setBackgroundResource(good ? R.drawable.bg_chip_ok : R.drawable.bg_chip_bad);
            chip.setTextColor(good ? 0xFF7BE495 : 0xFFFF8A80);
        });
    }

    // ------------------------------------------------------------ 执行 --

    private String exec(String cmd, int timeoutMs) {
        if (rootMode != MODE_CHANNEL) {
            String r = execSu(cmd, timeoutMs);
            if (r != null) {
                rootMode = MODE_SU;
                return r;
            }
        }
        String r = execChannel(cmd, timeoutMs);
        if (r != null && rootMode == MODE_UNKNOWN) {
            rootMode = MODE_CHANNEL;
        }
        return r;
    }

    /** 直接 su -c 执行；进程起不来（IOException）返回 null */
    private String execSu(String cmd, int timeoutMs) {
        Process p;
        try {
            p = new ProcessBuilder("su", "-c", cmd).redirectErrorStream(true).start();
        } catch (Exception e) {
            return null;
        }
        final Process fp = p;
        Thread killer = new Thread(() -> {
            try {
                Thread.sleep(timeoutMs);
                fp.destroy();
            } catch (Exception ignored) {
            }
        });
        killer.setDaemon(true);
        killer.start();

        try {
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            InputStream in = p.getInputStream();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) {
                bos.write(buf, 0, n);
            }
            int rc = p.waitFor();
            killer.interrupt();
            String s = bos.toString("UTF-8");
            if (!s.isEmpty() && !s.endsWith("\n")) {
                s += "\n";
            }
            return s + "[exit " + rc + "]\n";
        } catch (Exception e) {
            return null;
        }
    }

    /** 文件通道兜底：写命令 → 等结果 */
    private String execChannel(String cmd, int timeoutMs) {
        String token = "T" + System.currentTimeMillis();
        try {
            if (!CH_DIR.isDirectory()) {
                return null;
            }
            FileOutputStream fos = new FileOutputStream(CH_TMP);
            fos.write((token + "\n" + cmd + "\n").getBytes("UTF-8"));
            fos.close();
            if (!CH_TMP.renameTo(CH_REQ)) {
                CH_REQ.delete();
                if (!CH_TMP.renameTo(CH_REQ)) {
                    return null;
                }
            }
        } catch (Exception e) {
            return null;
        }
        long end = System.currentTimeMillis() + timeoutMs;
        while (System.currentTimeMillis() < end) {
            String s = readChannelOut();
            if (s != null && s.startsWith(token)) {
                return s.substring(token.length()).trim() + "\n";
            }
            try {
                Thread.sleep(120);
            } catch (InterruptedException ignored) {
            }
        }
        return null;
    }

    private String readChannelOut() {
        try {
            if (!CH_OUT.isFile() || CH_OUT.length() == 0) {
                return null;
            }
            FileInputStream in = new FileInputStream(CH_OUT);
            byte[] buf = new byte[(int) CH_OUT.length()];
            int n = in.read(buf);
            in.close();
            return new String(buf, 0, Math.max(n, 0), "UTF-8");
        } catch (Exception e) {
            return null;
        }
    }

    private void run(String title, String cmd) {
        if (!beginBusy()) {
            return;
        }
        log("— " + title + " —\n");
        new Thread(() -> {
            try {
                String r = exec(cmd, 300000);
                log(r == null ? "[x] 没有响应（root 授权了吗？）\n" : r + "\n");
            } finally {
                endBusy();
            }
        }).start();
    }

    /** 同一时刻只允许一个任务；返回 false 表示正忙。 */
    private boolean beginBusy() {
        synchronized (actionViews) {
            if (busy) {
                log("[!] 上一项还在执行，等它跑完再点\n");
                return false;
            }
            busy = true;
        }
        runOnUiThread(() -> {
            for (View v : actionViews) {
                v.setEnabled(false);
                v.setAlpha(0.45f);
            }
        });
        return true;
    }

    private void endBusy() {
        synchronized (actionViews) {
            busy = false;
        }
        runOnUiThread(() -> {
            for (View v : actionViews) {
                v.setEnabled(true);
                v.setAlpha(1f);
            }
        });
    }

    // ------------------------------------------------------------ 释放工具 --

    private void releaseTools() {
        if (!beginBusy()) {
            return;
        }
        log("— 释放工具文件 —\n");
        new Thread(() -> {
            try {
                File cache = getCacheDir();
                if (!stage("dastool.sh", new File(cache, "dastool.sh"))
                        || !stage("evcap.ko", new File(cache, "evcap.ko"))) {
                    log("[x] 内置文件解压失败\n");
                    return;
                }
                String cmd = "cp " + cache + "/dastool.sh /data/adb/dastool.sh && chmod 755 /data/adb/dastool.sh; "
                        + "cp " + cache + "/evcap.ko /data/adb/evcap.ko && chmod 644 /data/adb/evcap.ko; "
                        + "ls -l /data/adb/dastool.sh /data/adb/evcap.ko";
                String r = exec(cmd, 30000);
                log(r == null ? "[x] 没有响应（root 授权了吗？）\n" : r + "\n");
            } finally {
                endBusy();
            }
        }).start();
    }

    private boolean stage(String asset, File dest) {
        try (InputStream in = getAssets().open(asset);
             OutputStream out = new FileOutputStream(dest)) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
            return true;
        } catch (Exception e) {
            log("[x] " + asset + ": " + e.getMessage() + "\n");
            return false;
        }
    }

    // ------------------------------------------------------------ 装载 ko --

    private void pickKo() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        try {
            startActivityForResult(i, REQ_KO);
        } catch (Exception e) {
            log("[x] 打不开文件选择器: " + e.getMessage() + "\n");
        }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == REQ_KO && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            final String name = queryName(uri);
            if (!beginBusy()) {
                return;
            }
            log("— 装载 " + name + " —\n");
            log("正在走 ev 白名单，大约 10~40 秒，别点别的按钮…\n");
            new Thread(() -> {
                try {
                    File dest = new File(getCacheDir(), "upload.ko");
                    try (InputStream in = getContentResolver().openInputStream(uri);
                         OutputStream out = new FileOutputStream(dest)) {
                        if (in == null) {
                            throw new IllegalStateException("读不到文件");
                        }
                        byte[] buf = new byte[16384];
                        int n;
                        while ((n = in.read(buf)) > 0) {
                            out.write(buf, 0, n);
                        }
                    } catch (Exception e) {
                        log("[x] 复制到设备失败: " + e.getMessage() + "\n");
                        return;
                    }
                    log("已暂存 " + dest.length() + " 字节\n\n");
                    String r = exec("sh /data/adb/dastool.sh load " + dest, 240000);
                    log(r == null ? "[x] 没有响应\n" : r + "\n");
                } finally {
                    endBusy();
                }
            }).start();
        }
    }

    private String queryName(Uri uri) {
        String n = null;
        try (Cursor c = getContentResolver().query(uri, null, null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int idx = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) {
                    n = c.getString(idx);
                }
            }
        } catch (Exception ignored) {
        }
        return n == null ? "upload.ko" : n;
    }

    // ------------------------------------------------------------ 小工具 --

    private static String firstLine(String s) {
        int i = s.indexOf('\n');
        return (i < 0 ? s : s.substring(0, i)).trim();
    }

    private void log(final String s) {
        runOnUiThread(() -> {
            logView.append(s);
            scrollView.post(() -> scrollView.fullScroll(View.FOCUS_DOWN));
        });
    }
}
