"""Repeatable host, simulated server, V2 build and optional connected-device checks."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

import serial
from serial.tools import list_ports

ROOT = Path(__file__).resolve().parents[1]
PYTHON = sys.executable
PIO = [PYTHON, "-m", "platformio"]
ENV = "heltec_tracker_v2"
VERSION = re.search(r'FW_VERSION\s*=\s*"([^"]+)"',
                    (ROOT / "src/config.h").read_text(encoding="utf8")).group(1)


def resolve_port(name):
    if name != "auto":
        return name
    ports = [p.device for p in list_ports.comports() if p.vid == 0x303A]
    if len(ports) != 1:
        raise RuntimeError("Need exactly one Espressif USB port or an explicit --port")
    return ports[0]


def diagnostic(port, timeout=4):
    port.write(b"DIAG\n")
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        line = port.readline().decode("utf8", "replace").strip()
        if not line.startswith("[DIAG] "):
            continue
        fields = dict(re.findall(r"(\w+)=([^ ]+)", line))
        if fields.get("fw") != VERSION:
            raise RuntimeError("Firmware version mismatch")
        try:
            for key in ("input", "lost", "sampleDrops", "diskDrops", "recovery", "storage",
                        "screen", "events", "uptime", "dispatchMax", "pollMax", "uploaded",
                        "failed", "ack", "total", "http", "enabled", "pending", "samples"):
                fields[key] = int(fields[key])
        except (ValueError, KeyError):
            port.write(b"DIAG\n")
            continue
        if not fields["input"] or not fields["storage"] or any(
                fields[key] for key in ("lost", "sampleDrops", "diskDrops", "recovery")):
            raise RuntimeError("Device reported input, storage or sample loss")
        return fields
    raise TimeoutError("No complete DIAG reply from the target firmware")


def exercise(port, taps, seconds, sync, log):
    def observe():
        snapshot = diagnostic(port)
        log.write(json.dumps(snapshot) + "\n")
        log.flush()
        return snapshot

    before = observe()
    if before["screen"] >= 4:
        raise RuntimeError("Exit the device picker before navigation checks")
    if sync:
        if not before["enabled"] or not (before["pending"] or before["samples"]):
            raise RuntimeError("Sync proof requires enabled profiles and queued data")
        port.write(b"SYNC\n")
    start = time.monotonic()
    previous = before
    for i in range(taps):
        port.write(b"UITAP\n")
        deadline = time.monotonic() + 1.0
        while True:
            time.sleep(0.025)
            current = observe()
            if current["events"] > previous["events"]:
                break
            if time.monotonic() >= deadline:
                raise RuntimeError(f"Tap {i+1} not handled")
        if (current["events"] != previous["events"] + 1 or
                current["screen"] != (previous["screen"] + 1) % 4 or
                current["uptime"] < previous["uptime"]):
            raise RuntimeError("Unexpected screen, input count or reboot")
        previous = current
    while time.monotonic() - start < seconds:
        time.sleep(max(0, min(1, seconds - (time.monotonic() - start))))
        current = observe()
        if current["uptime"] < previous["uptime"]:
            raise RuntimeError("Device restarted during observation")
        previous = current
    if previous["dispatchMax"] > 100 or previous["pollMax"] > 30:
        raise RuntimeError("Input timing budget exceeded, see diagnostics")
    if sync and (previous["uploaded"] <= before["uploaded"] or
                 previous["failed"] != before["failed"] or previous["pending"]):
        raise RuntimeError("No clean verified drain in observation window")
    return {"first": before, "last": previous, "synthetic_taps": taps,
            "sync": "verified" if sync else "not requested"}


def build(reports, env, flash):
    # Never install test credentials in a user's working tree. A clean checkout
    # compiles a throwaway dual-profile image with unreachable .invalid URLs.
    secrets = ROOT / "src/secrets.h"
    if secrets.exists():
        reports["configuration"] = "local"
        if flash:
            text = secrets.read_text(encoding="utf8")
            if not any(re.search(rf'WIFI_SSID{i}\s*=\s*"[^"]+"', text) and
                       re.search(rf'INGEST_URL{i}\s*=\s*"https?://[^"]+"', text)
                       for i in ("", "2")) or ".invalid/" in text:
                raise RuntimeError("Refusing flash without a configured local SSID and URL")
        subprocess.run(PIO + ["run", "-e", ENV], cwd=ROOT, env=env, check=True)
    else:
        if flash:
            raise RuntimeError("Refusing flash without local src/secrets.h")
        import shutil
        reports["configuration"] = "temporary dual-profile test build"
        with tempfile.TemporaryDirectory() as tmp:
            dest = Path(tmp)
            for folder in ("src", "hardware"):
                shutil.copytree(ROOT / folder, dest / folder)
            shutil.copy2(ROOT / "platformio.ini", dest)
            text = (dest / "src/secrets.h.example").read_text(encoding="utf8")
            for key, value in {"WIFI_SSID":"test-home","WIFI_SSID2":"test-phone",
                               "INGEST_URL":"http://home.invalid/ingest/csv",
                               "INGEST_URL2":"https://phone.invalid/api/ingest/csv",
                               "INGEST_USER":"fixture","INGEST_PASS":"fixture"}.items():
                text = re.sub(rf'({key}\s*=\s*)""', rf'\1"{value}"', text)
            (dest / "src/secrets.h").write_text(text, encoding="utf8")
            subprocess.run(PIO + ["run", "-e", ENV], cwd=dest, env=env, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="COM3, /dev/ttyACM0 or auto. Omit for host-only")
    parser.add_argument("--trials", type=int, default=10000)
    parser.add_argument("--taps", type=int, default=100)
    parser.add_argument("--seconds", type=int, default=180, help="device observation duration")
    parser.add_argument("--flash", action="store_true", help="write local V2 firmware to explicit port")
    parser.add_argument("--sync", action="store_true", help="request and verify real queued upload")
    parser.add_argument("--legacy-device-suite", action="store_true",
                        help="disruptive lab only: changes pairing, clears logs, syncs and reboots")
    args = parser.parse_args()
    if (args.flash or args.sync or args.legacy_device_suite) and not args.port:
        parser.error("Device actions require --port")
    if args.flash and args.port == "auto":
        parser.error("Flash requires a named port")
    if min(args.trials, args.seconds, args.taps) < 1:
        parser.error("Provide positive trial, duration and tap counts")
    out = ROOT / "qualification" / time.strftime("%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=False)
    report = {"firmware": VERSION, "trials": args.trials, "device": "NOT RUN",
              "host": "NOT RUN", "build": "NOT RUN", "result": "INCOMPLETE"}
    try:
        report["host"] = "RUNNING"
        env = os.environ.copy()
        with tempfile.TemporaryDirectory() as tmp:
            fixture = Path(tmp) / "upload.bin"
            env.update(TRACKER_FIXTURE=str(fixture), TRACKER_TRIALS=str(args.trials))
            for command in (PIO + ["test", "-e", "native"],
                            [PYTHON, "scripts/check_ingest.py"],
                            [PYTHON, "scripts/check_qualify.py"]):
                subprocess.run(command, cwd=ROOT, env=env, check=True)
            report["fixture_sha256"] = hashlib.sha256(fixture.read_bytes()).hexdigest()
        report["host"] = "PASS"
        report["build"] = "RUNNING"
        build(report, env, args.flash)
        report["build"] = "PASS"
        if args.port:
            report["device"] = "RUNNING"
            name = resolve_port(args.port)
            if args.flash:
                subprocess.run(PIO + ["run", "-e", ENV, "-t", "upload", "--upload-port", name],
                               cwd=ROOT, check=True)
                time.sleep(10)
            with serial.Serial(port=None, baudrate=115200, timeout=0.3, write_timeout=2) as ser:
                ser.dtr = ser.rts = False
                ser.port = name
                ser.open()
                ser.reset_input_buffer()
                with (out / "diagnostics.jsonl").open("w", encoding="utf8") as log:
                    report["device"] = exercise(ser, args.taps, args.seconds, args.sync, log)
            if args.legacy_device_suite:
                subprocess.run([PYTHON, "scripts/test_device.py", "--port", name], cwd=ROOT, check=True)
                report["legacy_exit"] = 0
        report["result"] = "PASS REQUESTED CHECKS" if args.port else "HOST ONLY"
        return 0
    except Exception as exc:
        for key in ("host", "build", "device"):
            if report[key] == "RUNNING":
                report[key] = "FAIL"
        report["result"] = "FAIL"
        report["error"] = str(exc)
        return 1
    finally:
        (out / "summary.json").write_text(json.dumps(report, indent=2), encoding="utf8")
        print(json.dumps(report, indent=2))
        print(out)

if __name__ == "__main__":
    sys.exit(main())
