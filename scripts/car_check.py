"""Observe autonomous delivery over USB. Never send SYNC, pairing, erase or reboot commands."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import time

import httpx
import serial
from qualify import EvidencePort, ROOT, VERSION, diagnostic, resolve_port, timing_ok


def preflight(client):
    health = client.get("health")
    health.raise_for_status()
    data = health.json()
    if data.get("delivery") != "file-v1" or data.get("mongo") is not True:
        raise RuntimeError("Wrong service or MongoDB unavailable")
    # Read-only cursor query exercises the same route and header forwarding as the device.
    probe = client.post("ingest/csv", content=b"?", headers={
        "X-Tracker-Protocol":"file-v1", "X-Tracker-Probe":"1",
        "X-Tracker-Offset":"0", "X-Tracker-Id":"qualification", "X-Firmware":VERSION,
        "X-Session-Id":"preflight", "X-File-Bytes":"1", "X-File-SHA256":"0"*64,
        "X-Tracker-SHA256":hashlib.sha256(b"?").hexdigest()})
    probe.raise_for_status()
    if (probe.headers.get("X-Tracker-Protocol") != "file-v1" or
            probe.headers.get("X-Tracker-Next") != "0"):
        raise RuntimeError("File protocol headers missing")
    return data["source"]


def check_delivery(client, record):
    digest = record["hash"]
    if not re.fullmatch("[a-f0-9]{64}", digest):
        raise RuntimeError("Invalid file digest")
    response = client.get("delivery/"+digest)
    response.raise_for_status()
    proof = response.json()
    if (proof.get("sha256") != digest or proof.get("bytes") != int(record["bytes"]) or
            proof.get("review") != 0 or proof.get("rows", -1) < 0):
        raise RuntimeError("Archive mismatch or measurements require review")
    return proof


def resumed_on_home(checkpoints, record, boot):
    """Match a non-final phone ACK to a later home cursor and final receipt."""
    if record["net"] != "1" or not record["trace"].startswith(boot+"-"):
        return False
    phone = {}
    for item in checkpoints:
        if (item["hash"] != record["hash"] or item["bytes"] != record["bytes"]
                or not item["trace"].startswith(boot+"-")):
            continue
        cycle, offset = int(item["cycle"]), int(item["offset"])
        if not 0 < offset < int(record["bytes"]):
            continue
        if item["kind"] == "[PARTIAL]" and item["net"] == "2":
            phone[cycle] = offset
        if (item["kind"] == "[RESUME]" and item["net"] == "1"
                and cycle == int(record["cycle"])
                and any(c < cycle and ack <= offset for c, ack in phone.items())):
            return True
    return False


def observe(port, client, network, seconds, cycles, log, outage=False, minimum=0, handoff=False):
    """Only count fresh cycles. Require a final proof after the minimum soak."""
    start = time.monotonic()
    first = diagnostic(port)
    if not first["enabled"] or not timing_ok(first):
        raise RuntimeError("Wi-Fi disabled or baseline input latency exceeded")
    last = baseline = first
    offset = len(port.delivered)
    checkpoint = len(port.checkpoints) if handoff else 0
    proved, files = [], []
    armed = None
    offline = not outage
    resumed = False
    while time.monotonic() - start < seconds:
        time.sleep(0.5)
        now = diagnostic(port)
        log.write(json.dumps(dict(now, hostTime=time.time()))+"\n")
        log.flush()
        if now["boot"] != first["boot"] or now["elf"] != first["elf"] or now["uptime"] < last["uptime"]:
            raise RuntimeError("Unexpected reboot")
        if not timing_ok(now):
            raise RuntimeError("Input latency exceeded")
        if now["review"] > first["review"] or now["retained"]:
            raise RuntimeError("Review or retained files need investigation")
        if now["failed"] > first["failed"] and now["failStage"] in ("association","transport") and now["pending"]:
            offline = True
        for r in port.delivered[offset:]:
            if not r["trace"].startswith(first["boot"]+"-"):
                raise RuntimeError("Delivery from another boot")
            if int(r["net"]) != network and not (handoff and not resumed and r["net"] == "2"):
                raise RuntimeError("Delivery on unexpected network")
            proof = check_delivery(client, r)
            files.append(dict(record=r, proof=proof))
            if handoff and resumed_on_home(port.checkpoints[checkpoint:], r, first["boot"]):
                resumed = True
        offset = len(port.delivered)
        if (armed is None and offline and now["ble"] == 4 and now["fix"] and
                now["recorded"] >= last["recorded"] and now["recorded"] >= baseline["recorded"]+5):
            armed = now["clean"]
        if (armed is not None and now["clean"] > armed and now["known"] and
                not now["pending"] and now["cleanNet"] == network and now["uploaded"] > baseline["uploaded"]):
            group = [f["proof"] for f in files if int(f["record"]["cycle"]) == now["clean"]
                     and int(f["record"]["net"]) == network]
            if sum(p["rows"] for p in group) > 0:
                proved.append({"cycle":now["clean"], "files":group})
                print("Verified automatic cycle",now["clean"],"files",len(group),flush=True)
                elapsed = time.monotonic()-start
                if len(proved) >= cycles and elapsed >= minimum and (not handoff or resumed):
                    if len(files) != now["uploaded"] - first["uploaded"]:
                        raise RuntimeError("Delivery count and captured evidence disagree")
                    return {"first":first, "last":now, "proofs":proved, "deliveries":files,
                            "elapsed":elapsed, "resumedOnHome":resumed}
                baseline = now
                armed = None
        last = now
    raise TimeoutError("Insufficient fresh recording, duration, network recovery or verified delivery evidence")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--api", required=True, help="API base including any /api prefix, no credentials")
    parser.add_argument("--port")
    parser.add_argument("--preflight", action="store_true")
    parser.add_argument("--outage", action="store_true", help="require observed transport/association failure with backlog first")
    parser.add_argument("--network", choices=("home","phone"), default="home")
    parser.add_argument("--cycles", type=int, default=2)
    parser.add_argument("--seconds", type=int, default=900)
    parser.add_argument("--min-seconds", type=int, default=0, help="require a clean cycle after this duration")
    parser.add_argument("--handoff", action="store_true", help="require partial phone transfer resumed at home")
    args = parser.parse_args()
    if args.handoff and args.network != "home":
        parser.error("Handoff must end at home")
    if not args.preflight and not args.port:
        parser.error("Provide --port or --preflight")
    url = httpx.URL(args.api)
    if (url.scheme not in ("http","https") or not url.host or url.userinfo or url.query or url.fragment or
            args.cycles < 1 or not 0 <= args.min_seconds < args.seconds):
        parser.error("Invalid base URL or duration")
    auth = None
    if os.getenv("TRACKER_CHECK_USER"):
        if url.scheme != "https":
            parser.error("Use HTTPS for authentication")
        auth = (os.environ["TRACKER_CHECK_USER"],os.environ["TRACKER_CHECK_PASS"])
    out = ROOT/"qualification"/time.strftime("car-%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=False)
    report = {"result":"INCOMPLETE","firmware":VERSION,"network":args.network,
              "outageRequired":args.outage,"cyclesRequired":args.cycles,"minimum":args.min_seconds,"handoff":args.handoff}
    try:
        with httpx.Client(base_url=str(url).rstrip("/")+"/", auth=auth, timeout=25,
                          follow_redirects=False, trust_env=False) as client:
            report["source"] = preflight(client)
            if args.preflight:
                report["result"] = "API ONLY"
                return 0
            with serial.Serial(None,115200,timeout=.4,write_timeout=2) as ser:
                ser.dtr = ser.rts = False
                ser.port = resolve_port(args.port)
                ser.open()
                ser.reset_input_buffer()
                with (out/"trace.jsonl").open("w",encoding="utf8") as trace, \
                     (out/"observations.jsonl").open("w",encoding="utf8") as log:
                    port = EvidencePort(ser,trace)
                    try:
                        report["evidence"] = observe(port,client,1 if args.network=="home" else 2,
                                                     args.seconds,args.cycles,log,args.outage,
                                                     args.min_seconds,args.handoff)
                    finally:
                        report["journal"] = port.journal()
                    if not report["journal"]:
                        raise RuntimeError("Journal dump incomplete")
        report["result"] = "PASS AUTOMATIC DELIVERY"
        return 0
    except Exception as exc:
        report["result"] = "FAIL"
        report["error"] = type(exc).__name__ if isinstance(exc,httpx.HTTPError) else str(exc)
        return 1
    finally:
        (out/"summary.json").write_text(json.dumps(report,indent=2),encoding="utf8")
        print(report["result"], report.get("error",""), "server source",report.get("source","unknown"),out)


if __name__ == "__main__":
    sys.exit(main())
