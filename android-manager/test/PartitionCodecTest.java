import org.unixnu.aston.manager.PartitionCodec;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Paths;
import java.util.Arrays;

/**
 * Host JDK 17 unit tests verifying PartitionCodec against the real device SHNGROOT preflash binary
 * and a synthetic SHLOG001 header.
 */
public final class PartitionCodecTest {
    private static void require(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) throws Exception {
        if (args.length != 1) {
            throw new IllegalArgumentException("usage: PartitionCodecTest <shngroot-preflash.bin>");
        }
        byte[] hdr = Files.readAllBytes(Paths.get(args[0]));
        PartitionCodec.ShngRootHeader root = PartitionCodec.parseShngRoot(hdr);
        require(root.version == 2, "Expected SHNGROOT v2");
        require(root.checksumOk, "Expected valid SHNGROOT checksum");
        PartitionCodec.ShngEntry payload = root.findEntry("Payload");
        require(payload != null, "Expected Payload entry");
        require(payload.offset == PartitionCodec.PAYLOAD_OFFSET, "Unexpected Payload offset");
        require(payload.size == PartitionCodec.PAYLOAD_BYTES, "Unexpected Payload size");

        String targetSha = "b0dac9df2c050f4ffc3462ac2f3a08969ea0acb7c00284ee87409f906879fdc9";
        byte[] updated = PartitionCodec.rewritePayloadSha256(hdr, targetSha);
        require(!Arrays.equals(hdr, updated), "Expected updated header to differ");
        PartitionCodec.ShngRootHeader parsed2 = PartitionCodec.parseShngRoot(updated);
        require(parsed2.checksumOk, "Updated header checksum must verify");
        require(targetSha.equals(parsed2.findEntry("Payload").sha256), "Payload SHA not updated");

        // Verify synthetic SHLOG001 parsing
        byte[] shlogBlk = new byte[4096];
        System.arraycopy(PartitionCodec.SHLOG_MAGIC, 0, shlogBlk, 0, 8);
        ByteBuffer bb = ByteBuffer.wrap(shlogBlk).order(ByteOrder.LITTLE_ENDIAN);
        bb.putInt(8, 1);         // version
        bb.putInt(12, 136);      // header_bytes
        bb.putLong(16, 42L);     // boot_id
        bb.putLong(24, 8380416L);// first_lba
        bb.putInt(32, 8192);     // window_blocks
        bb.putInt(36, 1);        // msg_first
        bb.putInt(40, 32);       // msg_blocks
        bb.putInt(44, 1024);     // msg_bytes
        bb.putInt(48, 33);       // slot_first
        bb.putInt(52, 16);       // slot_blocks
        bb.putInt(56, 64);       // slot_count
        bb.putInt(60, 5);        // slots_written
        bb.putInt(64, 120);      // uptime_s
        bb.putInt(68, 10);       // rounds
        bb.putInt(72, 0);        // write_errors
        bb.putInt(84, 3);        // state
        byte[] tag = "ios27-camera-test".getBytes(StandardCharsets.UTF_8);
        System.arraycopy(tag, 0, shlogBlk, 88, tag.length);

        PartitionCodec.ShlogHeader shlog = PartitionCodec.parseShlogHeader(shlogBlk);
        require(shlog != null, "Expected parsed SHLOG001");
        require(shlog.slotsWritten == 5 && shlog.slotCount == 64 && shlog.uptimeSec == 120, "SHLOG field mismatch");
        require("ios27-camera-test".equals(shlog.tag), "SHLOG tag mismatch: " + shlog.tag);

        String summary = PartitionCodec.buildAiHandoffSummary(
                parsed2, "ProbeStage=5 ChipID=2192", shlog, "[aston-camera] st=5 id=2192", "line1\nline2");
        require(summary.contains(targetSha) && summary.contains("ProbeStage=5") && summary.contains("[aston-camera]"),
                "Summary content mismatch");
        System.out.println("PartitionCodecTest: ALL PASSED");
    }
}
