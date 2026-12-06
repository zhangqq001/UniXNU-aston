package org.unixnu.aston.manager;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/**
 * Pure-Java binary codec matching UniXNU-aston's flash-unixnu-staged.py and pull-aston-log.py.
 */
public final class PartitionCodec {
    public static final String PART = "/dev/block/sda15";
    public static final long PART_BYTES = 34359738368L;
    public static final int BLOCK_SIZE = 4096;
    public static final int MIB = 1048576;
    public static final long PAYLOAD_OFFSET = 16375611392L;
    public static final long PAYLOAD_SKIP_MIB = PAYLOAD_OFFSET / MIB; // 15617
    public static final int PAYLOAD_MIB_COUNT = 176;
    public static final long PAYLOAD_BYTES = 184549376L;
    public static final long OS_WINDOW_BLOCK = MIB / BLOCK_SIZE; // 256 (1 MiB offset)
    public static final long STORE_START_BLOCK = 4456335L;
    public static final long PROBE_REPORT_BLOCK = 4194304L;
    public static final long EXPORT_START_BLOCK = 8314880L;
    public static final long EXPORT_BLOCKS = 65536L;
    public static final long BOOTLOG_START_BLOCK = 8380416L;
    public static final int BOOTLOG_BLOCKS = 8192;

    public static final String EXPECTED_BOOT_A_PART = "/dev/block/sde13";
    public static final String EXPECTED_BOOT_B_PART = "/dev/block/sde45";
    public static final String EXPECTED_BOOT_A_SHA =
            "9a088da9845241fd4b27ac34eb930dec2c3b68409a3af848b19199bcb12c23df";
    public static final String EXPECTED_BOOT_B_SHA =
            "e68e06e17ba7da9581e9c8530a503a0242c0fc1691018438a42f145e2a4322b6";

    public static final byte[] SHNGROOT_MAGIC = "SHNGROOT".getBytes(StandardCharsets.US_ASCII);
    public static final byte[] SHLOG_MAGIC = "SHLOG001".getBytes(StandardCharsets.US_ASCII);
    public static final byte[] SHNGDATA_MAGIC = "SHNGDATA".getBytes(StandardCharsets.US_ASCII);
    public static final int HEADER_HASH_OFFSET = 4064;
    public static final int ROOT_HEADER_STRUCT_BYTES = 24;
    public static final int ROOT_ENTRY_STRUCT_BYTES = 128;

    private PartitionCodec() {}

    public static final class ShngEntry {
        public final int index;
        public final String name;
        public final long offset;
        public final long size;
        public final int blockSize;
        public final int flags;
        public final String sha256;

        public ShngEntry(int index, String name, long offset, long size, int blockSize, int flags, String sha256) {
            this.index = index;
            this.name = name;
            this.offset = offset;
            this.size = size;
            this.blockSize = blockSize;
            this.flags = flags;
            this.sha256 = sha256;
        }
    }

    public static final class ShngRootHeader {
        public final int version;
        public final int count;
        public final long totalBytes;
        public final boolean checksumOk;
        public final List<ShngEntry> entries;

        public ShngRootHeader(int version, int count, long totalBytes, boolean checksumOk, List<ShngEntry> entries) {
            this.version = version;
            this.count = count;
            this.totalBytes = totalBytes;
            this.checksumOk = checksumOk;
            this.entries = entries;
        }

        public ShngEntry findEntry(String name) {
            for (ShngEntry e : entries) {
                if (name.equals(e.name)) return e;
            }
            return null;
        }
    }

    public static final class ShlogHeader {
        public final int version;
        public final int headerBytes;
        public final long bootId;
        public final long firstLba;
        public final int windowBlocks;
        public final int msgFirst;
        public final int msgBlocks;
        public final int msgBytes;
        public final int slotFirst;
        public final int slotBlocks;
        public final int slotCount;
        public final int slotsWritten;
        public final int uptimeSec;
        public final int rounds;
        public final int writeErrors;
        public final int gptOpen;
        public final int gptLast;
        public final int state;
        public final String tag;
        public final int exportFirst;
        public final int exportBlocks;
        public final int exportBytes;
        public final int exportGeneration;
        public final int exportBelow;
        public final int diagFirst;
        public final int diagBytes;

