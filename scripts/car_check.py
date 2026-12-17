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
from qualify import EvidencePort, ROOT, VERSION, diagnostic, resolve_port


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


def observe(port, client, network, seconds, cycles, log, outage=False):
    """Require fresh outdoor samples, then new successful automatic cycles."""
    deadline = time.monotonic()+seconds
    first = diagnostic(port)
    if not first["enabled"]:
        raise RuntimeError("Wi-Fi profiles disabled")
    last = first
    offset = len(port.delivered)
    proved = []
    armed = None
    offline = not outage
    while time.monotonic() < deadline:
        time.sleep(0.5)
        now = diagnostic(port)
        log.write(json.dumps(dict(now, hostTime=time.time()))+"\n")
        log.flush()
        if now["boot"] != first["boot"] or now["elf"] != first["elf"] or now["uptime"] < last["uptime"]:
            raise RuntimeError("Unexpected reboot")
        if now["pollMax"] > 30 or now["dispatchMax"] > 100:
            raise RuntimeError("Input latency exceeded")
        if now["review"] > first["review"] or now["retained"]:
            raise RuntimeError("Review or retained files need investigation")
        if now["failed"] > first["failed"] and now["stage"] in ("association","transport") and now["pending"]:
            offline = True
        if (armed is None and offline and now["ble"] == 4 and now["fix"] and
                now["recorded"] >= last["recorded"] and now["recorded"] >= first["recorded"]+5):
            armed = now["clean"]
            offset = len(port.delivered)
        if (armed is not None and now["clean"] > armed and now["known"] and
                not now["pending"] and now["cleanNet"] == network and now["uploaded"] > first["uploaded"]):
            group = [r for r in port.delivered[offset:] if int(r["cycle"]) == now["clean"]
                     and int(r["net"]) == network and r["trace"].startswith(now["boot"]+"-")]
            if group:
                proofs = [check_delivery(client, r) for r in group]
                if sum(p["rows"] for p in proofs) > 0:
                    proved.append({"cycle":now["clean"], "files":proofs})
                    print("Verified automatic cycle",now["clean"],"files",len(group),flush=True)
                    if len(proved) >= cycles:
                        return {"first":first, "last":now, "proofs":proved}
                    first = now
                    armed = None
                    offline = True
        last = now
    raise TimeoutError("Insufficient fresh recording, outage or verified delivery evidence")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--api", required=True, help="API base including any /api prefix, no credentials")
    parser.add_argument("--port")
    parser.add_argument("--preflight", action="store_true")
    parser.add_argument("--outage", action="store_true", help="require observed transport/association failure with backlog first")
    parser.add_argument("--network", choices=("home","phone"), default="home")
    parser.add_argument("--cycles", type=int, default=2)
    parser.add_argument("--seconds", type=int, default=900)
    args = parser.parse_args()
    if not args.preflight and not args.port:
        parser.error("Provide --port or --preflight")
    url = httpx.URL(args.api)
    if (url.scheme not in ("http","https") or not url.host or url.userinfo or url.query or url.fragment or
            args.cycles < 1 or args.seconds < 1):
        parser.error("Invalid base URL or duration")
    auth = None
    if os.getenv("TRACKER_CHECK_USER"):
        if url.scheme != "https":
            parser.error("Use HTTPS for authentication")
        auth = (os.environ["TRACKER_CHECK_USER"],os.environ["TRACKER_CHECK_PASS"])
    out = ROOT/"qualification"/time.strftime("car-%Y%m%d-%H%M%S")
    out.mkdir(parents=True, exist_ok=False)
    report = {"result":"INCOMPLETE","firmware":VERSION,"network":args.network,
              "outageRequired":args.outage,"cyclesRequired":args.cycles}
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
                                                     args.seconds,args.cycles,log,args.outage)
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
