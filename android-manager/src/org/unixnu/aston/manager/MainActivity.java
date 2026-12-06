package org.unixnu.aston.manager;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.text.InputType;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.io.File;
import java.io.IOException;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Main UI for on-device Aston UniXNU partition inspection, kernel log extraction, safe incremental flashing,
 * stable rollback, and Slot B rebooting without requiring a PC.
 */
public final class MainActivity extends Activity {
    private static final int REQ_PICK_IMAGE = 1001;
    private static final String STABLE_BACKUP_SD = "/sdcard/Download/UniXNU/backups/payload-0cc9d55-stable.img";
    private static final String STABLE_BACKUP_DATA = "/data/unixnu-images/backups/payload-0cc9d55-stable.img";
    private static final String STABLE_BACKUP_SHA =
            "ed726b14d8f3c1feb650d9acc28da9f6d7dadd5ba38913b6f2b6c15c1c1ae498";

    private final ExecutorService executor = Executors.newSingleThreadExecutor();
    private final List<Button> actionButtons = new ArrayList<>();

    private TextView statusOutput;
    private TextView logOutput;
    private TextView selectedImageView;
    private TextView flashOutput;
    private EditText urlInput;
    private EditText tokenInput;
    private EditText expectedShaInput;

    private File selectedLocalImage;
    private String lastAiSummary = "";
    private File lastZipFile;
    private boolean busy = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        ScrollView scroll = new ScrollView(this);
        scroll.setBackgroundColor(Color.parseColor("#0D1117"));

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(16);
        root.setPadding(pad, pad, pad, pad * 2);
        scroll.addView(root, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        TextView title = new TextView(this);
        title.setText("UniXNU Ace 3 管理器 (Slot A Root)");
        title.setTextColor(Color.parseColor("#E6EDF3"));
        title.setTextSize(20);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        root.addView(title);

        TextView sub = new TextView(this);
        sub.setText("脱离电脑：安全读写 /dev/block/sda15、导出 SHLOG 给网页版 Antigravity、切槽进 iOS");
        sub.setTextColor(Color.parseColor("#8B949E"));
        sub.setTextSize(12);
        sub.setPadding(0, dp(4), 0, dp(12));
        root.addView(sub);

        // Card 1: Device & Partition Status + Slot Switch
        LinearLayout card1 = makeCard("1. 设备校验与切槽 (boot_a / boot_b / sda15)");
        LinearLayout row1 = makeButtonRow();
        row1.addView(makeButton("刷新分区体检", "#2F81F7", v -> runInspect()), weight1());
        row1.addView(spacer(dp(8)));
        row1.addView(makeButton("切 Slot B 重启进 iOS", "#8957E5", v -> confirmSlotSwitch()), weight1());
        card1.addView(row1);
        statusOutput = makeMonoBox("点击「刷新分区体检」读取当前 sda15 与 boot 分区状态...");
        card1.addView(statusOutput);
        root.addView(card1);

        // Card 2: Kernel Log Extraction
        LinearLayout card2 = makeCard("2. 读取 iOS 留存内核日志 (SHLOG001 / AstonProbe)");
        LinearLayout row2 = makeButtonRow();
        row2.addView(makeButton("读取并保存日志", "#238636", v -> runPullLogs()), weight1());
        row2.addView(spacer(dp(8)));
        row2.addView(makeButton("复制精简日志", "#21262D", v -> copyAiSummary()), weight1());
        row2.addView(spacer(dp(8)));
        row2.addView(makeButton("分享日志 ZIP", "#21262D", v -> shareLogZip()), weight1());
        card2.addView(row2);
        logOutput = makeMonoBox("日志将自动保存到 /sdcard/Download/UniXNU-Logs/，也可直接复制或分享给网页端 AI。");
        card2.addView(logOutput);
        root.addView(card2);

        // Card 3: Safe Incremental Flash
        LinearLayout card3 = makeCard("3. 安全差分刷写 Payload (只写 176MiB Payload 与偏移 0)");
        selectedImageView = new TextView(this);
        selectedImageView.setTextColor(Color.parseColor("#79C0FF"));
        selectedImageView.setTextSize(12);
        selectedImageView.setText("未选择镜像");
        selectedImageView.setPadding(0, dp(4), 0, dp(8));
        card3.addView(selectedImageView);

        LinearLayout row3a = makeButtonRow();
        row3a.addView(makeButton("从 Download/UniXNU 选镜像", "#21262D", v -> pickFromDownloadFolder()), weight1());
        row3a.addView(spacer(dp(8)));
        row3a.addView(makeButton("文件选择器 (.img)", "#21262D", v -> openDocumentPicker()), weight1());
        card3.addView(row3a);

        urlInput = makeEditText("可选：云端 payload-dualboot.img 下载 URL", InputType.TYPE_TEXT_VARIATION_URI);
        tokenInput = makeEditText("可选：Bearer Token 鉴权密钥", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        expectedShaInput = makeEditText("可选：预期 64 位 SHA-256（填了则强制核对）", InputType.TYPE_CLASS_TEXT);
        card3.addView(urlInput);
        card3.addView(tokenInput);
        card3.addView(expectedShaInput);

        LinearLayout row3b = makeButtonRow();
        row3b.addView(makeButton("从云端 URL 下载", "#1F6FEB", v -> runDownloadUrl()), weight1());
        row3b.addView(spacer(dp(8)));
        row3b.addView(makeButton("仅预检差分", "#21262D", v -> runFlash(true)), weight1());
        row3b.addView(spacer(dp(8)));
        row3b.addView(makeButton("开始安全刷写", "#D29922", v -> confirmFlash(false)), weight1());
        card3.addView(row3b);

        flashOutput = makeMonoBox("写入前强制校验 boot_a / boot_b / OS首页(1MiB) / SHNGDATA；全量回读一致后再更新 SHNGROOT。");
        card3.addView(flashOutput);
        root.addView(card3);

        // Card 4: One-tap Stable Rollback
        LinearLayout card4 = makeCard("4. 救砖回滚：恢复 0cc9d55 稳定亮度版");
        TextView rbNote = new TextView(this);
        rbNote.setText("稳定基线路径: " + STABLE_BACKUP_DATA + " (或 " + STABLE_BACKUP_SD + ")\nSHA-256: " + STABLE_BACKUP_SHA);
        rbNote.setTextColor(Color.parseColor("#8B949E"));
        rbNote.setTextSize(11);
        rbNote.setPadding(0, dp(2), 0, dp(8));
        card4.addView(rbNote);
        card4.addView(makeButton("一键回滚到 0cc9d55 稳定版", "#B62324", v -> confirmRollback()));
        root.addView(card4);

        setContentView(scroll);

        executor.execute(() -> {
            try {
                String found = RootShell.execText(
                        "for p in /data/unixnu-images/payload-merged-camera-sideload.img /sdcard/Download/UniXNU/payload-merged-camera-sideload.img; do "
                                + "[ -f \"$p\" ] && echo \"$p\" && break; done");
                if (!found.isEmpty()) {
                    runOnUiThread(() -> selectedImageView.setText("默认已发现镜像（点击「预检」或「刷写」前会自动载入）: " + found));
                    stageRootPathForUse(found);
                }
            } catch (IOException ignored) {
            }
        });
    }

    @Override
    protected void onDestroy() {
        super.onDestroy();
        executor.shutdownNow();
    }

    private void runInspect() {
        runTask(statusOutput, () -> {
            String res = PartitionManager.inspectStatus();
            setOutput(statusOutput, res);
        });
    }

    private void runPullLogs() {
        runTask(logOutput, () -> {
            PartitionManager.LogPullResult res = PartitionManager.pullLogs(
                    this, 4, msg -> setOutput(logOutput, msg));
            lastAiSummary = res.aiSummary;
            lastZipFile = res.zipFile;
            setOutput(logOutput, "已保存到: " + res.sdcardDir + "\nZIP: " + res.zipFile.getName()
                    + "\n\n" + res.aiSummary);
        });
    }

    private void copyAiSummary() {
        if (lastAiSummary == null || lastAiSummary.isEmpty()) {
            toast("请先点击「读取并保存日志」");
            return;
        }
        ClipboardManager cm = (ClipboardManager) getSystemService(CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("UniXNU Diagnostic Summary", lastAiSummary));
            toast("已复制精简诊断日志，可直接粘贴给网页版 Antigravity");
        }
    }