        public ShlogHeader(int version, int headerBytes, long bootId, long firstLba,
                           int windowBlocks, int msgFirst, int msgBlocks, int msgBytes,
                           int slotFirst, int slotBlocks, int slotCount, int slotsWritten,
                           int uptimeSec, int rounds, int writeErrors, int gptOpen, int gptLast, int state,
                           String tag, int exportFirst, int exportBlocks, int exportBytes,
                           int exportGeneration, int exportBelow, int diagFirst, int diagBytes) {
            this.version = version;
            this.headerBytes = headerBytes;
            this.bootId = bootId;
            this.firstLba = firstLba;
            this.windowBlocks = windowBlocks;
            this.msgFirst = msgFirst;
            this.msgBlocks = msgBlocks;
            this.msgBytes = msgBytes;
            this.slotFirst = slotFirst;
            this.slotBlocks = slotBlocks;
            this.slotCount = slotCount;
            this.slotsWritten = slotsWritten;
            this.uptimeSec = uptimeSec;
            this.rounds = rounds;
            this.writeErrors = writeErrors;
            this.gptOpen = gptOpen;
            this.gptLast = gptLast;
            this.state = state;
            this.tag = tag;
            this.exportFirst = exportFirst;
            this.exportBlocks = exportBlocks;
            this.exportBytes = exportBytes;
            this.exportGeneration = exportGeneration;
            this.exportBelow = exportBelow;
            this.diagFirst = diagFirst;
            this.diagBytes = diagBytes;
        }
    }

    public static boolean startsWith(byte[] data, byte[] prefix) {
        if (data == null || data.length < prefix.length) return false;
        for (int i = 0; i < prefix.length; i++) {
            if (data[i] != prefix[i]) return false;
        }
        return true;
    }

    public static byte[] sha256(byte[] data, int offset, int len) {
        try {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            md.update(data, offset, len);
            return md.digest();
        } catch (Exception e) {
            throw new IllegalStateException("SHA-256 unavailable", e);
        }
    }

    public static String sha256Hex(byte[] data) {
        return toHex(sha256(data, 0, data.length));
    }

    public static String toHex(byte[] bytes) {
        StringBuilder sb = new StringBuilder(bytes.length * 2);
        for (byte b : bytes) {
            sb.append(Character.forDigit((b >> 4) & 0xF, 16));
            sb.append(Character.forDigit(b & 0xF, 16));
        }
        return sb.toString();
    }

    public static byte[] fromHex(String hex) {
        if (hex == null || hex.length() != 64) {
            throw new IllegalArgumentException("Expected 64-char SHA-256 hex");
        }
        byte[] out = new byte[32];
        for (int i = 0; i < 32; i++) {
            int hi = Character.digit(hex.charAt(i * 2), 16);
            int lo = Character.digit(hex.charAt(i * 2 + 1), 16);
            if (hi < 0 || lo < 0) throw new IllegalArgumentException("Invalid hex digit");
            out[i] = (byte) ((hi << 4) | lo);
        }
        return out;
    }

    public static String extractCString(byte[] data, int offset, int maxLen) {
        int end = offset;
        int limit = Math.min(data.length, offset + maxLen);
        while (end < limit && data[end] != 0) end++;
        return new String(data, offset, end - offset, StandardCharsets.UTF_8);
    }

    public static String extractCString(byte[] data) {
        return extractCString(data, 0, data.length);
    }

