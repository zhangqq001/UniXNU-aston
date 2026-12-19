#!/usr/bin/env python3
"""Compile with Xcode, then run the offline storage check on a disposable iOS simulator."""
from pathlib import Path
import json
import os
import re
import subprocess
import tempfile
import time
import uuid

HERE = Path(__file__).resolve().parent
BUNDLE = "org.ace3diagnostics.LocalCheck"


def run(*args, capture=False, timeout=180):
    result = subprocess.run(args, cwd=HERE, check=True, text=True, timeout=timeout,
                            stdout=subprocess.PIPE if capture else None)
    return result.stdout.strip() if capture else None


def choose_device(data):
    choices = []
    for runtime, devices in data["devices"].items():
        version = re.fullmatch(r"com\.apple\.CoreSimulator\.SimRuntime\.iOS-([0-9-]+)", runtime)
        if not version:
            continue
        order = tuple(map(int, version[1].split("-")))
        for device in devices:
            kind = device.get("deviceTypeIdentifier", "")
            if (device.get("isAvailable") and "SimDeviceType.iPhone-" in kind and order[0] >= 16):
                choices.append((order, kind, runtime))
    if not choices:
        raise RuntimeError("An available iPhone simulator runtime is required")
    _, kind, runtime = max(choices)
    return kind, runtime


def validate(result):
    if result.get("simulator") is not True or type(result.get("policyAvailable")) is not bool:
        raise ValueError("Expected a simulator policy observation")
    for name in ("ordinary", "withContext"):
        trial = result.get(name, {})
        if not (all(type(trial.get(key)) is int and trial[key] == 0 for key in ("add", "read", "remove"))
                and trial.get("matched") is True):
            # Include only numeric status results in failure output.
            codes = [trial.get(k) if type(trial.get(k)) is int else None for k in ("add", "read", "remove")]
            raise ValueError(f"{name} marker check failed (add/read/remove {codes})")
        print(f"{name} marker insert, read, comparison and cleanup passed.", flush=True)
    print("Owner authentication capability on this simulator:", result["policyAvailable"], flush=True)


def exercise(app):
    listing = json.loads(run("xcrun", "simctl", "list", "devices", "available", "-j", capture=True))
    kind, runtime = choose_device(listing)
    print("Simulator:", kind.rsplit(".", 1)[-1], runtime.rsplit(".", 1)[-1], flush=True)
    device = run("xcrun", "simctl", "create", "LocalCheck-" + uuid.uuid4().hex[:10],
                 kind, runtime, capture=True)
    if not re.fullmatch(r"[0-9A-Fa-f-]{36}", device):
        raise RuntimeError("Unexpected simulator identifier")
    try:
        run("xcrun", "simctl", "bootstatus", device, "-b", timeout=270)
        run("xcrun", "simctl", "install", device, app)
        run("xcrun", "simctl", "launch", device, BUNDLE, "--local-check-ci", capture=True)
        container = run("xcrun", "simctl", "get_app_container", device, BUNDLE, "data", capture=True)
        report = Path(container) / "Documents/sample.json"
        for _ in range(75):
            if report.is_file():
                validate(json.loads(report.read_text(encoding="utf-8")))
                return
            time.sleep(1)
        raise TimeoutError("Simulator did not produce a result within 75 seconds")
    finally:
        # The identifier is returned by our own create command. Never erase other simulators.
        subprocess.run(["xcrun", "simctl", "shutdown", device], timeout=60, check=False)
        run("xcrun", "simctl", "delete", device)


def main():
    run("xcodebuild", "-version")
    with tempfile.TemporaryDirectory(prefix="LocalCheck-") as temp:
        root = Path(temp)
        run("xcrun", "--sdk", "macosx", "swiftc", "-parse-as-library", "LocalCheck.swift",
            "Checks.swift", "-o", root / "Checks")
        run(root / "Checks")
        common = ["xcodebuild", "-quiet", "-project", "LocalCheck.xcodeproj",
                  "-scheme", "LocalCheck", "-configuration", "Debug", "-derivedDataPath", root / "build"]
        run(*common, "-destination", "generic/platform=iOS", "CODE_SIGNING_ALLOWED=NO", "build",
            timeout=360)
        print("iPhoneOS build passed. This target was compiled without a provisioning profile.", flush=True)
        run(*common, "-destination", "generic/platform=iOS Simulator", "ONLY_ACTIVE_ARCH=YES",
            "ARCHS=" + os.uname().machine, "build", timeout=360)
        exercise(root / "build/Build/Products/Debug-iphonesimulator/LocalCheck.app")
    print("Simulator validation complete. Physical device results remain separate.", flush=True)


if __name__ == "__main__":
    main()
