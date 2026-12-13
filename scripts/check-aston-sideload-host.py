#!/usr/bin/env python3
"""Host verification for UniXNU-aston app sideloading & system-app placeholder restoration.

1. Compiles scripts/sideload/SideloadCore.c cleanly with -std=c11 -Wall -Wextra -Werror
   against a C test harness covering HTTP header parsing, query/bundle_id validation,
   JSON escaping, and raw + multipart IPA streaming across adversarial chunk boundaries.
2. Runs end-to-end HTTP client tests for scripts/aston-sideload.py against a local mock
   server.
3. Checks ObjC syntax/types of SideloadDaemon.m on macOS hosts when xcrun iphoneos SDK is
   available, and ensures Python syntax of build-wifi-userspace.py / aston-sideload.py.
"""
import http.server
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import py_compile
import shutil
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[1]

HARNESS_C = r"""
#include "SideloadCore.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t off;
    size_t step;
} MemReader;

static ssize_t mem_read(void *ctx, void *buf, size_t cap) {
    MemReader *mr = (MemReader *)ctx;
    if (mr->off >= mr->len) return 0;
    size_t rem = mr->len - mr->off;
    size_t take = mr->step < rem ? mr->step : rem;
    if (cap < take) take = cap;
    memcpy(buf, mr->data + mr->off, take);
    mr->off += take;
    return (ssize_t)take;
}

static void test_http_and_validation(void) {
    const char *req =
        "POST /api/install?bundle_id=com.example.demo%2B1 HTTP/1.1\r\n"
        "Host: 127.0.0.1:8787\r\n"
        "Content-Type: multipart/form-data; boundary=\"----WebKitFormBoundaryXYZ\"\r\n"
        "Content-Length: 12345\r\n"
        "Expect: 100-continue\r\n"
        "\r\nEXTRA";
    SideloadHttpHeader hdr;
    size_t off = 0;
    assert(sideload_parse_http_header(req, 20, &hdr, &off) == 0);
    assert(sideload_parse_http_header(req, strlen(req), &hdr, &off) == 1);
    assert(strcmp(hdr.method, "POST") == 0);
    assert(strcmp(hdr.path, "/api/install") == 0);
    assert(hdr.has_content_length && hdr.content_length == 12345);
    assert(hdr.expect_continue);
    assert(strcmp(hdr.boundary, "----WebKitFormBoundaryXYZ") == 0);
    assert(memcmp(req + off, "EXTRA", 5) == 0);

    char val[64];
    assert(sideload_extract_query_param(hdr.query, "bundle_id", val, sizeof(val)));
    assert(strcmp(val, "com.example.demo+1") == 0);
    assert(sideload_valid_bundle_id("com.apple.weather"));
    assert(sideload_valid_bundle_id("org.test_app-1"));
    assert(!sideload_valid_bundle_id(""));
    assert(!sideload_valid_bundle_id("../evil"));
    assert(!sideload_valid_bundle_id("com/evil"));

    char jbuf[128];
    sideload_json_escape("a\"b\\c\n\t", jbuf, sizeof(jbuf));
    assert(strcmp(jbuf, "a\\\"b\\\\c\\n\\t") == 0);
    assert(strstr(sideload_index_html(), "/api/system-apps/repair") != NULL);
    assert(strstr(sideload_index_html(), "id=\"cameraLine\"") != NULL);
    assert(strstr(sideload_index_html(), "id=\"camPreview\"") != NULL);
    assert(strstr(sideload_index_html(), "/api/camera/frame.jpg") != NULL);
    assert(strstr(sideload_index_html(), "camStart('imx355')") != NULL);
    assert(strstr(sideload_index_html(), "camStart('s5k3p9')") != NULL);
    const char *local = "POST /api/camera/start?mode=tpg HTTP/1.1\r\nHost: 127.0.0.1:8787\r\nOrigin: http://127.0.0.1:8787\r\n\r\n";
    const char *usb = "GET /api/camera/status HTTP/1.1\r\nHost: 127.0.0.1:8787\r\n\r\n";
    const char *other = "GET /api/camera/frame.jpg HTTP/1.1\r\nHost: 127.0.0.1:8787\r\nOrigin: https://example.com\r\n\r\n";
    const char *lan = "POST /api/camera/start HTTP/1.1\r\nHost: 192.168.1.2:8787\r\n\r\n";
    const char *sys_ok = "POST /api/system/reboot-bootloader?action=arm HTTP/1.1\r\nHost: 127.0.0.1:8787\r\n\r\n";
    const char *sys_lan = "POST /api/system/reboot-bootloader HTTP/1.1\r\nHost: 192.168.1.2:8787\r\n\r\n";
    const char *sys_origin = "GET /api/system/reboot-bootloader HTTP/1.1\r\nHost: 127.0.0.1:8787\r\nOrigin: https://example.com\r\n\r\n";
    assert(sideload_parse_http_header(local, strlen(local), &hdr, &off) == 1);
    assert(sideload_parse_http_header(usb, strlen(usb), &hdr, &off) == 1);
    assert(sideload_parse_http_header(other, strlen(other), &hdr, &off) == -1);
    assert(sideload_parse_http_header(lan, strlen(lan), &hdr, &off) == -1);
    assert(sideload_parse_http_header(sys_ok, strlen(sys_ok), &hdr, &off) == 1);
    assert(sideload_parse_http_header(sys_lan, strlen(sys_lan), &hdr, &off) == -1);
    assert(sideload_parse_http_header(sys_origin, strlen(sys_origin), &hdr, &off) == -1);
}

static void test_streaming(const char *tmp_dir) {
    uint8_t fake_ipa[512];
    fake_ipa[0] = 0x50; fake_ipa[1] = 0x4b; fake_ipa[2] = 0x03; fake_ipa[3] = 0x04;
    for (size_t i = 4; i < sizeof(fake_ipa); ++i) {
        fake_ipa[i] = (uint8_t)(i == 100 ? 0x00 : (i * 17 + 3));
    }

    char raw_out[512];
    snprintf(raw_out, sizeof(raw_out), "%s/raw.ipa", tmp_dir);
    SideloadHttpHeader rhdr;
    memset(&rhdr, 0, sizeof(rhdr));
    strcpy(rhdr.method, "POST");
    strcpy(rhdr.path, "/api/install");
    rhdr.has_content_length = true;
    rhdr.content_length = sizeof(fake_ipa);

    MemReader mr1 = {fake_ipa, sizeof(fake_ipa), 16, 7};
    uint64_t written = 0;
    char err[256] = "";
    assert(sideload_stream_ipa_to_file(&rhdr, fake_ipa, 16, mem_read, &mr1, raw_out, &written, err, sizeof(err)) == 0);
    assert(written == sizeof(fake_ipa));
    FILE *fp = fopen(raw_out, "rb");
    assert(fp != NULL);
    uint8_t check[512];
    assert(fread(check, 1, sizeof(check), fp) == sizeof(fake_ipa));
    fclose(fp);
    assert(memcmp(check, fake_ipa, sizeof(fake_ipa)) == 0);

    // Multipart upload with preceding form field and tiny 3-byte split chunks across boundary.
    const char *boundary = "----TestBoundary777";
    const char *part1 =
        "------TestBoundary777\r\n"
        "Content-Disposition: form-data; name=\"note\"\r\n\r\n"
        "hello\r\n"
        "------TestBoundary777\r\n"
        "Content-Disposition: form-data; name=\"ipa\"; filename=\"demo.ipa\"\r\n"
        "Content-Type: application/octet-stream\r\n\r\n";
    const char *part2 = "\r\n------TestBoundary777--\r\n";
    size_t p1 = strlen(part1), p2 = strlen(part2);
    size_t total = p1 + sizeof(fake_ipa) + p2;
    uint8_t *mp = malloc(total);
    assert(mp != NULL);
    memcpy(mp, part1, p1);
    memcpy(mp + p1, fake_ipa, sizeof(fake_ipa));
    memcpy(mp + p1 + sizeof(fake_ipa), part2, p2);

    SideloadHttpHeader mhdr;
    memset(&mhdr, 0, sizeof(mhdr));
    strcpy(mhdr.method, "POST");
    strcpy(mhdr.path, "/api/install");
    strcpy(mhdr.boundary, boundary);
    mhdr.has_content_length = true;
    mhdr.content_length = total;

    char mp_out[512];
    snprintf(mp_out, sizeof(mp_out), "%s/mp.ipa", tmp_dir);
    MemReader mr2 = {mp, total, 5, 3};
    written = 0;
    assert(sideload_stream_ipa_to_file(&mhdr, mp, 5, mem_read, &mr2, mp_out, &written, err, sizeof(err)) == 0);
    assert(written == sizeof(fake_ipa));
    fp = fopen(mp_out, "rb");
    assert(fp != NULL);
    memset(check, 0, sizeof(check));
    assert(fread(check, 1, sizeof(check), fp) == sizeof(fake_ipa));
    fclose(fp);
    assert(memcmp(check, fake_ipa, sizeof(fake_ipa)) == 0);

    // Reject non-ZIP payload
    uint8_t bad[16] = "NOTAZIPARCHIVE!";
    rhdr.content_length = sizeof(bad);
    MemReader mr3 = {bad, sizeof(bad), 0, 16};
    char bad_out[512];
    snprintf(bad_out, sizeof(bad_out), "%s/bad.ipa", tmp_dir);
    assert(sideload_stream_ipa_to_file(&rhdr, NULL, 0, mem_read, &mr3, bad_out, &written, err, sizeof(err)) == -1);
    assert(access(bad_out, F_OK) != 0);

    free(mp);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    test_http_and_validation();
    test_streaming(argv[1]);
    printf("SideloadCore C checks passed.\n");
    return 0;
}
"""