    private void shareLogZip() {
        if (lastZipFile == null || !lastZipFile.isFile()) {
            toast("请先点击「读取并保存日志」");
            return;
        }
        try {
            Uri uri = LogFileProvider.uriFor(new File(getFilesDir(), "shared-logs"), lastZipFile);
            Intent intent = new Intent(Intent.ACTION_SEND);
            intent.setType("application/zip");
            intent.putExtra(Intent.EXTRA_STREAM, uri);
            intent.putExtra(Intent.EXTRA_SUBJECT, lastZipFile.getName());
            intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
            startActivity(Intent.createChooser(intent, "发送 UniXNU 日志 ZIP"));
        } catch (IOException e) {
            toast("分享失败: " + e.getMessage());
        }
    }

    private void pickFromDownloadFolder() {
        runTask(flashOutput, () -> {
            String out = RootShell.execText(
                    "ls -1 /data/unixnu-images/*.img /data/unixnu-images/backups/*.img "
                            + "/sdcard/Download/UniXNU/*.img /sdcard/Download/UniXNU/backups/*.img 2>/dev/null || true");
            List<String> paths = new ArrayList<>();
            for (String line : out.split("\n")) {
                String t = line.trim();
                if (!t.isEmpty() && t.endsWith(".img") && !paths.contains(t)) paths.add(t);
            }
            runOnUiThread(() -> {
                if (paths.isEmpty()) {
                    setOutput(flashOutput, "/data/unixnu-images 与 /sdcard/Download/UniXNU 下暂未找到 .img 文件");
                    return;
                }
                String[] arr = paths.toArray(new String[0]);
                new AlertDialog.Builder(this)
                        .setTitle("选择镜像文件")
                        .setItems(arr, (d, which) -> stageRootPathForUse(arr[which]))
                        .show();
            });
        });
    }

