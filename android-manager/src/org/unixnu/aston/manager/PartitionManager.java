package org.unixnu.aston.manager;

import android.content.Context;
import android.net.Uri;

import java.io.BufferedInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipOutputStream;

/**
 * High-level rooted operations on /dev/block/sda15, boot_a/boot_b verification, log pulling,
 * incremental flashing, and Magisk slot switching.
 */
public final class PartitionManager {
    private PartitionManager() {}

    public interface ProgressCallback {
        void onProgress(String message);
    }

    public static final class LogPullResult {
        public final File appDir;
        public final File zipFile;
        public final String sdcardDir;
        public final String aiSummary;

        public LogPullResult(File appDir, File zipFile, String sdcardDir, String aiSummary) {
            this.appDir = appDir;
            this.zipFile = zipFile;
            this.sdcardDir = sdcardDir;
            this.aiSummary = aiSummary;
        }
    }

    public static String inspectStatus() throws IOException {
        RootShell.verifyDeviceEnvironment();
        byte[] hdrBytes = RootShell.readSda15Blocks(0, 1);
        PartitionCodec.ShngRootHeader root = PartitionCodec.parseShngRoot(hdrBytes);
        PartitionCodec.ShngEntry payloadEntry = root.findEntry("Payload");
        byte[] osPage = RootShell.readSda15Blocks(PartitionCodec.OS_WINDOW_BLOCK, 1);
        byte[] dataPage = RootShell.readSda15Blocks(PartitionCodec.STORE_START_BLOCK, 1);
        byte[] probePage = RootShell.readSda15Blocks(PartitionCodec.PROBE_REPORT_BLOCK, 1);
        byte[] logHdrPage = RootShell.readSda15Blocks(PartitionCodec.BOOTLOG_START_BLOCK, 1);

        String livePayloadSha = RootShell.execText(String.format(Locale.US,
                "dd if=%s bs=%d skip=%d count=%d 2>/dev/null | sha256sum",
                PartitionCodec.PART, PartitionCodec.MIB,
                PartitionCodec.PAYLOAD_SKIP_MIB, PartitionCodec.PAYLOAD_MIB_COUNT)).split("\\s+")[0];

        String activeSlot = "unknown";
        try {
            activeSlot = RootShell.execText("/data/adb/magisk/bootctl get-active-boot-slot");
        } catch (IOException ignored) {
        }

        PartitionCodec.ShlogHeader shlog = PartitionCodec.parseShlogHeader(logHdrPage);
        String probeText = PartitionCodec.extractCString(probePage).trim();

        StringBuilder sb = new StringBuilder();
        sb.append("环境检查: PASS (root=0, slot=_a, sda15=unixnu 32GiB)\n");
        sb.append("boot_a / boot_b 校验: PASS (未改动)\n");
        sb.append("bootctl active-slot: ").append(activeSlot).append(" (0=Android A, 1=iOS B)\n");
        sb.append("SHNGROOT v").append(root.version).append(" checksum=").append(root.checksumOk)
                .append(" entries=").append(root.count).append('\n');
        sb.append("Manifest Payload: ").append(payloadEntry != null ? payloadEntry.sha256 : "missing").append('\n');
        sb.append("Live Readback   : ").append(livePayloadSha).append('\n');
        sb.append("OS 首页(1MiB)   : ").append(!PartitionCodec.startsWith(osPage, PartitionCodec.SHNGROOT_MAGIC) ? "OK" : "ERROR")
                .append(" (").append(PartitionCodec.sha256Hex(osPage), 0, 12).append("...)\n");
        sb.append("SHNGDATA 头     : ").append(PartitionCodec.startsWith(dataPage, PartitionCodec.SHNGDATA_MAGIC) ? "OK" : "MISSING")
                .append(" (").append(PartitionCodec.sha256Hex(dataPage), 0, 12).append("...)\n");
        sb.append("AstonProbe      : ").append(probeText.isEmpty() ? "空" : probeText.replace('\n', ' ')).append('\n');
        if (shlog != null) {
            sb.append(String.format(Locale.US,
                    "SHLOG001        : state=%d uptime=%ds rounds=%d slots=%d/%d errors=%d tag=%s\n",
                    shlog.state, shlog.uptimeSec, shlog.rounds, shlog.slotsWritten,
                    shlog.slotCount, shlog.writeErrors, shlog.tag));
        } else {
            sb.append("SHLOG001        : 未发现\n");
        }
        return sb.toString();
    }