def run_cli_mock_test(work: Path):
    ipa = work / "sample.ipa"
    payload = b"PK\x03\x04MOCKIPA_DATA_" + os.urandom(64)
    ipa.write_bytes(payload)
    state = {"installed_bytes": 0, "repaired": False}

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/api/status":
                body = json.dumps({"ok": True, "port": 8787, "stuck_placeholders": 0 if state["repaired"] else 4}).encode()
            elif self.path == "/api/system-apps":
                body = json.dumps({"ok": True, "apps": [{"bundle_id": "com.apple.weather", "status": "installed"}]}).encode()
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            if self.path.startswith("/api/install"):
                clen = int(self.headers["Content-Length"])
                got = self.rfile.read(clen)
                assert got == payload
                state["installed_bytes"] = len(got)
                body = json.dumps({"ok": True, "exit_code": 0, "output": "Installed OK"}).encode()
            elif self.path == "/api/system-apps/repair":
                state["repaired"] = True
                body = json.dumps({"ok": True, "found": 4, "repaired": 4}).encode()
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever, daemon=True)
    t.start()
    try:
        for cmd in (["status"], ["system-apps"], ["repair-system-apps"], ["install", str(ipa)], ["status"]):
            res = subprocess.run(
                [sys.executable, str(ROOT / "scripts/aston-sideload.py"), "--host", "127.0.0.1", "--port", str(port), *cmd],
                check=True, capture_output=True, text=True
            )
            data = json.loads(res.stdout)
            assert data["ok"] is True
        assert state["installed_bytes"] == len(payload)
        assert state["repaired"] is True
    finally:
        srv.shutdown()
        srv.server_close()


