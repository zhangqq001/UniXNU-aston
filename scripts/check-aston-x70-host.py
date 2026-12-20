#!/usr/bin/env python3
"""Exercise PJE110 MPSS without requiring a phone or a firmware payload."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PKG = ROOT / "package"
if not PKG.is_dir():
    PKG = ROOT / "kits/sheng"
FW = ["QcomMdt.c", "QcomSmem.c", "QcomSmp2p.c", "AstonX70Firmware.c", "AstonX70Memory.c", "AstonX70Scm.c"]
CONTROL = ["QcomGlink.c", "QcomQrtr.c", "AstonX70Control.c", "AstonX70Link.c", "AstonX70Edge.c",
           "QcomRpmh.c", "AstonX70Power.c", "AstonX70Rmtfs.c", "AstonX70Data.c"]
FLAGS = ["-std=c11", "-Wall", "-Wextra", "-Werror", "-O1", "-g", "-fno-omit-frame-pointer",
         "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]


def replay(path):
    values = []
    for row in json.loads(path.read_text()):
        if (not isinstance(row, list) or len(row) != 5 or
                any(type(n) is not int or not 0 <= n < 2**32
                    for i, n in enumerate(row) if not (i == 1 and n is None))):
            raise ValueError("Expected numeric service, version, instance, node and port")
        service, version, instance, node, port = row
        if node == 0:
            # qrtr-lookup displays special DIAG instances without a version.
            if version is None and service != 4097:
                raise ValueError("Unexpected unversioned service")
            if (version or 0) > 255 or instance >= 1 << 24:
                raise ValueError("Invalid QRTR endpoint")
            values.append(f"{service} {version or 0} {instance} {port}\n")
    return "".join(values)


def main():
    probe = (PKG / "AstonX70Probe.cpp").read_text()
    if "gIODTPlane" in probe and "#include <IOKit/IODeviceTreeSupport.h>" not in probe:
        raise SystemExit("The XNU device tree plane requires IODeviceTreeSupport.h")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--headers", type=Path, help="Local *.b00 and *.sizes from this phone")
    parser.add_argument("--replay", type=Path, help="Local numeric qrtr-lookup snapshot")
    parser.add_argument("--firmware-stream", action="store_true",
                        help="Verify a local stdin stream of nonempty bNN pieces and the MDT for each region")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as name:
        td = Path(name)
        cc = os.environ.get("CC", "clang")
        def build(test, sources):
            exe = td / test
            subprocess.run([cc, *FLAGS, *[str(PKG / x) for x in sources],
                            str(PKG / "tests" / (test + ".c")), "-o", exe], check=True)
            return exe

        test = build("aston_x70_host", FW + CONTROL)
        if args.replay:
            subprocess.run([test, "--replay"], input=replay(args.replay), text=True, check=True)
        else:
            subprocess.run([test], check=True)
        ram = build("aston_x70_rmtfs", ["QcomGlink.c", "QcomQrtr.c", "AstonX70Control.c",
                                       "AstonX70Link.c", "AstonX70Rmtfs.c"])
        subprocess.run([ram], check=True)
        packets = build("aston_x70_data", ["QcomQrtr.c", "AstonX70Control.c", "AstonX70Data.c"])
        subprocess.run([packets], check=True)
        headers = build("aston_x70_headers", FW)
        if args.headers:
            subprocess.run([headers, args.headers], check=True)
        stream = build("aston_x70_stream", FW)
        if args.firmware_stream:
            subprocess.run([stream], check=True)
        freestanding = os.environ.copy()
        freestanding.pop("SDKROOT", None)
        for source in FW + CONTROL:
            subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-Werror", "-Os", "-ffreestanding",
                            "-mgeneral-regs-only", "-DKERNEL", "-target", "arm64e-apple-darwin",
                            "-c", PKG / source, "-o", td / (source + ".o")], check=True, env=freestanding)
        print("PASS freestanding arm64e objects for X70 and shared sources")


if __name__ == "__main__":
    main()
