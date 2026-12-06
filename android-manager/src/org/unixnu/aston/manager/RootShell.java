package org.unixnu.aston.manager;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

/**
 * Helper for running rooted Android shell commands via Magisk su.
 */
public final class RootShell {
    private RootShell() {}

    public static String shQuote(String s) {
        return "'" + s.replace("'", "'\"'\"'") + "'";
    }

    public static byte[] execBinary(String cmd) throws IOException {
        Process p = new ProcessBuilder("su", "-c", cmd).start();
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        ByteArrayOutputStream err = new ByteArrayOutputStream();
        Thread errThread = new Thread(() -> drain(p.getErrorStream(), err));
        errThread.start();
        drain(p.getInputStream(), out);
        try {
            errThread.join(5000);
            int rc = p.waitFor();
            if (rc != 0) {
                throw new IOException("su failed (rc=" + rc + "): " + err.toString("UTF-8").trim());
            }
            return out.toByteArray();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("Interrupted waiting for su", e);
        }
    }

    public static String execText(String cmd) throws IOException {
        return new String(execBinary(cmd), StandardCharsets.UTF_8).trim();
    }

    public static InputStream openBinaryStream(String cmd, Process[] outProc) throws IOException {
        Process p = new ProcessBuilder("su", "-c", cmd).start();
        outProc[0] = p;
        return p.getInputStream();
    }

    public static void finishStreamProcess(Process p) throws IOException {
        try {
            String err = new String(readAll(p.getErrorStream()), StandardCharsets.UTF_8).trim();
            int rc = p.waitFor();
            if (rc != 0) {
                throw new IOException("su stream failed (rc=" + rc + "): " + err);
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException("Interrupted waiting for su stream", e);
        }
    }

    public static byte[] readAll(InputStream in) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        drain(in, out);
        return out.toByteArray();
    }

    private static void drain(InputStream in, ByteArrayOutputStream out) {
        byte[] buf = new byte[16384];
        try {
            int n;
            while ((n = in.read(buf)) >= 0) {
                if (n > 0) out.write(buf, 0, n);
            }
        } catch (IOException ignored) {
        }
    }

    public static byte[] readSda15Blocks(long startBlock, int countBlocks) throws IOException {
        int want = countBlocks * PartitionCodec.BLOCK_SIZE;
        String cmd = String.format(Locale.US,
                "dd if=%s bs=%d skip=%d count=%d 2>/dev/null",
                PartitionCodec.PART, PartitionCodec.BLOCK_SIZE, startBlock, countBlocks);
        byte[] data = execBinary(cmd);
        if (data.length != want) {
            throw new IOException("Short read at block " + startBlock + ": got " + data.length + " of " + want);
        }
        return data;
    }

    public static void verifyDeviceEnvironment() throws IOException {
        String uid = execText("id -u");
        if (!"0".equals(uid)) {
            throw new IOException("Root unavailable (id -u = " + uid + ")");
        }
        String slotSuffix = execText("getprop ro.boot.slot_suffix");
        if (!"_a".equals(slotSuffix)) {
            throw new IOException("Current Android slot must be _a, got: " + slotSuffix);
        }
        String unixnuPath = execText("readlink -f /dev/block/by-name/unixnu");
        if (!PartitionCodec.PART.equals(unixnuPath)) {
            throw new IOException("by-name/unixnu points to " + unixnuPath + ", expected " + PartitionCodec.PART);
        }
        String uevent = execText("cat /sys/class/block/sda15/uevent");
        if (!uevent.contains("PARTNAME=unixnu")) {
            throw new IOException("sda15 PARTNAME is not unixnu");
        }
        long partSize = Long.parseLong(execText("blockdev --getsize64 " + PartitionCodec.PART));
        if (partSize != PartitionCodec.PART_BYTES) {
            throw new IOException("sda15 size mismatch: " + partSize);
        }
        String mounts = execText("cat /proc/mounts");
        for (String line : mounts.split("\n")) {
            String[] cols = line.split("\\s+");
            if (cols.length > 0 && (PartitionCodec.PART.equals(cols[0])
                    || "/dev/block/by-name/unixnu".equals(cols[0]))) {
                throw new IOException("unixnu partition is mounted!");
            }
        }
        verifyBootPartitions();
    }

    public static void verifyBootPartitions() throws IOException {
        String bootA = execText("readlink -f /dev/block/by-name/boot_a");
        if (!PartitionCodec.EXPECTED_BOOT_A_PART.equals(bootA)) {
            throw new IOException("boot_a path mismatch: " + bootA);
        }
        String shaA = execText("sha256sum " + bootA).split("\\s+")[0];
        if (!PartitionCodec.EXPECTED_BOOT_A_SHA.equals(shaA)) {
            throw new IOException("boot_a SHA-256 mismatch: " + shaA);
        }
        String bootB = execText("readlink -f /dev/block/by-name/boot_b");
        if (!PartitionCodec.EXPECTED_BOOT_B_PART.equals(bootB)) {
            throw new IOException("boot_b path mismatch: " + bootB);
        }
        String shaB = execText("sha256sum " + bootB).split("\\s+")[0];
        if (!PartitionCodec.EXPECTED_BOOT_B_SHA.equals(shaB)) {
            throw new IOException("boot_b SHA-256 mismatch: " + shaB);
        }
    }
}