    public static ShngRootHeader parseShngRoot(byte[] block) {
        if (block == null || block.length != BLOCK_SIZE) {
            throw new IllegalArgumentException("SHNGROOT block must be 4096 bytes");
        }
        if (!startsWith(block, SHNGROOT_MAGIC)) {
            throw new IllegalArgumentException("Invalid SHNGROOT magic");
        }
        ByteBuffer bb = ByteBuffer.wrap(block).order(ByteOrder.LITTLE_ENDIAN);
        bb.position(8);
        int version = bb.getInt();
        int count = bb.getInt();
        long totalBytes = bb.getLong();

        byte[] expectedHash = sha256(block, 0, HEADER_HASH_OFFSET);
        byte[] actualHash = Arrays.copyOfRange(block, HEADER_HASH_OFFSET, BLOCK_SIZE);
        boolean checksumOk = Arrays.equals(expectedHash, actualHash);

        int clamped = Math.min(Math.max(count, 0), 31);
        List<ShngEntry> entries = new ArrayList<>(clamped);
        for (int i = 0; i < clamped; i++) {
            int base = ROOT_HEADER_STRUCT_BYTES + i * ROOT_ENTRY_STRUCT_BYTES;
            String name = extractCString(block, base, 32);
            bb.position(base + 32);
            long offset = bb.getLong();
            long size = bb.getLong();
            int blkSize = bb.getInt();
            int flags = bb.getInt();
            byte[] sha = Arrays.copyOfRange(block, base + 56, base + 88);
            entries.add(new ShngEntry(i, name, offset, size, blkSize, flags, toHex(sha)));
        }
        return new ShngRootHeader(version, count, totalBytes, checksumOk, entries);
    }

    public static byte[] rewritePayloadSha256(byte[] origHeader, String newShaHex) {
        ShngRootHeader parsed = parseShngRoot(origHeader);
        if (!parsed.checksumOk) {
            throw new IllegalStateException("Existing SHNGROOT header checksum is invalid");
        }
        if (parsed.version != 2 || parsed.count <= 0 || parsed.count > 8) {
            throw new IllegalStateException("Unexpected SHNGROOT v" + parsed.version + " count=" + parsed.count);
        }
        if (PAYLOAD_OFFSET + PAYLOAD_BYTES > parsed.totalBytes
                || parsed.totalBytes > STORE_START_BLOCK * BLOCK_SIZE) {
            throw new IllegalStateException("Unexpected SHNGROOT totalBytes=" + parsed.totalBytes);
        }
        ShngEntry payload = null;
        for (ShngEntry e : parsed.entries) {
            if ("Payload".equals(e.name)) {
                if (payload != null) throw new IllegalStateException("Duplicate Payload entry");
                payload = e;
            }
        }
        if (payload == null) {
            throw new IllegalStateException("Missing Payload entry in SHNGROOT");
        }
        if (payload.offset != PAYLOAD_OFFSET || payload.size != PAYLOAD_BYTES) {
            throw new IllegalStateException(
                    "Unexpected Payload layout offset=" + payload.offset + " size=" + payload.size);
        }
        for (ShngEntry other : parsed.entries) {
            if (other == payload) continue;
            if (other.offset < BLOCK_SIZE) {
                throw new IllegalStateException(other.name + " overlaps SHNGROOT header");
            }
            boolean overlapsPayload = other.offset < PAYLOAD_OFFSET + PAYLOAD_BYTES
                    && (other.offset + other.size) > PAYLOAD_OFFSET;
            if (overlapsPayload) {
                throw new IllegalStateException(other.name + " overlaps Payload");
            }
        }
        byte[] updated = Arrays.copyOf(origHeader, BLOCK_SIZE);
        byte[] newSha = fromHex(newShaHex);
        int shaPos = ROOT_HEADER_STRUCT_BYTES + payload.index * ROOT_ENTRY_STRUCT_BYTES + 56;
        System.arraycopy(newSha, 0, updated, shaPos, 32);
        byte[] newHdrHash = sha256(updated, 0, HEADER_HASH_OFFSET);
        System.arraycopy(newHdrHash, 0, updated, HEADER_HASH_OFFSET, 32);
        return updated;
    }

