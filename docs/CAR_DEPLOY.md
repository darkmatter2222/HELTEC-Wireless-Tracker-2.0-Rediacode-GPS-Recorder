# Deploy and verify the car tracker · 3.0-rc4

Use only `feature/lock-resilient-uploader`. This branch contains the earlier two session branches, the lock fix and this release candidate. Keep main and the previous branches unchanged. This runbook supersedes historical deployment, session-branch and device test instructions for this deployment. Do not start a new branch, modify production data by hand or commit local evidence.

## Acceptance criteria

The tracker must record fresh outdoor measurements while connected to the RadiaCode, independently select home Wi-Fi, clear a real backlog without pressing a button, and retain the ability to record during an outage. A successful build, idle board, empty listing, manual SYNC, server ping or a successful USB download is insufficient. Report an unobserved condition as PENDING. Do not invent observations or write synthetic rows to production.

## 1. Prepare the existing Windows machine

- Use PowerShell in the existing repository. Verify origin is darkmatter2222/HELTEC-Wireless-Tracker-2.0-Rediacode-GPS-Recorder and HEAD matches the release commit supplied by Ryan. Fetch and use a separate detached worktree at that commit if the working tree has diverged or contains edits. Never discard edits, clean, stash, reset or overwrite credentials. Copy the ignored local `src/secrets.h` and `api/vega-tracker-ingest/.env` into that worktree only if missing. Confirm both remain ignored. Never print their values. Do not use placeholder secrets.
- Verify the board is a Heltec Wireless Tracker V2 and its named USB port is correct. Close other monitors. COM3 is an example, not proof of identity. Keep stable USB power. Confirm the partition layout matches the existing V2. Do not change partitions, erase flash, write a filesystem image or change pairing.
- Record the current firmware, reset reason, DIAG, LOG, WIFISTAT, STATFS and LS privately at 115200 baud with RTS and DTR low. Avoid reboots. Before flashing, keep the old tracker outside saved Wi-Fi coverage or use a controlled offline window. Pause new sample input without unpairing if necessary. Take two consistent listings around a byte-verified export. If any file is partial or the inventory cannot be verified, stop before flashing and preserve it. If the tracker is empty, confirm with repeated listings, DIAG and storage health.
- Use a private, timestamped backup directory outside Git. Save the old firmware binary and existing API configuration, deployment files and image ID. Confirm a current, readable full MongoDB backup and free space for an additional copy of incoming CSV data. Do not restore or purge anything. Never include raw coordinates, credentials, firmware images, ELF symbols or database dumps in chat.

```powershell
$Port = 'COM3'  # replace with verified port
$Backup = Join-Path $HOME ("tracker-backup-" + (Get-Date -Format yyyyMMdd-HHmmss))
py -3 -m venv .venv
$Py = '.\.venv\Scripts\python.exe'
& $Py -m pip install -r scripts/requirements-qualify.txt
& $Py scripts/download_sessions.py --port $Port --list
& $Py scripts/download_sessions.py --port $Port --no-wipe --out $Backup
& $Py scripts/download_sessions.py --port $Port --list
& $Py scripts/qualify.py --trials 100000
```

Use Python 3.11 or 3.12, Node 20+ and a working native GCC toolchain on PATH. Check each native exit code before continuing. The qualification command runs isolated API tests. Do not point standalone smoke, merge, repair, purge, recompute, wipe or disruptive legacy tests at the user's live system. The separate historical device suite deliberately reboots and changes pairing. Reserve it for an expendable bench setup.

## 2. Verify the existing service before the board

- RC4 uses the same file-v1 API as RC3. Leave the running service and database unchanged. Inspect the previous local evidence for the unexplained RC3 failed count. Match the boot, cycle, association or HTTP trace and removal result. Report an unknown cause as inconclusive.
- Confirm previously exposed credentials were rotated without printing secrets. Inspect proxy controls privately. A public health response alone cannot establish access to ingest, archives or administrative routes. Flag missing protection and hold remote testing if unsafe. Do not modify network access or credentials during qualification.
- Set `$Lan` to the configured home INGEST_URL with only the trailing `/ingest/csv` removed. Keep the path prefix if present. Set `$Remote` similarly from INGEST_URL2 if enabled. Inspect configuration locally without echoing credentials. Both routes must reach the same MongoDB. Confirm home is a reachable 2.4 GHz network and its profile is enabled. Use TLS on the hotspot and prefer TLS on LAN. Plain HTTP trusts the local network and cannot prevent forged receipts.
- Run the health and cursor probe from a machine with route access. For an authenticated HTTPS endpoint set `TRACKER_CHECK_USER` and `TRACKER_CHECK_PASS` in the test process only. Remove them before a plain HTTP check. Never send basic auth over HTTP. The probe writes no sample rows. Compare returned source to the first 16 hex digits of the deployed Python file's SHA-256. The proxy must pass all X-Tracker-*, X-File-* and X-Request-ID headers, allow the POST route and forward GET /delivery/<digest>.

