package com.dastool;

import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Bundle;
import android.provider.OpenableColumns;
import android.text.method.ScrollingMovementMethod;
import android.view.View;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;

public class MainActivity extends Activity {

    private static final int REQ_KO = 1001;

    private static final File DIR = new File("/data/local/tmp/dastool");
    private static final File REQ = new File(DIR, "req");
    private static final File TMP = new File(DIR, "req.tmp");
    private static final File OUT = new File(DIR, "out");

    private static final String CMD_START =
            "adb shell su -c \"sh /data/adb/dastoold.sh\"";

    private TextView logView;
    private TextView chip;
    private ScrollView scrollView;
    private volatile boolean connected = false;

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        setContentView(R.layout.activity_main);

        logView = findViewById(R.id.log);
        chip = findViewById(R.id.chip);
        scrollView = findViewById(R.id.scroll);
        logView.setMovementMethod(new ScrollingMovementMethod());

        findViewById(R.id.btnReconnect).setOnClickListener(v -> connect());
        findViewById(R.id.btnCopy).setOnClickListener(v -> copyCmd());
        findViewById(R.id.btnInstall).setOnClickListener(v -> releaseTools());
        findViewById(R.id.btnLoad).setOnClickListener(v -> pickKo());
        findViewById(R.id.btnCapOn).setOnClickListener(v -> run("开启捕获",
                "sh /data/adb/dastool.sh cap on"));
        findViewById(R.id.btnCapSave).setOnClickListener(v -> run("保存捕获",
                "sh /data/adb/dastool.sh cap save"));
        findViewById(R.id.btnCapOff).setOnClickListener(v -> run("关闭捕获",
                "sh /data/adb/dastool.sh cap off"));
        findViewById(R.id.btnExport).setOnClickListener(v -> run("导出",
                "mkdir -p /sdcard/Download && cp -f /data/adb/ko_capture/*.ko /sdcard/Download/ 2>/dev/null; "
                        + "ls -l /sdcard/Download/*.ko 2>/dev/null || echo '(还没有捕获文件)'"));
        findViewById(R.id.btnClear).setOnClickListener(v -> logView.setText(""));