def main():
    for rel in ("scripts/build-wifi-userspace.py", "scripts/aston-sideload.py", "scripts/check-aston-sideload-host.py"):
        py_compile.compile(str(ROOT / rel), doraise=True)

    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        raise SystemExit("clang or gcc required for SideloadCore host check")

    with tempfile.TemporaryDirectory(prefix="sideload-host-") as td:
        work = Path(td)
        harness = work / "harness.c"
        harness.write_text(HARNESS_C)
        exe = work / "harness"
        subprocess.run([
            cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-O1",
            "-I", str(ROOT / "scripts/sideload"),
            str(ROOT / "scripts/sideload/SideloadCore.c"),
            str(harness), "-o", str(exe)
        ], check=True)
        subprocess.run([str(exe), str(work)], check=True)
        run_cli_mock_test(work)

        bw_text = (ROOT / "scripts/build-wifi-userspace.py").read_text()
        for needle in (
            '"ProcessType": "Interactive"',
            '"com.apple.private.memorystatus": True',
            "UniXNUSideload.ipa",
            "CMIOExtensionBundleIdentifier",
            "CMIOExtensionMachServiceName",
            "AstonCameraProvider.m",
            "SideloadApp.m",
            "CoreGraphics",
            "QuartzCore",
            "CFBundleSupportedPlatforms",
        ):
            assert needle in bw_text, f"missing {needle} in build-wifi-userspace.py"

        # On macOS CI runners with Xcode iPhoneOS SDK, link and codesign check both binaries cleanly.
        if sys.platform == "darwin" and shutil.which("xcrun"):
            sdk_res = subprocess.run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], capture_output=True, text=True)
            if sdk_res.returncode == 0 and sdk_res.stdout.strip():
                sdk = sdk_res.stdout.strip()
                sideload_dir = ROOT / "scripts/sideload"
                subprocess.run([
                    "xcrun", "clang", "-target", "arm64e-apple-ios27.0",
                    "-isysroot", sdk, "-fobjc-arc", "-O2",
                    "-Wall", "-Wextra", "-Werror",
                    "-I", str(sideload_dir), "-I", str(ROOT / "package"),
                    "-framework", "Foundation", "-framework", "CoreGraphics", "-framework", "ImageIO",
                    str(sideload_dir / "SideloadCore.c"),
                    str(sideload_dir / "SideloadDaemon.m"),
                    "-o", str(work / "unixnu-sideloadd"),
                ], check=True)
                app_bundle = work / "UniXNUSideload.app"
                app_bundle.mkdir(parents=True, exist_ok=True)
                subprocess.run([
                    "xcrun", "clang", "-target", "arm64e-apple-ios27.0",
                    "-isysroot", sdk, "-fobjc-arc", "-O2",
                    "-Wall", "-Wextra", "-Werror",
                    "-framework", "Foundation", "-framework", "CoreFoundation",
                    "-framework", "CoreGraphics", "-framework", "QuartzCore",
                    "-framework", "UIKit", "-framework", "WebKit",
                    str(sideload_dir / "SideloadApp.m"),
                    "-o", str(app_bundle / "UniXNUSideload"),
                ], check=True)
                (app_bundle / "Info.plist").write_bytes(plistlib.dumps({
                    "CFBundleExecutable": "UniXNUSideload",
                    "CFBundleIdentifier": "org.unixnu.sideload",
                    "CFBundlePackageType": "APPL",
                    "CFBundleSupportedPlatforms": ["iPhoneOS"],
                }, fmt=plistlib.FMT_BINARY))
                subprocess.run([
                    "codesign", "--force", "--sign", "-", "--pagesize", "4096",
                    "--digest-algorithm", "sha256", "--identifier", "org.unixnu.sideload",
                    str(app_bundle),
                ], check=True)
                subprocess.run(["codesign", "--verify", "--strict", "--deep", str(app_bundle)], check=True)
                print("SideloadDaemon.m and SideloadApp.m arm64e iOS link & codesign check passed.")
    print("check-aston-sideload-host: ALL PASSED")


if __name__ == "__main__":
    main()