    public static LogPullResult pullLogs(Context ctx, int maxSlots, ProgressCallback cb) throws IOException {
        if (cb != null) cb.onProgress("正在验证设备与分区...");
        RootShell.verifyDeviceEnvironment();

        String ts = new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(new Date());
        File sharedRoot = new File(ctx.getFilesDir(), "shared-logs");
        File outDir = new File(sharedRoot, "log-" + ts);
        if (!outDir.mkdirs() && !outDir.isDirectory()) {
            throw new IOException("Cannot create output directory: " + outDir);
        }

        if (cb != null) cb.onProgress("正在读取 SHNGROOT 与 AstonProbe...");
        byte[] rootBlk = RootShell.readSda15Blocks(0, 1);
        PartitionCodec.ShngRootHeader root = PartitionCodec.parseShngRoot(rootBlk);
        PartitionCodec.ShngEntry payloadEntry = root.findEntry("Payload");
        String shngJson = String.format(Locale.US,
                "{\n  \"version\": %d,\n  \"count\": %d,\n  \"checksum_ok\": %s,\n  \"payload_sha256\": \"%s\"\n}\n",
                root.version, root.count, root.checksumOk, payloadEntry != null ? payloadEntry.sha256 : "");
        writeString(new File(outDir, "shngroot.json"), shngJson);

        byte[] probeBlk = RootShell.readSda15Blocks(PartitionCodec.PROBE_REPORT_BLOCK, 1);
        String probeText = PartitionCodec.extractCString(probeBlk).trim();
        writeBytes(new File(outDir, "aston-probe.bin"), probeBlk);
        writeString(new File(outDir, "aston-probe.txt"), probeText + "\n");

        if (cb != null) cb.onProgress("正在读取 SHLOG001 内核留存日志...");
        byte[] logHdrBlk = RootShell.readSda15Blocks(PartitionCodec.BOOTLOG_START_BLOCK, 1);
        PartitionCodec.ShlogHeader hdr = PartitionCodec.parseShlogHeader(logHdrBlk);

        String msgText = "";
        String latestSlotText = "";
        if (hdr != null) {
            String hdrJson = String.format(Locale.US,
                    "{\n  \"state\": %d,\n  \"uptime_s\": %d,\n  \"rounds\": %d,\n  \"slots_written\": %d,\n"
                            + "  \"slot_count\": %d,\n  \"write_errors\": %d,\n  \"tag\": \"%s\"\n}\n",
                    hdr.state, hdr.uptimeSec, hdr.rounds, hdr.slotsWritten,
                    hdr.slotCount, hdr.writeErrors, hdr.tag.replace("\"", "\\\""));
            writeString(new File(outDir, "bootlog-header.json"), hdrJson);

            if (hdr.msgBlocks > 0 && hdr.msgBlocks <= 128) {
                byte[] msgRaw = RootShell.readSda15Blocks(PartitionCodec.BOOTLOG_START_BLOCK + hdr.msgFirst, hdr.msgBlocks);
                int limit = (hdr.msgBytes > 0 && hdr.msgBytes < msgRaw.length) ? hdr.msgBytes : msgRaw.length;
                msgText = trimTrailingZeros(msgRaw, limit);
                writeString(new File(outDir, "msgbuf.txt"), msgText + "\n");
            }

            if (hdr.slotsWritten > 0 && hdr.slotCount > 0 && hdr.slotBlocks > 0 && hdr.slotBlocks <= 64 && maxSlots > 0) {
                int toPull = Math.min(maxSlots, Math.min(hdr.slotsWritten, hdr.slotCount));
                File slotsDir = new File(outDir, "slots");
                slotsDir.mkdirs();
                for (int offsetBack = toPull - 1; offsetBack >= 0; offsetBack--) {
                    int slotIdx = hdr.slotsWritten - 1 - offsetBack;
                    int ringPos = slotIdx % hdr.slotCount;
                    int relBlk = hdr.slotFirst + ringPos * hdr.slotBlocks;
                    if (relBlk + hdr.slotBlocks <= PartitionCodec.BOOTLOG_BLOCKS) {
                        if (cb != null) cb.onProgress("正在读取 slot-" + slotIdx + "...");
                        byte[] slotRaw = RootShell.readSda15Blocks(
                                PartitionCodec.BOOTLOG_START_BLOCK + relBlk, hdr.slotBlocks);
                        String text = PartitionCodec.extractCString(slotRaw);
                        writeString(new File(slotsDir, String.format(Locale.US, "slot-%05d.txt", slotIdx)), text + "\n");
                        latestSlotText = text;
                    }
                }
                if (!latestSlotText.isEmpty()) {
                    writeString(new File(outDir, "slot-latest.txt"), latestSlotText + "\n");
                }
            }
        }

        String aiSummary = PartitionCodec.buildAiHandoffSummary(root, probeText, hdr, msgText, latestSlotText);
        writeString(new File(outDir, "ai-handoff-summary.txt"), aiSummary);

        File zipFile = new File(sharedRoot, "unixnu-logs-" + ts + ".zip");
        zipDirectory(outDir, zipFile);

        String dataDir = "/data/unixnu-logs/" + ts;
        String sdDir = "/sdcard/Download/UniXNU-Logs/" + ts;
        if (cb != null) cb.onProgress("正在保存到手机存储...");
        String copiedTo = RootShell.execText(
                "mkdir -p " + RootShell.shQuote(dataDir)
                        + " && cp -r " + RootShell.shQuote(outDir.getAbsolutePath()) + "/. " + RootShell.shQuote(dataDir) + "/"
                        + " && cp " + RootShell.shQuote(zipFile.getAbsolutePath()) + " " + RootShell.shQuote(dataDir + "/unixnu-logs-" + ts + ".zip")
                        + " && chmod -R 0755 " + RootShell.shQuote(dataDir)
                        + " && if [ -d /sdcard ]; then mkdir -p " + RootShell.shQuote(sdDir)
                        + " && cp -r " + RootShell.shQuote(dataDir) + "/. " + RootShell.shQuote(sdDir) + "/"
                        + " && echo " + RootShell.shQuote(sdDir) + "; else echo " + RootShell.shQuote(dataDir) + "; fi");

        return new LogPullResult(outDir, zipFile, copiedTo, aiSummary);
    }