        log("dastool 1.0\n");
        log("用法：① 连上 root 服务 → ② 释放工具 → ③ 装驱动 / ④ 抓镜像\n\n");
        connect();
    }

    // ------------------------------------------------------------ 执行通道 --

    private void connect() {
        log("正在连接 root 服务…\n");
        new Thread(() -> {
            String r = exec("echo pong", 3000);
            if (r != null && r.contains("pong")) {
                connected = true;
                ui(() -> {
                    chip.setText("root 服务已连接");
                    chip.setBackgroundResource(R.drawable.bg_chip_ok);
                    chip.setTextColor(0xFF7BE495);
                });
                log("[ok] root 服务已连接\n");
                String st = exec("sh /data/adb/dastool.sh state", 8000);
                if (st != null) {
                    log(st + "\n");
                } else {
                    log("[!] 工具文件还没释放，点 ② 释放到 /data/adb\n");
                }
            } else {
                connected = false;
                ui(() -> {
                    chip.setText("root 服务未连接");
                    chip.setBackgroundResource(R.drawable.bg_chip_bad);
                    chip.setTextColor(0xFFFF8A80);
                });
                log("[x] 没连上。先在电脑上执行一次：\n    " + CMD_START + "\n"
                        + "    然后点「重新连接」\n");
            }
        }).start();
    }

    /** 写命令到 req，等 daemon 把结果写回 out。返回 null 表示超时/未连接。 */
    private String exec(String cmd, int timeoutMs) {
        String token = "T" + System.currentTimeMillis();
        try {
            if (!DIR.isDirectory()) {
                return null;
            }
            FileOutputStream fos = new FileOutputStream(TMP);
            fos.write((token + "\n" + cmd + "\n").getBytes("UTF-8"));
            fos.close();
            if (!TMP.renameTo(REQ)) {
                REQ.delete();
                if (!TMP.renameTo(REQ)) {
                    return null;
                }
            }
        } catch (Exception e) {
            return null;
        }
        long end = System.currentTimeMillis() + timeoutMs;
        while (System.currentTimeMillis() < end) {
            String s = readOut();
            if (s != null && s.startsWith(token)) {
                return s.substring(token.length()).trim();
            }
            try {
                Thread.sleep(120);
            } catch (InterruptedException ignored) {
            }
        }
        return null;
    }

    private String readOut() {
        try {
            if (!OUT.isFile() || OUT.length() == 0) {
                return null;
            }
            FileInputStream in = new FileInputStream(OUT);
            byte[] buf = new byte[(int) OUT.length()];
            int n = in.read(buf);
            in.close();
            return new String(buf, 0, Math.max(n, 0), "UTF-8");
        } catch (Exception e) {
            return null;
        }
    }

    private void run(String title, String cmd) {
        log("— " + title + " —\n");
        new Thread(() -> {
            String r = exec(cmd, 120000);
            log(r == null ? "[x] 没有响应，先看 ① 的 root 服务连上没有\n" : r + "\n");
        }).start();
    }

    // ------------------------------------------------------------ 复制命令 --

    private void copyCmd() {
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        cm.setPrimaryClip(ClipData.newPlainText("dastool", CMD_START));
        Toast.makeText(this, "已复制", Toast.LENGTH_SHORT).show();
    }

    // ------------------------------------------------------------ 释放工具 --

    private void releaseTools() {
        log("— 释放工具文件 —\n");
        new Thread(() -> {
            if (!connected) {
                log("[x] 先连上 root 服务\n");
                return;
            }
            if (!DIR.isDirectory() && !DIR.mkdirs()) {
                log("[x] 建不了 " + DIR + "（root 服务没起来？）\n");
                return;
            }
            boolean ok1 = stage("dastool.sh");
            boolean ok2 = stage("evcap.ko");
            boolean ok3 = stage("dastoold.sh");
            if (!ok1 || !ok2 || !ok3) {
                log("[x] 内置文件解压失败\n");
                return;
            }
            String cmd = "cp " + DIR + "/dastool.sh /data/adb/dastool.sh && chmod 755 /data/adb/dastool.sh; "
                    + "cp " + DIR + "/evcap.ko /data/adb/evcap.ko && chmod 644 /data/adb/evcap.ko; "
                    + "cp " + DIR + "/dastoold.sh /data/adb/dastoold.sh && chmod 755 /data/adb/dastoold.sh; "
                    + "ls -l /data/adb/dastool.sh /data/adb/evcap.ko /data/adb/dastoold.sh";
            String r = exec(cmd, 20000);
            log(r == null ? "[x] 没有响应\n" : r + "\n");
        }).start();
    }

    /** 把 assets 里的文件写到 DIR（应用对该目录有写权限） */
    private boolean stage(String name) {
        try (InputStream in = getAssets().open(name);
             OutputStream out = new FileOutputStream(new File(DIR, name))) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
            return true;
        } catch (Exception e) {
            log("[x] " + name + ": " + e.getMessage() + "\n");
            return false;
        }
    }

    // ------------------------------------------------------------ 装载 ko --

    private void pickKo() {
        if (!connected) {
            log("[x] 先连上 root 服务\n");
            return;
        }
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
            log("— 装载 " + name + " —\n");
            new Thread(() -> {
                File dest = new File(DIR, "upload.ko");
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
                log("已暂存 " + dest.length() + " 字节\n");
                String r = exec("sh /data/adb/dastool.sh load " + dest, 180000);
                log(r == null ? "[x] 没有响应\n" : r + "\n");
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

    private void log(final String s) {
        ui(() -> {
            logView.append(s);
            scrollView.post(() -> scrollView.fullScroll(View.FOCUS_DOWN));
        });
    }

    private void ui(Runnable r) {
        runOnUiThread(r);
    }
}
