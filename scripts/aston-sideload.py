#!/usr/bin/env python3
"""Host CLI for UniXNU iOS 27 app sideloading and system-app placeholder restoration.

Talks to unixnu-sideloadd on the phone over Wi-Fi (`--host <ip>`) or over a USB
tunnel (`iproxy 8787 8787`, then `--host 127.0.0.1`), and also supports optional
direct USB installation via pymobiledevice3 / ideviceinstaller (`--usb`).
"""
import argparse
import http.client
import json
from pathlib import Path
import shutil
import subprocess
import sys
import urllib.parse


def request_json(host, port, method, path, body_bytes=None, headers=None, timeout=300):
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        conn.request(method, path, body=body_bytes, headers=headers or {})
        resp = conn.getresponse()
        raw = resp.read().decode("utf-8", errors="replace")
        try:
            data = json.loads(raw)
        except json.JSONDecodeError:
            data = {"ok": False, "raw": raw}
        return resp.status, data
    finally:
        conn.close()


def stream_ipa_http(host, port, ipa_path, bundle_id=None, timeout=300):
    size = ipa_path.stat().st_size
    with ipa_path.open("rb") as fp:
        head = fp.read(4)
        if head != b"PK\x03\x04":
            raise SystemExit(f"{ipa_path}: not a valid IPA/ZIP archive")
        fp.seek(0)
        q = f"?bundle_id={urllib.parse.quote(bundle_id)}" if bundle_id else ""
        conn = http.client.HTTPConnection(host, port, timeout=timeout)
        try:
            conn.putrequest("POST", "/api/install" + q)
            conn.putheader("Content-Type", "application/octet-stream")
            conn.putheader("Content-Length", str(size))
            conn.endheaders()
            sent = 0
            while True:
                chunk = fp.read(1024 * 1024)
                if not chunk:
                    break
                conn.send(chunk)
                sent += len(chunk)
            resp = conn.getresponse()
            raw = resp.read().decode("utf-8", errors="replace")
            try:
                data = json.loads(raw)
            except json.JSONDecodeError:
                data = {"ok": False, "raw": raw}
            return resp.status, data
        finally:
            conn.close()


def usb_install(ipa_path):
    if shutil.which("pymobiledevice3"):
        cmd = ["pymobiledevice3", "apps", "install", str(ipa_path)]
    elif shutil.which("ideviceinstaller"):
        cmd = ["ideviceinstaller", "-i", str(ipa_path)]
    else:
        raise SystemExit(
            "Neither pymobiledevice3 nor ideviceinstaller is installed; "
            "use Wi-Fi (--host <phone-ip>) or `iproxy 8787 8787` with `--host 127.0.0.1`."
        )
    res = subprocess.run(cmd)
    return res.returncode


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1", help="Phone IP address (default 127.0.0.1 for iproxy tunnel)")
    parser.add_argument("--port", type=int, default=8787, help="unixnu-sideloadd HTTP port (default 8787)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("status", help="Show daemon status and placeholder counts")
    p_inst = sub.add_parser("install", help="Sideload an .ipa archive")
    p_inst.add_argument("ipa", type=Path)
    p_inst.add_argument("--bundle-id", default=None)
    p_inst.add_argument("--usb", action="store_true", help="Install over USB via pymobiledevice3/ideviceinstaller")

    sub.add_parser("apps", help="List installed third-party user apps")
    p_un = sub.add_parser("uninstall", help="Uninstall a user app")
    p_un.add_argument("bundle_id")

    sub.add_parser("system-apps", help="List built-in /Applications/*.app status")
    sub.add_parser("repair-system-apps", help="Remove stuck system-app placeholders (Weather, Books, Voice Memos, Find My, etc.)")

    args = parser.parse_args(argv)

    if args.cmd == "install":
        ipa = args.ipa.resolve()
        if not ipa.is_file():
            raise SystemExit(f"IPA not found: {ipa}")
        if args.usb:
            return usb_install(ipa)
        code, data = stream_ipa_http(args.host, args.port, ipa, bundle_id=args.bundle_id)
        print(json.dumps(data, indent=2, ensure_ascii=False))
        return 0 if code == 200 and data.get("ok") else 1

    routes = {
        "status": ("GET", "/api/status"),
        "apps": ("GET", "/api/apps"),
        "system-apps": ("GET", "/api/system-apps"),
        "repair-system-apps": ("POST", "/api/system-apps/repair"),
    }
    if args.cmd in routes:
        method, path = routes[args.cmd]
    elif args.cmd == "uninstall":
        method, path = "POST", "/api/uninstall?bundle_id=" + urllib.parse.quote(args.bundle_id)
    else:
        raise SystemExit(f"unknown command: {args.cmd}")

    code, data = request_json(args.host, args.port, method, path)
    print(json.dumps(data, indent=2, ensure_ascii=False))
    return 0 if code == 200 and data.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
