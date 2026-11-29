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

import java.io.BufferedReader;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;

public class MainActivity extends Activity {

    private static final int REQ_KO = 1001;

    private TextView logView;
    private TextView statusView;
    private ScrollView scrollView;

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        setContentView(R.layout.activity_main);

        logView = findViewById(R.id.log);
        statusView = findViewById(R.id.status);
        scrollView = findViewById(R.id.scroll);
        logView.setMovementMethod(new ScrollingMovementMethod());

        findViewById(R.id.btnCheck).setOnClickListener(v -> runSu("sh /data/adb/dastool.sh check"));
        findViewById(R.id.btnInstall).setOnClickListener(v -> installTools());
        findViewById(R.id.btnLoad).setOnClickListener(v -> pickKo());
        findViewById(R.id.btnCapOn).setOnClickListener(v -> runSu("sh /data/adb/dastool.sh cap on"));
        findViewById(R.id.btnCapSave).setOnClickListener(v -> runSu("sh /data/adb/dastool.sh cap save"));
        findViewById(R.id.btnCapOff).setOnClickListener(v -> runSu("sh /data/adb/dastool.sh cap off"));
        findViewById(R.id.btnExport).setOnClickListener(v -> exportCaptures());
        findViewById(R.id.btnClear).setOnClickListener(v -> logView.setText(""));

        append("dastool 1.0\n"
                + "· 装载驱动：选 ko → 走 ev 白名单 → 自动还原 kernelsu.ko\n"
                + "· 捕获镜像：开启捕获 → 跑那个加密的 .sh → 保存捕获\n"
                + "· 判据看 hks-dfd: kh_in_ret，1=放行，0=被拒；lsmod 不可信\n\n");

        installTools();
    }

    // ------------------------------------------------------------ 基础执行 --

    private void append(final String s) {
        runOnUiThread(() -> {
            logView.append(s);
            scrollView.post(() -> scrollView.fullScroll(View.FOCUS_DOWN));
        });
    }

    private void setStatus(final String s) {
        runOnUiThread(() -> statusView.setText(s));
    }

    private void runSu(final String cmd) {
        setStatus("执行中…");
        new Thread(() -> {
            StringBuilder sb = new StringBuilder();
            sb.append("\n$ ").append(cmd).append('\n');
            int rc = -1;
            try {
                Process p = new ProcessBuilder("su", "-c", cmd)
                        .redirectErrorStream(true)
                        .start();
                BufferedReader r = new BufferedReader(
                        new InputStreamReader(p.getInputStream(), "UTF-8"));
                String line;
                while ((line = r.readLine()) != null) {
                    sb.append(line).append('\n');
                }
                rc = p.waitFor();
            } catch (Exception e) {
                sb.append("异常: ").append(e.getMessage()).append('\n');
                sb.append("(装好内核 root 了吗？su 是否可用？)\n");
            }
            sb.append("[exit ").append(rc).append("]\n");
            append(sb.toString());
            setStatus(rc == 0 ? "完成" : "结束（exit " + rc + "）");
        }).start();
    }

    // ------------------------------------------------------------ 安装工具 --

    private void installTools() {
        setStatus("安装工具…");
        new Thread(() -> {
            StringBuilder sb = new StringBuilder("=== 释放内置文件 ===\n");
            sb.append(feedAsset("evcap.ko", "/data/adb/evcap.ko", "644"));
            sb.append(feedAsset("dastool.sh", "/data/adb/dastool.sh", "755"));
            append(sb.toString());
            setStatus("就绪");
            runSu("sh /data/adb/dastool.sh check");
        }).start();
    }

    private String feedAsset(String asset, String dest, String mode) {
        try {
            Process p = new ProcessBuilder("su", "-c",
                    "cat > " + dest + " && chmod " + mode + " " + dest).start();
            try (InputStream in = getAssets().open(asset);
                 OutputStream out = p.getOutputStream()) {
                byte[] buf = new byte[8192];
                int n;
                while ((n = in.read(buf)) > 0) {
                    out.write(buf, 0, n);
                }
            }
            int rc = p.waitFor();
            return (rc == 0 ? "  [ok] " : "  [x] ") + dest
                    + " (exit " + rc + ")\n";
        } catch (Exception e) {
            return "  [x] " + asset + ": " + e.getMessage() + "\n";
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
            append("打不开文件选择器: " + e.getMessage() + "\n");
        }
    }

    @Override
    protected void onActivityResult(int req, int res, Intent data) {
        super.onActivityResult(req, res, data);
        if (req == REQ_KO && res == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            pushAndLoad(uri, queryName(uri));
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

    private void pushAndLoad(final Uri uri, final String name) {
        setStatus("上传 " + name + " …");
        new Thread(() -> {
            String dest = "/data/local/tmp/upload.ko";
            int rc = -1;
            try {
                Process p = new ProcessBuilder("su", "-c", "cat > " + dest).start();
                try (InputStream in = getContentResolver().openInputStream(uri);
                     OutputStream out = p.getOutputStream()) {
                    if (in == null) {
                        throw new IllegalStateException("读不到文件");
                    }
                    byte[] buf = new byte[8192];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        out.write(buf, 0, n);
                    }
                }
                rc = p.waitFor();
            } catch (Exception e) {
                append("\n上传失败: " + e.getMessage() + "\n");
            }
            append("\n=== 装载 " + name + " ===\n上传 exit " + rc + "\n");
            if (rc == 0) {
                runSu("sh /data/adb/dastool.sh load " + dest);
            } else {
                setStatus("上传失败");
            }
        }).start();
    }

    // ------------------------------------------------------------ 导出 --

    private void exportCaptures() {
        runSu("mkdir -p /sdcard/Download && "
                + "cp -f /data/adb/ko_capture/*.ko /sdcard/Download/ 2>/dev/null; "
                + "ls -l /sdcard/Download/*.ko 2>/dev/null || echo '(还没有捕获文件)'");
    }
}