    public static ShlogHeader parseShlogHeader(byte[] block) {
        if (block == null || block.length < 136 || !startsWith(block, SHLOG_MAGIC)) {
            return null;
        }
        ByteBuffer bb = ByteBuffer.wrap(block).order(ByteOrder.LITTLE_ENDIAN);
        bb.position(8);
        int version = bb.getInt();
        int headerBytes = bb.getInt();
        long bootId = bb.getLong();
        long firstLba = bb.getLong();
        int windowBlocks = bb.getInt();
        int msgFirst = bb.getInt();
        int msgBlocks = bb.getInt();
        int msgBytes = bb.getInt();
        int slotFirst = bb.getInt();
        int slotBlocks = bb.getInt();
        int slotCount = bb.getInt();
        int slotsWritten = bb.getInt();
        int uptimeSec = bb.getInt();
        int rounds = bb.getInt();
        int writeErrors = bb.getInt();
        int gptOpen = bb.getInt();
        int gptLast = bb.getInt();
        int state = bb.getInt();
        byte[] rawTag = new byte[32];
        bb.get(rawTag);
        String tag = extractCString(rawTag);
        int exportFirst = bb.getInt();
        int exportBlocks = bb.getInt();
        int exportBytes = bb.getInt();
        int exportGeneration = bb.getInt();
        int exportBelow = bb.getInt();
        int diagFirst = bb.getInt();
        int diagBytes = bb.getInt();
        return new ShlogHeader(
                version, headerBytes, bootId, firstLba,
                windowBlocks, msgFirst, msgBlocks, msgBytes,
                slotFirst, slotBlocks, slotCount, slotsWritten,
                uptimeSec, rounds, writeErrors, gptOpen, gptLast, state,
                tag, exportFirst, exportBlocks, exportBytes,
                exportGeneration, exportBelow, diagFirst, diagBytes);
    }

    public static String buildAiHandoffSummary(ShngRootHeader root, String probeText, ShlogHeader hdr,
                                               String msgbufText, String latestSlotText) {
        StringBuilder sb = new StringBuilder();
        sb.append("=== ASTON UNIXNU DIAGNOSTIC HANDOFF ===\n");
        if (root != null) {
            ShngEntry payload = root.findEntry("Payload");
            sb.append(String.format(Locale.US, "SHNGROOT v%d entries=%d checksum=%s payload_sha=%s\n",
                    root.version, root.count, root.checksumOk, payload != null ? payload.sha256 : "missing"));
        } else {
            sb.append("SHNGROOT: missing\n");
        }
        sb.append("\n--- AstonProbe (block 4194304) ---\n");
        sb.append(probeText == null || probeText.isEmpty() ? "(empty)\n" : probeText.trim() + "\n");

        if (hdr == null) {
            sb.append("\n--- SHLOG001 ---\nNot present.\n");
            return sb.toString();
        }
        sb.append(String.format(Locale.US,
                "\n--- SHLOG001 ---\nstate=%d uptime=%ds rounds=%d slots=%d/%d errors=%d tag=%s\n",
                hdr.state, hdr.uptimeSec, hdr.rounds, hdr.slotsWritten, hdr.slotCount, hdr.writeErrors, hdr.tag));

        sb.append("\n--- Key Findings (Camera / Sideload / Backlight / Errors) ---\n");
        String combined = (msgbufText != null ? msgbufText : "") + "\n" + (latestSlotText != null ? latestSlotText : "");
        int keyLines = 0;
        for (String line : combined.split("\n")) {
            String low = line.toLowerCase(Locale.US);
            if (low.contains("aston-camera") || low.contains("[aston]") || low.contains("unixnu")
                    || low.contains("appsync") || low.contains("sideload") || low.contains("panic")
                    || low.contains("placeholder") || low.contains("brightness")) {
                sb.append(line).append('\n');
                keyLines++;
                if (keyLines >= 80) break;
            }
        }
        if (keyLines == 0) sb.append("(none matched)\n");

        if (latestSlotText != null && !latestSlotText.isEmpty()) {
            sb.append("\n--- Tail of slot-latest.txt ---\n");
            String[] lines = latestSlotText.split("\n");
            int start = Math.max(0, lines.length - 80);
            for (int i = start; i < lines.length; i++) {
                sb.append(lines[i]).append('\n');
            }
        }
        return sb.toString();
    }
}