    private void stageRootPathForUse(String srcPath) {
        runTask(flashOutput, () -> {
            File dest = new File(getCacheDir(), "staged-selected.img");
            setOutput(flashOutput, "正在校验并导入 " + srcPath + " ...");
            String sizeStr = RootShell.execText("wc -c < " + RootShell.shQuote(srcPath));
            long size = Long.parseLong(sizeStr.trim());
            if (size != PartitionCodec.PAYLOAD_BYTES) {
                throw new IOException("文件大小不是 184549376 字节: " + size);
            }
            RootShell.execText("cp " + RootShell.shQuote(srcPath) + " " + RootShell.shQuote(dest.getAbsolutePath())
                    + " && chmod 0644 " + RootShell.shQuote(dest.getAbsolutePath()));
            String sha = RootShell.execText("sha256sum " + RootShell.shQuote(dest.getAbsolutePath())).split("\\s+")[0];
            runOnUiThread(() -> {
                setSelectedImage(dest);
                selectedImageView.setText("已选镜像: " + srcPath + "\nSHA-256: " + sha);
                setOutput(flashOutput, "镜像已就绪，可先点「仅预检差分」或直接「开始安全刷写」。");
            });
        });
    }

    private void openDocumentPicker() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, REQ_PICK_IMAGE);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_PICK_IMAGE && resultCode == RESULT_OK && data != null && data.getData() != null) {
            Uri uri = data.getData();
            runTask(flashOutput, () -> {
                File dest = new File(getCacheDir(), "picked-payload.img");
                PartitionManager.copyUriToFile(this, uri, dest, msg -> setOutput(flashOutput, msg));
                runOnUiThread(() -> {
                    setSelectedImage(dest);
                    setOutput(flashOutput, "已从文件选择器导入 176 MiB 镜像，点击「开始安全刷写」或「仅预检差分」。");
                });
            });
        }
    }

    private void runDownloadUrl() {
        String url = urlInput.getText().toString().trim();
        String token = tokenInput.getText().toString().trim();
        if (url.isEmpty()) {
            toast("请先填写下载 URL");
            return;
        }
        runTask(flashOutput, () -> {
            File dest = new File(getCacheDir(), "cloud-payload.img");
            PartitionManager.downloadImageFromUrl(url, token, dest, msg -> setOutput(flashOutput, msg));
            runOnUiThread(() -> {
                setSelectedImage(dest);
                setOutput(flashOutput, "云端镜像下载完成 (176 MiB)，可点击「仅预检差分」或「开始安全刷写」。");
            });
        });
    }

    private void confirmFlash(boolean dryRun) {
        if (selectedLocalImage == null || !selectedLocalImage.isFile()) {
            toast("请先选择或下载 176 MiB 镜像");
            return;
        }
        new AlertDialog.Builder(this)
                .setTitle("确认安全差分刷写 sda15")
                .setMessage("仅对比写入 Payload 差异块并更新偏移 0 SHNGROOT 头；绝不修改 boot_a / boot_b / OS / SHNGDATA。\n确认继续？")
                .setPositiveButton("确认刷写", (d, w) -> runFlash(dryRun))
                .setNegativeButton("取消", null)
                .show();
    }

    private void runFlash(boolean dryRun) {
        if (selectedLocalImage == null || !selectedLocalImage.isFile()) {
            toast("请先选择或下载 176 MiB 镜像");
            return;
        }
        String exp = expectedShaInput.getText().toString().trim();
        runTask(flashOutput, () -> {
            String res = PartitionManager.flashPayloadImage(
                    this, selectedLocalImage, exp, dryRun, msg -> setOutput(flashOutput, msg));
            setOutput(flashOutput, res);
        });
    }

    private void confirmRollback() {
        new AlertDialog.Builder(this)
                .setTitle("确认回滚到 0cc9d55 稳定版")
                .setMessage("将自动查找稳定版备份镜像并校验回滚 Payload。\n确认继续？")
                .setPositiveButton("确认回滚", (d, w) -> runTask(flashOutput, () -> {
                    String backupPath = RootShell.execText(
                            "for p in " + RootShell.shQuote(STABLE_BACKUP_DATA) + " "
                                    + RootShell.shQuote(STABLE_BACKUP_SD) + "; do "
                                    + "[ -f \"$p\" ] && echo \"$p\" && break; done");
                    if (backupPath.isEmpty()) {
                        throw new IOException("未找到 0cc9d55 稳定版镜像：" + STABLE_BACKUP_DATA + " 或 " + STABLE_BACKUP_SD);
                    }
                    File dest = new File(getCacheDir(), "rollback-0cc9d55.img");
                    RootShell.execText("cp " + RootShell.shQuote(backupPath) + " "
                            + RootShell.shQuote(dest.getAbsolutePath()) + " && chmod 0644 "
                            + RootShell.shQuote(dest.getAbsolutePath()));
                    String res = PartitionManager.flashPayloadImage(
                            this, dest, STABLE_BACKUP_SHA, false, msg -> setOutput(flashOutput, msg));
                    setOutput(flashOutput, res);
                }))
                .setNegativeButton("取消", null)
                .show();
    }

    private void confirmSlotSwitch() {
        new AlertDialog.Builder(this)
                .setTitle("切换到 Slot B 并重启进入 iOS")
                .setMessage("将校验当前槽位为 0 (Slot A)，设置 active boot slot 为 1 (Slot B) 并立即重启。\n"
                        + "（从 iOS 切回 Android 需在开机菜单选 Switch to Android (Slot A)）")
                .setPositiveButton("切槽并重启", (d, w) -> runTask(statusOutput, PartitionManager::switchToSlotBAndReboot))
                .setNegativeButton("取消", null)
                .show();
    }

    private void setSelectedImage(File file) {
        selectedLocalImage = file;
        selectedImageView.setText("已选镜像: " + file.getAbsolutePath() + " (" + file.length() + " B)");
    }

    private interface ThrowingTask {
        void run() throws Exception;
    }

    private void runTask(TextView target, ThrowingTask task) {
        if (busy) {
            toast("有任务正在执行，请稍候");
            return;
        }
        setBusy(true);
        executor.execute(() -> {
            try {
                task.run();
            } catch (Throwable t) {
                setOutput(target, "ERROR: " + t.getMessage());
            } finally {
                runOnUiThread(() -> setBusy(false));
            }
        });
    }

    private void setBusy(boolean b) {
        busy = b;
        for (Button btn : actionButtons) {
            btn.setEnabled(!b);
            btn.setAlpha(b ? 0.55f : 1.0f);
        }
    }

    private void setOutput(TextView tv, String text) {
        runOnUiThread(() -> tv.setText(text));
    }

    private void toast(String msg) {
        runOnUiThread(() -> android.widget.Toast.makeText(this, msg, android.widget.Toast.LENGTH_SHORT).show());
    }

    private LinearLayout makeCard(String heading) {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#161B22"));
        bg.setCornerRadius(dp(12));
        bg.setStroke(dp(1), Color.parseColor("#30363D"));
        card.setBackground(bg);
        int p = dp(12);
        card.setPadding(p, p, p, p);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(12);
        card.setLayoutParams(lp);

        TextView tv = new TextView(this);
        tv.setText(heading);
        tv.setTextColor(Color.parseColor("#E6EDF3"));
        tv.setTextSize(15);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setPadding(0, 0, 0, dp(8));
        card.addView(tv);
        return card;
    }

    private LinearLayout makeButtonRow() {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(8);
        row.setLayoutParams(lp);
        return row;
    }

    private Button makeButton(String text, String colorHex, View.OnClickListener listener) {
        Button b = new Button(this);
        b.setText(text);
        b.setAllCaps(false);
        b.setTextColor(Color.WHITE);
        b.setTextSize(12);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor(colorHex));
        bg.setCornerRadius(dp(8));
        b.setBackground(bg);
        b.setPadding(dp(8), dp(8), dp(8), dp(8));
        b.setOnClickListener(listener);
        actionButtons.add(b);
        return b;
    }

    private EditText makeEditText(String hint, int inputType) {
        EditText et = new EditText(this);
        et.setHint(hint);
        et.setHintTextColor(Color.parseColor("#6E7681"));
        et.setTextColor(Color.parseColor("#E6EDF3"));
        et.setTextSize(12);
        et.setInputType(inputType);
        et.setSingleLine(true);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#0D1117"));
        bg.setCornerRadius(dp(8));
        bg.setStroke(dp(1), Color.parseColor("#30363D"));
        et.setBackground(bg);
        int p = dp(8);
        et.setPadding(p, p, p, p);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(6);
        et.setLayoutParams(lp);
        return et;
    }

    private TextView makeMonoBox(String initial) {
        TextView tv = new TextView(this);
        tv.setText(initial);
        tv.setTypeface(Typeface.MONOSPACE);
        tv.setTextSize(11);
        tv.setTextColor(Color.parseColor("#C9D1D9"));
        tv.setTextIsSelectable(true);
        GradientDrawable bg = new GradientDrawable();
        bg.setColor(Color.parseColor("#090D12"));
        bg.setCornerRadius(dp(8));
        bg.setStroke(dp(1), Color.parseColor("#21262D"));
        tv.setBackground(bg);
        int p = dp(10);
        tv.setPadding(p, p, p, p);
        return tv;
    }

    private LinearLayout.LayoutParams weight1() {
        return new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1.0f);
    }

    private View spacer(int widthPx) {
        View v = new View(this);
        v.setLayoutParams(new LinearLayout.LayoutParams(widthPx, 1));
        return v;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }
}
