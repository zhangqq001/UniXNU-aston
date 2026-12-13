#!/usr/bin/env python3
"""Stage the native supplicant and its launchd job for the existing Data addon."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib

root = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("output", type=Path)
parser.add_argument("target", choices=("ios27",))
args = parser.parse_args()
out = args.output.resolve()
out.mkdir(parents=True, exist_ok=True)
(out / "report.json").unlink(missing_ok=True)
component = root / "drivers/Ath12kWifi"
firmware_prefix = re.search(r'^#define SHENG_WIFI_FIRMWARE_PREFIX "([^"]+)"$',
    (root / "package/WifiFirmware.h").read_text(), re.M).group(1)
firmware_source = root / "firmware/wcn7850"
# aston: no firmware/wcn7850 in this repository. The kernel reads the WCN7850 firmware and the phone's board data from the root image
# object "Wifi" (package/WifiFirmware.c, scripts/make-aston-wifi-object.py), so the addon carries none.
firmware_manifest = (json.loads((firmware_source / "manifest.json").read_text())["files"]
                     if (firmware_source / "manifest.json").is_file() else {})
if firmware_manifest and not {'amss.bin', 'm3.bin', 'board-2.bin'} <= firmware_manifest.keys():
    raise SystemExit("missing required WCN7850 firmware inputs")
shutil.rmtree(out / 'firmware', ignore_errors=True)
(out / 'firmware').mkdir()
if not firmware_manifest:
    firmware_prefix = None
for name, expected in firmware_manifest.items():
    if name not in ('amss.bin', 'amss2.bin', 'm3.bin', 'board-2.bin'):
        raise SystemExit("unsupported WCN7850 firmware name")
    data = (firmware_source / name).read_bytes()
    if len(data) != expected['bytes'] or hashlib.sha256(data).hexdigest() != expected['sha256']:
        raise SystemExit("WCN7850 firmware differs from manifest: " + name)
    (out / 'firmware' / name).write_bytes(data)
subprocess.run([sys.executable, component / "tools/build-supplicant.py", "--target", "ios"], check=True)
for name in ("bin", "etc/wifi", "daemons"):
    (out / name).mkdir(parents=True, exist_ok=True)
binary = out / "bin/unixnu-wpa_supplicant"
shutil.copy2(component / "out/wpa-ios/bin/wpa_supplicant", binary)
binary.chmod(0o755)
entitlements = out / "entitlements.plist"
entitlements.write_bytes(plistlib.dumps({"com.apple.private.security.no-container": True}))
subprocess.run(["codesign", "--force", "--sign", "-", "--pagesize", "4096", "--identifier",
    "org.unixnu.wifi.supplicant", "--entitlements", entitlements, binary], check=True)
subprocess.run(["codesign", "--verify", "--strict", binary], check=True)
detail = subprocess.run(["codesign", "--display", "--verbose=4", binary], check=True,
                        capture_output=True, text=True).stderr
match = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
if not match: raise SystemExit("signed supplicant has no CDHash")
(out / "etc/wifi/wpa_supplicant.conf").write_text("# Networks arrive from the native Wi-Fi control channel.\nap_scan=1\n")
job = {"Label": "org.unixnu.wifi.supplicant", "ProgramArguments": [
    "/usr/libexec/unixnu-wpa_supplicant", "-Dsheng", "-ien0",
    "-c/private/var/ngpu/etc/wifi/wpa_supplicant.conf", "-q", "-s"],
    "RunAtLoad": True, "KeepAlive": True, "ThrottleInterval": 3, "UserName": "root",
    "Umask": 0o77, "ProcessType": "Interactive"}
(out / "daemons/org.unixnu.wifi.supplicant.plist").write_bytes(plistlib.dumps(job))

sideload_src = root / "scripts/sideload"
sideload_bin = out / "bin/unixnu-sideloadd"
sdk = subprocess.run(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], check=True,
                     capture_output=True, text=True).stdout.strip()
sideload_flags = [
    "-target", "arm64e-apple-ios27.0", "-isysroot", sdk, "-fobjc-arc", "-O2",
    "-Wall", "-Wextra", "-Werror", "-I", str(sideload_src), "-I", str(root / "package"),
    "-framework", "Foundation", "-framework", "CoreGraphics", "-framework", "ImageIO",
]
subprocess.run([
    "xcrun", "clang", *sideload_flags,
    str(sideload_src / "SideloadCore.c"),
    str(sideload_src / "SideloadDaemon.m"),
    "-o", str(sideload_bin),
], check=True)
sideload_bin.chmod(0o755)
sideload_entitlements = out / "sideload-entitlements.plist"
sideload_entitlements.write_bytes(plistlib.dumps({
    "application-identifier": "org.unixnu.sideloadd",
    "platform-application": True,
    "com.apple.private.security.no-container": True,
    "com.apple.private.memorystatus": True,
    "com.apple.private.mobileinstall.allowedSPI": [
        "Install", "InstallForLaunchServices",
        "Uninstall", "UninstallForLaunchServices",
        "Lookup", "Browse",
    ],
    "com.apple.lsapplicationworkspace.rebuildappdatabases": True,
    "com.apple.security.exception.mach-lookup.global-name": [
        "com.apple.mobile.installd",
        "com.apple.lsd.mapdb",
        "com.apple.lsd.modifydb",
        "com.apple.lsd.xpc",
        "com.apple.installcoordinationd",
    ],
}))
subprocess.run([
    "codesign", "--force", "--sign", "-", "--pagesize", "4096",
    "--digest-algorithm", "sha256", "--identifier", "org.unixnu.sideloadd",
    "--entitlements", sideload_entitlements, sideload_bin,
], check=True)
subprocess.run(["codesign", "--verify", "--strict", sideload_bin], check=True)
sideload_detail = subprocess.run(["codesign", "--display", "--verbose=4", sideload_bin], check=True,
                                 capture_output=True, text=True).stderr
sideload_match = re.search(r"^CDHash=([0-9a-f]{40})$", sideload_detail, re.M)
if not sideload_match: raise SystemExit("signed unixnu-sideloadd has no CDHash")
sideload_job = {
    "Label": "org.unixnu.sideloadd",
    "ProgramArguments": ["/usr/libexec/unixnu-sideloadd", "--port", "8787"],
    "RunAtLoad": True, "KeepAlive": True, "ThrottleInterval": 5, "UserName": "root",
    "ProcessType": "Interactive", "EnableTransactions": False, "EnablePressuredExit": False,
}
(out / "daemons/org.unixnu.sideloadd.plist").write_bytes(plistlib.dumps(sideload_job))

# Register our own CMIO provider, leaving the stock Camera app and system jobs intact.
camera_id = "org.unixnu.camera"
camera_bin = out / "bin/unixnu-camera"
camera_info = out / "camera-info.plist"
camera_info.write_bytes(plistlib.dumps({
    "CFBundleIdentifier": camera_id, "CFBundleExecutable": camera_bin.name,
    "CFBundleName": "Aston Camera", "CFBundleVersion": "1",
    "CMIOExtension": {"CMIOExtensionMachServiceName": camera_id},
}))
subprocess.run([
    "xcrun", "clang", *sideload_flags, "-framework", "AVFoundation",
    "-framework", "CoreMedia", "-framework", "CoreVideo", "-framework", "IOSurface",
    "-Wl,-sectcreate,__TEXT,__info_plist," + str(camera_info),
    str(sideload_src / "AstonCameraProvider.m"), "-o", str(camera_bin),
], check=True)
camera_bin.chmod(0o755)
# Only the CMIO provider allocates shareable NV12 preview surfaces.
camera_policy = {
    "com.apple.private.security.no-container": True,
    "com.apple.security.iokit-user-client-class": ["IOSurfaceRootUserClient"],
}
camera_entitlements = out / "camera-entitlements.plist"
camera_entitlements.write_bytes(plistlib.dumps(camera_policy))
subprocess.run([
    "codesign", "--force", "--sign", "-", "--timestamp=none",
    "--digest-algorithm", "sha256", "--identifier", camera_id,
    "--entitlements", camera_entitlements, camera_bin,
], check=True)
subprocess.run(["codesign", "--verify", "--strict", camera_bin], check=True)
signed_camera_policy = subprocess.check_output(
    ["codesign", "-d", "--entitlements", ":-", camera_bin], stderr=subprocess.DEVNULL,
)
if plistlib.loads(signed_camera_policy) != camera_policy:
    raise SystemExit("Signed camera entitlements differ from the requested IOSurface policy")
camera_job = {
    "Label": camera_id, "ProgramArguments": ["/usr/libexec/" + camera_bin.name],
    "UserName": "root", "ProcessType": "Interactive", "ThrottleInterval": 60,
    "RunAtLoad": True, "MachServices": {camera_id: True},
    "LaunchEvents": {"com.apple.cmio.registerassistantservice.system-extensions.matching": {
        camera_id + ".extension.discovery": {"CMIOExtensionBundleIdentifier": camera_id}
    }},
}
(out / "daemons" / (camera_id + ".plist")).write_bytes(plistlib.dumps(camera_job))

def make_sideload_icon_png(size: int) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xffffffff)

    rows = bytearray()
    half = size / 2.0
    radius = size * 0.22
    inner = half - radius
    for y in range(size):
        rows.append(0)
        dy = abs(y + 0.5 - half)
        for x in range(size):
            dx = abs(x + 0.5 - half)
            qx, qy = max(dx - inner, 0.0), max(dy - inner, 0.0)
            in_badge = (qx * qx + qy * qy) <= radius * radius
            nx, ny = (x + 0.5) / size, (y + 0.5) / size
            arrow = (
                (0.44 <= nx <= 0.56 and 0.23 <= ny <= 0.57)
                or (0.50 <= ny <= 0.67 and abs(nx - 0.50) <= max(0.0, (0.67 - ny) * 1.15))
                or (0.27 <= nx <= 0.73 and 0.72 <= ny <= 0.79)
            )
            if not in_badge:
                rows.extend((0, 0, 0, 0))
            elif arrow:
                rows.extend((242, 248, 255, 255))
            else:
                rows.extend((16, int(42 + ny * 38), int(84 + ny * 72), 255))
    ihdr = struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b"")

app_stage = out / "sideload-app"
shutil.rmtree(app_stage, ignore_errors=True)
app_bundle = app_stage / "Payload/UniXNUSideload.app"
app_bundle.mkdir(parents=True, exist_ok=True)
app_bin = app_bundle / "UniXNUSideload"
subprocess.run([
    "xcrun", "clang", "-target", "arm64e-apple-ios27.0", "-isysroot", sdk,
    "-fobjc-arc", "-O2", "-Wall", "-Wextra", "-Werror",
    "-framework", "Foundation", "-framework", "CoreFoundation",
    "-framework", "CoreGraphics", "-framework", "QuartzCore",
    "-framework", "UIKit", "-framework", "WebKit",
    str(sideload_src / "SideloadApp.m"), "-o", str(app_bin),
], check=True)
app_bin.chmod(0o755)
(app_bundle / "PkgInfo").write_bytes(b"APPL????")
(app_bundle / "AppIcon60x60@2x.png").write_bytes(make_sideload_icon_png(120))
(app_bundle / "AppIcon60x60@3x.png").write_bytes(make_sideload_icon_png(180))
(app_bundle / "Info.plist").write_bytes(plistlib.dumps({
    "CFBundleDevelopmentRegion": "zh_CN",
    "CFBundleDisplayName": "UniXNU 侧载",
    "CFBundleExecutable": "UniXNUSideload",
    "CFBundleIdentifier": "org.unixnu.sideload",
    "CFBundleInfoDictionaryVersion": "6.0",
    "CFBundleName": "UniXNU 侧载",
    "CFBundlePackageType": "APPL",
    "CFBundleShortVersionString": "1.0",
    "CFBundleSupportedPlatforms": ["iPhoneOS"],
    "CFBundleVersion": "1",
    "LSRequiresIPhoneOS": True,
    "MinimumOSVersion": "17.0",
    "UIDeviceFamily": [1, 2],
    "UIRequiredDeviceCapabilities": ["arm64"],
    "UILaunchScreen": {},
    "CFBundleIcons": {"CFBundlePrimaryIcon": {"CFBundleIconFiles": ["AppIcon60x60"]}},
    "CFBundleIcons~ipad": {"CFBundlePrimaryIcon": {"CFBundleIconFiles": ["AppIcon60x60"]}},
    "NSAppTransportSecurity": {"NSAllowsArbitraryLoads": True, "NSAllowsLocalNetworking": True},
    "UIApplicationSceneManifest": {
        "UIApplicationSupportsMultipleScenes": False,
        "UISceneConfigurations": {
            "UIWindowSceneSessionRoleApplication": [{
                "UISceneConfigurationName": "Default Configuration",
                "UISceneDelegateClassName": "UniXNUSideloadSceneDelegate",
            }],
        },
    },
}, fmt=plistlib.FMT_BINARY))
subprocess.run([
    "codesign", "--force", "--sign", "-", "--pagesize", "4096",
    "--digest-algorithm", "sha256", "--identifier", "org.unixnu.sideload", app_bundle,
], check=True)
subprocess.run(["codesign", "--verify", "--strict", "--deep", app_bundle], check=True)
ipa_path = out / "etc/wifi/UniXNUSideload.ipa"
ipa_path.parent.mkdir(parents=True, exist_ok=True)
with zipfile.ZipFile(ipa_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
    for d in (app_stage / "Payload", app_bundle):
        zi = zipfile.ZipInfo(d.relative_to(app_stage).as_posix() + "/", date_time=(2026, 1, 1, 0, 0, 0))
        zi.create_system = 3
        zi.external_attr = (0o40755 << 16) | 0x10
        zf.writestr(zi, b"")
    for item in sorted(app_bundle.rglob("*")):
        rel = item.relative_to(app_stage).as_posix()
        if item.is_dir():
            zi = zipfile.ZipInfo(rel + "/", date_time=(2026, 1, 1, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (0o40755 << 16) | 0x10
            zf.writestr(zi, b"")
        elif item.is_file():
            zi = zipfile.ZipInfo(rel, date_time=(2026, 1, 1, 0, 0, 0))
            zi.create_system = 3
            zi.external_attr = (0o100755 if item == app_bin else 0o100644) << 16
            zf.writestr(zi, item.read_bytes())
shutil.rmtree(app_stage, ignore_errors=True)
self_app_ipa_sha256 = hashlib.sha256(ipa_path.read_bytes()).hexdigest()

files = [path for name in ("bin", "etc/wifi", "daemons", "firmware") for path in sorted((out / name).rglob("*")) if path.is_file()]
(out / "report.json").write_text(json.dumps({"built": True, "target": args.target,
    "cdhash": match[1], "hardware_verified": False, "firmware_prefix": firmware_prefix,
    "sideload": {"cdhash": sideload_match[1], "label": sideload_job["Label"], "port": 8787, "self_app_ipa_sha256": self_app_ipa_sha256},
    "files": {str(path.relative_to(out)): hashlib.sha256(path.read_bytes()).hexdigest() for path in files},
    "supplicant": json.loads((component / "out/wpa-ios/report.json").read_text())}, indent=2) + "\n")
print(f"staged signed native Wi-Fi service: {out}; CDHash {match[1]}; sideload CDHash {sideload_match[1]}")
