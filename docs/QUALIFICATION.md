# Tracker V2 · 3.0-rc2 qualification

Read [Trace a failure](TRACING.md) before a field run. The runner keeps private ELF symbols in its ignored output directory. Never upload that directory publicly. Install Node 20+ for the optional viewer trace checks.

Continue on `copilot/session-20261217-1332`. Keep it unmerged until the physical checks below have evidence. Record the commit, board revision, RadiaCode model, build configuration without secrets, test counts and any skipped checks. Host success alone cannot approve a field recorder.

## Run the repeatable checks

From the repository root, use Python 3.11 or newer in a virtual environment, Git, and a native C++ compiler on PATH. PlatformIO needs network access on a cold cache. Close any serial monitor before a connected run.

```sh
python -m pip install -r scripts/requirements-qualify.txt
python scripts/qualify.py --trials 100000
```

This runs 231 native checks across 16 suites, including the production transfer loop with simulated short reads, dropped responses, retries and malformed tails. It simulates 10,000 press sequences. A separate 3,600-row hour of synthetic observations stops on POST 19 and resumes. FastAPI receives the resulting blocks through TestClient with a duplicate delivery and an in-memory MongoDB substitute. Twelve API checks include the existing smoke scripts in isolation. Six serial and download checks include 1,000 injected taps on a simulated target. Finally it builds the Heltec V2 firmware. A missing `src/secrets.h` triggers an isolated build using unreachable test endpoints.

Each run writes `qualification/<timestamp>/summary.json`. Capture console output separately for compiler and assertion details. A nonzero exit or missing summary is a failed or incomplete run. `HOST ONLY` leaves hardware unqualified. Never share secrets, raw coordinates or unredacted dumps.

## Before updating a field unit

1. Keep the old device powered outside known Wi-Fi coverage. Export its files with `python scripts/download_sessions.py --port COM3 --no-wipe`. Check the export against the device listing, file sizes and final rows. Keep an independent copy. Stop if any file is missing or truncated. Avoid erasing flash, formatting LittleFS or changing partitions.
2. Deploy this branch's ingest API first to a staging service. Confirm both LAN and hotspot routes point to the same dataset. A retry may resume on a different route. Verify the proxy forwards `X-Tracker-SHA256` and returns `X-Tracker-Receipt` unchanged. Require a 200 and matching body digest for each POST. An older API may ingest rows while leaving the tracker waiting for a receipt. Older firmware can still use the legacy API behavior.
3. Copy `src/secrets.h.example` to the ignored `src/secrets.h` only if absent. Configure each SSID with its own reachable URL. Use a 2.4 GHz hotspot and HTTPS for remote uploads. Check authentication, DNS, certificate chain and time via GNSS or SNTP. Default roots are ISRG X1/X2. Override `TRACKER_TRUST_ROOTS` for another issuer. Plain HTTP on the home profile exposes location data and allows forged receipts. Prefer HTTPS there too.
4. Use a backed-up V2 bench unit. A blank or damaged filesystem needs separate commissioning or recovery. The recorder should never format it automatically. Select the correct named port. To install this build explicitly, add `--flash` to the first connected command below. Without that option the target must already run the matching firmware version. Verify the actual build separately because version strings can be reused.

```sh
python scripts/qualify.py --port COM3 --trials 100000 --taps 1000 --seconds 300
python scripts/qualify.py --port COM3 --trials 100000 --taps 1000 --seconds 300 --sync
```

Linux example port is `/dev/ttyACM0`. For a non-flashing run `--port auto` requires exactly one matching Espressif port. Normal background recording and uploads continue. Prepare a backlog outside coverage and restore coverage for the sync test. Exit the picker and leave the button alone during automated navigation. `--sync` requests real delivery and normal deletion of verified files. A clean run requires a new confirmed file, no increase in failures and zero reported pending files. Newly recorded active rows may remain. Independently compare the exported records to server rows. The pending counter is a cycle snapshot, not a disk inventory.

The optional `--legacy-device-suite` runs the older connected script after the above checks. Reserve it for an expendable lab setup because it changes pairing, clears logs, triggers uploads and reboots. Check its full console results. Never run standalone API smoke scripts against a production database.

## Interpret a stopped transfer

Read `diagnostics.jsonl` alongside serial `WIFISTAT`, `DIAG` and server access logs. Preserve the timeline before rebooting. The runner saves snapshots, selected trace lines and a final journal dump. Keep a separate serial capture for a full transcript.

| Evidence | Interpretation and next check |
|---|---|
| `mv`, `gate`, `stage=battery` | The voltage latch opens at 3.60 V and closes at 3.45 V. Elapsed charging time does not prove the voltage under radio load. Measure at the pack and compare the ADC. |
| `net`, `reason`, `stage=association` | Identify the profile and last disconnect reason. Check hotspot sleep, band and credentials. A reason can be from a previous disconnect. |
| `clock`, `transport`, negative `http` | Check time, trust chain, DNS and reachability. A connected SSID alone says nothing about the server. |
| `ack`, `total`, `http`, `stage` | Progress counts verified file bytes. A 200 with `receipt` points to the wrong API or a missing or mismatched header. 401/403 suggests auth, 409 conflicting data, 422 invalid rows, 429/5xx service trouble. Preserve failed files. |
| `uploaded`, `failed`, `pending`, `samples` | Compare confirmed removals, failures, queued files and active observations. A reboot loses the RAM resume offset and may replay the file. Check distinct server records, not POST counts. |
| `pollMax`, `dispatchMax`, `lost`, `sampleDrops`, `diskDrops`, `recovery` | Investigate input gaps above 30 ms or dispatch above 100 ms, any drops or a storage recovery state. These are firmware counters. Synthetic taps bypass the GPIO and cannot measure screen paint latency. |

## Required field evidence

- Test home alone, phone alone, both available, then neither. With BLE and GNSS recording, cut the phone link after several verified chunks. Restore it, then repeat with home only. Verify automatic retry without a manual sync. An intentional outage may fail the clean-sync gate. Preserve that trace and run a separate clean trial.
- Repeat with a controlled proxy dropping a response after the server commits. Reboot the bench unit halfway through a transfer. Compare exact timestamp, device, event and measurement values against the backup. Require no silent loss, no duplicate observations and no deletion before all receipts. Test conflicting timestamps and malformed files separately.
- Check physical taps, long holds and picker scrolling during BLE discovery, GPS recovery, full backlog upload and storage pressure. Film the button and panel together. Check at least 100 taps for misses and duplicates and measure visible response. Compare button timing with the diagnostic maxima.
- Test USB connected and battery operation, low voltage and recovery, cold startup without time, day rollover, nearly full storage and repeated resets on a spare unit. Verify export remains available. Run an overnight recording with independent sample counts, heap observations and reset logs.
- Stop release on any unexplained reboot, row discrepancy, lost press or persistent backlog after connectivity returns. Preserve failing logs and a minimal reproduction on this branch. Retest after every fix.
