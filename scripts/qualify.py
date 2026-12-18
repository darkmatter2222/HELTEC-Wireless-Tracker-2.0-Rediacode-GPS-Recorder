"""Repeatable host, simulated server, V2 build and optional connected-device checks."""
import argparse
from datetime import datetime, timezone
import shutil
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


class EvidencePort:
    """Keep only selected trace records, including replies before a failed check."""
    def __init__(self, port, output):
        self.port = port
        self.output = output
        self.delivered = []
        self.checkpoints = []

    def write(self, data):
        return self.port.write(data)

    def readline(self):
        raw = self.port.readline()
        line = raw.decode("utf8", "replace").strip()
        if line.startswith(("[DELIVERED] ", "[PARTIAL] ", "[RESUME] ")):
            fields = dict(re.findall(r"(\w+)=([^ ]+)", line))
            if re.fullmatch("[0-9a-f]{64}", fields.get("hash","")):
                if line.startswith("[DELIVERED] "):
                    self.delivered.append(fields)
                else:
                    fields["kind"] = line.split()[0]
                    self.checkpoints.append(fields)
        if line.startswith(("[PARTIAL] ", "[RESUME] ", "[VERIFIED] ", "[DELIVERED] ", "[DIAG] ", "[INPUT] ", "[POST] ", "[UPLOAD] ", "[LOG] ",
                            "Backtrace:", "Guru Meditation Error:", "ELF file SHA256:")) or (
                re.match(r"^\d+,\d+,[A-Z_]+,", line) and "boot=" in line):
            self.output.write(json.dumps({"utc": datetime.now(timezone.utc).isoformat(),
                                          "line": line[:1024]}) + "\n")
            self.output.flush()
        return raw

    def journal(self):
        self.write(b"LOG\n")
        end = time.monotonic()+10
        while time.monotonic() < end:
            if b"bytes total)" in self.readline():
                return True
        return False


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
                        "failed", "ack", "total", "http", "enabled", "pending", "samples", "journal", "logLost", "clipped",
                        "known", "clean", "cleanNet", "review", "retained", "recorded",
                        "ble", "fix", "minHeap", "largest", "display", "painted", "paintScreen",
                        "paintMs", "paintMax", "composeUs", "waitUs", "spiUs", "pixels",
                        "bootPoll", "runPoll", "assocFail", "fileFail", "removeFail",
                        "failAt", "failCycle", "failHttp"):
                fields[key] = int(fields[key])
        except (ValueError, KeyError):
            port.write(b"DIAG\n")
            continue
        if not (re.fullmatch(r"[0-9a-f]{8}", fields.get("boot","")) and
                re.fullmatch(r"[0-9a-f]{16}", fields.get("elf",""))):
            port.write(b"DIAG\n")
            continue
        if fields["display"] != 1 or not fields.get("failStage") or not fields.get("failTrace"):
            raise RuntimeError("Missing display worker or failure diagnostics")
        if fields["failed"] != sum(fields[k] for k in ("assocFail","fileFail","removeFail")):
            raise RuntimeError("Unaccounted upload failure")
        if not fields["journal"] or fields["logLost"] or fields["clipped"]:
            raise RuntimeError("Incomplete journal, see trace.jsonl")
        if not fields["input"] or not fields["storage"] or any(
                fields[key] for key in ("lost", "sampleDrops", "diskDrops", "recovery")):
            raise RuntimeError("Device reported input, storage or sample loss")
        return fields
    raise TimeoutError("No complete DIAG reply from the target firmware")


def timing_ok(snapshot):
    return (snapshot["dispatchMax"] <= 100 and snapshot["pollMax"] <= 30
            and snapshot["paintMax"] <= 100)