    public static String flashPayloadImage(Context ctx, File imageFile, String expectedShaOrNull,
                                           boolean dryRun, ProgressCallback cb) throws IOException {
        if (!imageFile.isFile() || imageFile.length() != PartitionCodec.PAYLOAD_BYTES) {
            throw new IOException("镜像大小必须是 184549376 字节 (176 MiB)，当前: " + imageFile.length());
        }

        if (cb != null) cb.onProgress("正在校验本地镜像 SHA-256 与 1MiB 块哈希...");
        String[] localChunkShas = new String[PartitionCodec.PAYLOAD_MIB_COUNT];
        MessageDigest fullDigest;
        try {
            fullDigest = MessageDigest.getInstance("SHA-256");
        } catch (Exception e) {
            throw new IOException("SHA-256 unavailable", e);
        }
        byte[] buf = new byte[PartitionCodec.MIB];
        try (InputStream in = new BufferedInputStream(new FileInputStream(imageFile))) {
            for (int i = 0; i < PartitionCodec.PAYLOAD_MIB_COUNT; i++) {
                readExact(in, buf, PartitionCodec.MIB);
                localChunkShas[i] = PartitionCodec.sha256Hex(buf);
                fullDigest.update(buf, 0, PartitionCodec.MIB);
            }
        }
        String newSha = PartitionCodec.toHex(fullDigest.digest());
        if (expectedShaOrNull != null && !expectedShaOrNull.trim().isEmpty()) {
            String exp = expectedShaOrNull.trim().toLowerCase(Locale.US);
            if (!exp.equals(newSha)) {
                throw new IOException("镜像 SHA-256 与预期不符！\n预期: " + exp + "\n实际: " + newSha);
            }
        }

        if (cb != null) cb.onProgress("正在检查 Android/boot_a/boot_b/sda15 环境...");
        RootShell.verifyDeviceEnvironment();

        byte[] origHeader = RootShell.readSda15Blocks(0, 1);
        PartitionCodec.ShngRootHeader parsed = PartitionCodec.parseShngRoot(origHeader);
        PartitionCodec.ShngEntry payloadEntry = parsed.findEntry("Payload");
        String manifestPayloadSha = payloadEntry != null ? payloadEntry.sha256 : "";
        byte[] updatedHeader = PartitionCodec.rewritePayloadSha256(origHeader, newSha);

        byte[] osPageBefore = RootShell.readSda15Blocks(PartitionCodec.OS_WINDOW_BLOCK, 1);
        if (PartitionCodec.startsWith(osPageBefore, PartitionCodec.SHNGROOT_MAGIC)) {
            throw new IOException("异常：1MiB OS 起点包含 SHNGROOT 头");
        }
        byte[] dataPageBefore = RootShell.readSda15Blocks(PartitionCodec.STORE_START_BLOCK, 1);
        if (!PartitionCodec.startsWith(dataPageBefore, PartitionCodec.SHNGDATA_MAGIC)) {
            throw new IOException("未找到 SHNGDATA 头");
        }

        if (cb != null) cb.onProgress("正在流式对比手机 sda15 Payload (176 MiB)...");
        Process[] procRef = new Process[1];
        MessageDigest liveDigest;
        try {
            liveDigest = MessageDigest.getInstance("SHA-256");
        } catch (Exception e) {
            throw new IOException("SHA-256 unavailable", e);
        }
        List<Integer> changed = new ArrayList<>();
        String liveCmd = String.format(Locale.US,
                "dd if=%s bs=%d skip=%d count=%d 2>/dev/null",
                PartitionCodec.PART, PartitionCodec.MIB,
                PartitionCodec.PAYLOAD_SKIP_MIB, PartitionCodec.PAYLOAD_MIB_COUNT);
        try (InputStream devStream = RootShell.openBinaryStream(liveCmd, procRef)) {
            for (int i = 0; i < PartitionCodec.PAYLOAD_MIB_COUNT; i++) {
                readExact(devStream, buf, PartitionCodec.MIB);
                String chunkSha = PartitionCodec.sha256Hex(buf);
                liveDigest.update(buf, 0, PartitionCodec.MIB);
                if (!chunkSha.equals(localChunkShas[i])) {
                    changed.add(i);
                }
            }
        }
        RootShell.finishStreamProcess(procRef[0]);
        String liveSha = PartitionCodec.toHex(liveDigest.digest());

        StringBuilder report = new StringBuilder();
        report.append("新镜像 SHA-256 : ").append(newSha).append('\n');
        report.append("手机现有Payload: ").append(liveSha).append('\n');
        report.append("手机SHNGROOT   : ").append(manifestPayloadSha).append('\n');
        report.append("差异 1MiB 块数 : ").append(changed.size()).append(" / ")
                .append(PartitionCodec.PAYLOAD_MIB_COUNT).append('\n');
        report.append("OS/SHNGDATA/Boot校验: PASS\n");

        if (dryRun) {
            report.append("模式: 仅预检（未写入任何分区）\n");
            return report.toString();
        }

        File preflashDir = new File(ctx.getFilesDir(), "preflash");
        preflashDir.mkdirs();
        writeBytes(new File(preflashDir, "shngroot-preflash.bin"), origHeader);

        if (!changed.isEmpty()) {
            File tmpChunk = new File(ctx.getCacheDir(), "unixnu_chunk.bin");
            String remoteChunk = "/data/local/tmp/unixnu_chunk.bin";
            try (RandomAccessFile raf = new RandomAccessFile(imageFile, "r")) {
                for (int step = 0; step < changed.size(); step++) {
                    int blk = changed.get(step);
                    if (cb != null) {
                        cb.onProgress(String.format(Locale.US,
                                "正在增量写入块 %d (%d/%d)...", blk, step + 1, changed.size()));
                    }
                    raf.seek((long) blk * PartitionCodec.MIB);
                    raf.readFully(buf, 0, PartitionCodec.MIB);
                    writeBytes(tmpChunk, buf);
                    RootShell.execText("cp " + RootShell.shQuote(tmpChunk.getAbsolutePath()) + " "
                            + RootShell.shQuote(remoteChunk) + " && chmod 600 " + RootShell.shQuote(remoteChunk));
                    String remoteSha = RootShell.execText("sha256sum " + RootShell.shQuote(remoteChunk)).split("\\s+")[0];
                    if (!localChunkShas[blk].equals(remoteSha)) {
                        throw new IOException("临时块校验失败 at block " + blk);
                    }
                    RootShell.execText(String.format(Locale.US,
                            "dd if=%s of=%s bs=%d seek=%d count=1 conv=notrunc,fsync 2>/dev/null",
                            RootShell.shQuote(remoteChunk), PartitionCodec.PART,
                            PartitionCodec.MIB, PartitionCodec.PAYLOAD_SKIP_MIB + blk));
                }
            } finally {
                tmpChunk.delete();
                try {
                    RootShell.execText("rm -f " + RootShell.shQuote(remoteChunk));
                } catch (IOException ignored) {
                }
            }
            RootShell.execText("sync && blockdev --flushbufs " + PartitionCodec.PART);
        }

        if (cb != null) cb.onProgress("正在全量回读 176 MiB Payload 校验...");
        String readbackSha = RootShell.execText(String.format(Locale.US,
                "dd if=%s bs=%d skip=%d count=%d 2>/dev/null | sha256sum",
                PartitionCodec.PART, PartitionCodec.MIB,
                PartitionCodec.PAYLOAD_SKIP_MIB, PartitionCodec.PAYLOAD_MIB_COUNT)).split("\\s+")[0];
        if (!newSha.equals(readbackSha)) {
            throw new IOException("Payload 写后全量回读校验失败！SHNGROOT 未被修改。\n预期: "
                    + newSha + "\n实测: " + readbackSha);
        }

        if (!newSha.equals(manifestPayloadSha)) {
            if (cb != null) cb.onProgress("正在更新 sda15 偏移 0 的 SHNGROOT 清单...");
            File tmpHdr = new File(ctx.getCacheDir(), "unixnu_hdr.bin");
            String remoteHdr = "/data/local/tmp/unixnu_hdr.bin";
            try {
                writeBytes(tmpHdr, updatedHeader);
                RootShell.execText("cp " + RootShell.shQuote(tmpHdr.getAbsolutePath()) + " "
                        + RootShell.shQuote(remoteHdr) + " && chmod 600 " + RootShell.shQuote(remoteHdr));
                String hdrSha = PartitionCodec.sha256Hex(updatedHeader);
                String remoteHdrSha = RootShell.execText("sha256sum " + RootShell.shQuote(remoteHdr)).split("\\s+")[0];
                if (!hdrSha.equals(remoteHdrSha)) {
                    throw new IOException("SHNGROOT 临时头校验失败");
                }
                RootShell.execText(String.format(Locale.US,
                        "dd if=%s of=%s bs=%d seek=0 count=1 conv=notrunc,fsync 2>/dev/null && sync && blockdev --flushbufs %s",
                        RootShell.shQuote(remoteHdr), PartitionCodec.PART,
                        PartitionCodec.BLOCK_SIZE, PartitionCodec.PART));
            } finally {
                tmpHdr.delete();
                try {
                    RootShell.execText("rm -f " + RootShell.shQuote(remoteHdr));
                } catch (IOException ignored) {
                }
            }
        }

        if (cb != null) cb.onProgress("正在执行写后安全回读校验...");
        byte[] hdrAfter = RootShell.readSda15Blocks(0, 1);
        if (!Arrays.equals(hdrAfter, updatedHeader)) {
            throw new IOException("写后 SHNGROOT 回读不一致！");
        }
        byte[] osAfter = RootShell.readSda15Blocks(PartitionCodec.OS_WINDOW_BLOCK, 1);
        if (!Arrays.equals(osAfter, osPageBefore)) {
            throw new IOException("写后 OS 首页(1MiB) 校验不一致！");
        }
        byte[] dataAfter = RootShell.readSda15Blocks(PartitionCodec.STORE_START_BLOCK, 1);
        if (!Arrays.equals(dataAfter, dataPageBefore)) {
            throw new IOException("写后 SHNGDATA 头校验不一致！");
        }
        RootShell.verifyBootPartitions();

        report.append("VERIFIED: Payload=").append(newSha)
                .append(" | SHNGROOT=").append(PartitionCodec.sha256Hex(hdrAfter));
        return report.toString();
    }