```powershell
& $Py scripts/car_check.py --api $Lan --preflight
# Only if the remote profile is configured, with its own HTTPS auth
& $Py scripts/car_check.py --api $Remote --preflight
```

Stop before flashing on a failed required route, wrong server, wrong build, incompatible database, missing field backup or failed host check. Preserve the evidence and report the blocker.

## 3. Flash once and verify responsiveness

```powershell
& $Py scripts/qualify.py --port $Port --flash --trials 100000 --taps 1000 --seconds 300
```

This builds an image with local credentials, flashes the V2 application and checks the running ELF prefix. Require `symbols_match_device=true`, `journal_dump=true`, no reset during testing, no input or sample drops, no journal loss, poll gap at most 30 ms and both dispatch and completed display update at most 100 ms. Inspect timing.completed, late, p50, p95, p99 and p100. Verify 1,000 completed taps, no late frames and a responsive physical button. Check orientation, offsets, color, edge pixels, stale text and flicker on all screens. Avoid destructive long holds. The expected upload-tool reset happens before monitoring. Do not press buttons during automated tests. A failure after flashing does not authorize another flash. Collect evidence before retrying. If a port re-enumerates, identify the same board before reconnecting. Test physical presses separately during uploads. Synthetic taps cannot prove switch mechanics.

## 4. Prove unattended operation

Keep the detector connected with a real outdoor GPS fix and the tracker powered. The following monitor sends only DIAG and LOG. Never press Sync or issue SYNC during these runs. The monitoring laptop needs uninterrupted access to the API, independently of the tracker's network. Use private evidence under qualification/car-*/. Check local backups against GET /delivery/<sha256> for files that were sealed and unchanged before upload. An active day file can legitimately gain rows. Compare its original row data with the archived prefix privately if necessary.

```powershell
& $Py scripts/car_check.py --port $Port --api $Lan --network home --cycles 2 --seconds 900
& $Py scripts/car_check.py --port $Port --api $Lan --network home --outage --cycles 2 --seconds 1800
```

- First test two fresh, independent automatic home cycles. Next, for the outage run, arrange an interval out of range of both saved networks with the laptop still able to reach the API. Wait until the tracker logs association or transport failure with pending files. Bring it back into home coverage while the monitor is still running. Do not disable household networking. If physical movement is required, ask Ryan for that single step. A stationary clean run alone is not outage proof.
- If configured, repeat with only phone coverage using `--network phone` and the appropriate reachable API base. For a large backlog, interrupt only the test hotspot after several chunks, then allow home coverage. Check RESUME at a confirmed offset and matching final hash. A missed response can legitimately replay the final chunk. Perform controlled power interruption testing only with verified backups and a spare bench unit.
- Check manual button response during upload, BLE reconnect and an overnight powered run. Investigate every unexplained reset, including the earlier reconnect failure. A passing retry does not close a reset investigation. Verify the car USB supply actually stays powered long enough after parking. A powerless board cannot upload. Keep voltage protection enabled.
- Review `summary.json`, `trace.jsonl`, `observations.jsonl`, API file_verified entries and final device inventory. A zero pending snapshot excludes an open day file. Check for fresh recording after the last successful transfer. Count actual distinct hash proofs, report measured speed and arrival-to-drain time. If a review flag appears, preserve it for investigation. Do not repair the database manually. Leave the device recording where safe.

## 5. Prove phone recovery and sustained delivery

Use a monitoring host with uninterrupted API access. Keep the tracker on the intended profile for each test. Start each monitor outside an active transfer to avoid an ambiguous first delivery. For the handoff start with a backed-up real multi-chunk file, only the phone in reach and the host independently connected. Start monitoring before the first chunk. Interrupt only the test hotspot after the first non-final ACK and enter home coverage. The script checks boot, hash, offsets, networks, bytes and server proof. It sends no control commands. A file that fits one chunk cannot demonstrate resume.

```powershell
& $Py scripts/car_check.py --port $Port --api $Remote --network phone --cycles 2 --seconds 1800
& $Py scripts/car_check.py --port $Port --api $Lan --network home --handoff --cycles 2 --seconds 2700
& $Py scripts/car_check.py --port $Port --api $Lan --network home --min-seconds 28800 --seconds 30600 --cycles 8
```

The final command requires a fresh clean cycle after eight hours. Keep the host awake, GPS locked and detector connected. Review every captured delivery, failure delta, latency peak, journal, voltage gate and heap trend. Preserve evidence on any failure. A timing failure remains a failed run even if uploads succeeded. If movement or a real backlog is unavailable, record PENDING. Keep the unit on the bench until outstanding gates pass.

## 6. Return evidence

Report exact commit, board, firmware, ELF prefix, API build, backup result, tests passed/failed/skipped, actual transfers by network, file bytes, proof counts, observed outage and resume offsets, queue state, log losses, battery readings and unexpected resets. Use PASS, FAIL or PENDING for each condition. Give the private report directory and the first failing stage with trace ID. Do not publish credentials or raw logs. Do not merge or push. Leave the branch unchanged.