def exercise(port, taps, seconds, sync, log, metrics=None):
    if metrics is None:
        metrics = {}
    samples = {key: [] for key in ("paintMs", "composeUs", "waitUs", "spiUs", "pixels")}
    metrics.update(completed=0, late=0)

    def observe():
        snapshot = diagnostic(port)
        snapshot["hostUtc"] = datetime.now(timezone.utc).isoformat()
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
        # Allow time to classify late events. The 100 ms acceptance limit stays fixed.
        deadline = time.monotonic() + 5
        expected = previous["events"] + 1
        screen = (previous["screen"] + 1) % 4
        while True:
            time.sleep(0.025)
            current = observe()
            if current["boot"] != before["boot"] or current["elf"] != before["elf"] or current["uptime"] < previous["uptime"]:
                raise RuntimeError(f"Reboot or image change during tap {i+1}")
            if current["events"] not in (expected-1, expected) or current["painted"] > expected:
                raise RuntimeError(f"Unexpected input count at tap {i+1}")
            if current["events"] == expected and current["painted"] == expected:
                if current["screen"] != screen or current["paintScreen"] != screen or not current["pixels"]:
                    raise RuntimeError(f"Incorrect screen or empty transfer at tap {i+1}")
                break
            if time.monotonic() >= deadline:
                missing = "dispatch" if current["events"] < expected else "display completion"
                raise RuntimeError(f"Tap {i+1} missing {missing} after 5s")
        metrics["completed"] += 1
        metrics["late"] += int(current["paintMs"] > 100)
        for key, values in samples.items():
            values.append(current[key])
        previous = current
    for key, values in samples.items():
        if values:
            values.sort()
            metrics[key] = {f"p{q}": values[(len(values)*q+99)//100-1] for q in (50,95,99,100)}
    while time.monotonic() - start < seconds:
        time.sleep(max(0, min(1, seconds - (time.monotonic() - start))))
        current = observe()
        if current["boot"] != previous["boot"] or current["uptime"] < previous["uptime"]:
            raise RuntimeError("Device restarted during observation")
        previous = current
    if metrics["late"] or not timing_ok(previous):
        raise RuntimeError("Input timing budget exceeded, see diagnostics")
    if sync and (previous["uploaded"] <= before["uploaded"] or
                 previous["failed"] != before["failed"] or previous["pending"] or
                 previous["clean"] <= before["clean"] or not previous["known"] or
                 previous["retained"] or previous["review"] != before["review"]):
        raise RuntimeError("No clean verified drain in observation window")
    return {"timing": metrics, "first": before, "last": previous, "synthetic_taps": taps,
            "sync": "verified" if sync else "not requested"}


def build(reports, env, flash, out):
    # Keep private local symbols for decoding PC addresses from a crash.
    def symbols(root):
        folder = Path(env.get("PLATFORMIO_BUILD_DIR", root / ".pio" / "build"))
        if not folder.is_absolute():
            folder = root / folder
        elf = folder / ENV / "firmware.elf"
        if not elf.is_file():
            raise RuntimeError("Missing ELF symbols in " + str(folder))
        reports["built_elf_sha256"] = hashlib.sha256(elf.read_bytes()).hexdigest()
        shutil.copyfile(elf, out / "firmware.elf")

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
        symbols(ROOT)
    else:
        if flash:
            raise RuntimeError("Refusing flash without local src/secrets.h")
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
            symbols(dest)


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
        report["viewer"] = "NOT RUN (requires Node 20+)"
        if shutil.which("node"):
            version = subprocess.check_output(["node","-p","process.versions.node"], text=True)
            if int(version.split(".")[0]) >= 20:
                subprocess.run(["node", "scripts/check_viewer_trace.mjs"], cwd=ROOT, check=True)
                report["viewer"] = "PASS"
        report["host"] = "PASS"
        report["build"] = "RUNNING"
        build(report, env, args.flash, out)
        revision = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT,
                                  capture_output=True, text=True)
        report["checkout"] = revision.stdout.strip() or "unknown"
        report["modified"] = bool(subprocess.run(["git","status","--porcelain","--","src",
                                  "platformio.ini","hardware"],cwd=ROOT,capture_output=True).stdout)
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
                with (out / "trace.jsonl").open("w", encoding="utf8") as stream:
                    port = EvidencePort(ser, stream)
                    try:
                        with (out / "diagnostics.jsonl").open("w", encoding="utf8") as log:
                            report["timing"] = {}
                            report["device"] = exercise(port, args.taps, args.seconds, args.sync, log, report["timing"])
                    finally:
                        try:
                            report["journal_dump"] = port.journal()
                        except (OSError, serial.SerialException):
                            report["journal_dump"] = False
                    match = report["built_elf_sha256"].startswith(report["device"]["first"]["elf"])
                    report["symbols_match_device"] = match
                    if args.flash and not match:
                        raise RuntimeError("Flashed firmware and archived symbols differ")
                    if not report["journal_dump"]:
                        raise RuntimeError("Journal dump incomplete")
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