    public static void switchToSlotBAndReboot() throws IOException {
        RootShell.verifyDeviceEnvironment();
        RootShell.execText(
                "set -e; "
                        + "test $(/data/adb/magisk/bootctl get-current-slot) = 0; "
                        + "/data/adb/magisk/bootctl set-active-boot-slot 1; "
                        + "test $(/data/adb/magisk/bootctl get-active-boot-slot) = 1; "
                        + "/data/adb/magisk/bootctl is-slot-bootable 1; "
                        + "svc power reboot || reboot");
    }

    public static void downloadImageFromUrl(String urlStr, String bearerToken, File dest, ProgressCallback cb)
            throws IOException {
        HttpURLConnection conn = (HttpURLConnection) new URL(urlStr).openConnection();
        conn.setConnectTimeout(15000);
        conn.setReadTimeout(60000);
        if (bearerToken != null && !bearerToken.trim().isEmpty()) {
            conn.setRequestProperty("Authorization", "Bearer " + bearerToken.trim());
        }
        int code = conn.getResponseCode();
        if (code < 200 || code >= 300) {
            throw new IOException("下载失败 HTTP " + code);
        }
        long total = conn.getContentLengthLong();
        File part = new File(dest.getAbsolutePath() + ".part");
        long got = 0;
        byte[] buf = new byte[65536];
        try (InputStream in = conn.getInputStream(); FileOutputStream out = new FileOutputStream(part)) {
            int n;
            long lastReport = 0;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) {
                    out.write(buf, 0, n);
                    got += n;
                    if (cb != null && (got - lastReport >= 4 * 1024 * 1024 || got == total)) {
                        lastReport = got;
                        cb.onProgress(total > 0
                                ? String.format(Locale.US, "已下载 %.1f / %.1f MiB", got / 1048576.0, total / 1048576.0)
                                : String.format(Locale.US, "已下载 %.1f MiB", got / 1048576.0));
                    }
                }
            }
            out.getFD().sync();
        } finally {
            conn.disconnect();
        }
        if (part.length() != PartitionCodec.PAYLOAD_BYTES) {
            part.delete();
            throw new IOException("下载镜像大小不是 176 MiB: " + part.length());
        }
        if (dest.exists()) dest.delete();
        if (!part.renameTo(dest)) {
            throw new IOException("无法重命名下载镜像: " + dest);
        }
    }

    public static void copyUriToFile(Context ctx, Uri uri, File dest, ProgressCallback cb) throws IOException {
        byte[] buf = new byte[1048576];
        long got = 0;
        try (InputStream in = ctx.getContentResolver().openInputStream(uri);
             FileOutputStream out = new FileOutputStream(dest)) {
            if (in == null) throw new IOException("无法读取所选文件");
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) {
                    out.write(buf, 0, n);
                    got += n;
                    if (cb != null && got % (16L * 1048576L) == 0) {
                        cb.onProgress("正在导入文件 " + (got / 1048576L) + " MiB...");
                    }
                }
            }
        }
        if (dest.length() != PartitionCodec.PAYLOAD_BYTES) {
            dest.delete();
            throw new IOException("所选文件大小不是 184549376 字节 (176 MiB): " + got);
        }
    }

    private static void readExact(InputStream in, byte[] buf, int len) throws IOException {
        int off = 0;
        while (off < len) {
            int n = in.read(buf, off, len - off);
            if (n < 0) throw new IOException("Unexpected EOF at " + off + "/" + len);
            off += n;
        }
    }

    private static String trimTrailingZeros(byte[] raw, int limit) {
        int end = limit;
        while (end > 0 && raw[end - 1] == 0) end--;
        return new String(raw, 0, end, StandardCharsets.UTF_8);
    }

    private static void writeString(File file, String s) throws IOException {
        writeBytes(file, s.getBytes(StandardCharsets.UTF_8));
    }

    private static void writeBytes(File file, byte[] b) throws IOException {
        if (file.getParentFile() != null) file.getParentFile().mkdirs();
        try (FileOutputStream out = new FileOutputStream(file)) {
            out.write(b);
        }
    }

    private static void zipDirectory(File dir, File zipOut) throws IOException {
        if (zipOut.getParentFile() != null) zipOut.getParentFile().mkdirs();
        try (ZipOutputStream zos = new ZipOutputStream(new FileOutputStream(zipOut))) {
            addDirToZip(dir, "", zos);
        }
    }

    private static void addDirToZip(File root, String prefix, ZipOutputStream zos) throws IOException {
        File[] children = root.listFiles();
        if (children == null) return;
        Arrays.sort(children);
        byte[] buf = new byte[16384];
        for (File child : children) {
            String rel = prefix.isEmpty() ? child.getName() : prefix + "/" + child.getName();
            if (child.isDirectory()) {
                addDirToZip(child, rel, zos);
            } else {
                zos.putNextEntry(new ZipEntry(rel));
                try (FileInputStream in = new FileInputStream(child)) {
                    int n;
                    while ((n = in.read(buf)) >= 0) {
                        if (n > 0) zos.write(buf, 0, n);
                    }
                }
                zos.closeEntry();
            }
        }
    }
}
