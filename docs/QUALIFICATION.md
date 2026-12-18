# Tracker V2 · 3.0-rc4 qualification

> **Active branch** · `feature/lock-resilient-uploader` · [Car deployment and acceptance](CAR_DEPLOY.md). Stay on this branch for rc4. This overrides the historical branch creation and hardware test workflow below. Keep the prior session branches and main untouched. Verify the existing file-v1 API first. RC4 needs no service change. Use the non-destructive car monitor for the field unit.


Read [Trace a failure](TRACING.md) before a field run. The runner keeps private ELF symbols in its ignored output directory. Never upload that directory publicly. Install Node 20+ for the optional viewer trace checks.

Continue on `feature/lock-resilient-uploader`. Keep it unmerged until the physical checks below have evidence. Record the commit, board revision, RadiaCode model, build configuration without secrets, test counts and any skipped checks. Host success alone cannot approve a field recorder.

## RC4 display and input

V2 uses HSPI at 16 MHz on the existing pins. The loop composes into a free packed frame. A separate task sends changed regions in eight-row bands and retains the last completed image for comparison. Three fixed images and a transfer buffer cost about 22 KB. Inspect minimum heap and largest allocation during TLS uploads. V1.2 keeps software SPI and is outside V2 qualification.

A synthetic press tests queue dispatch through the last blocking SPI write. The runner waits up to five seconds to classify a missing dispatch or display completion. A late frame still fails the 100 ms limit. Require one completed transfer on the correct screen per tap, no lost events, poll at most 30 ms including startup and dispatch at most 100 ms. Check the physical panel separately. SPI completion cannot verify visible pixels or switch contacts.

## File protocol

The V2 hashes each sealed CSV and sends newline-aligned chunks with file identity, byte offset and chunk digest. Home LAN can use 16 KiB when heap permits. Other transfers use 8 KiB. A non-mutating probe on larger files retrieves a committed offset, even after a reboot. The server re-reads the entire archive before issuing X-File-Receipt. Both receipts and the file-v1 protocol header are required for final deletion. The index remains day plus timestamp for compatibility. Conflicting measurements stay recoverable as exact input bytes and zero-based conflictRows in the archive. They do not overwrite the map. The storage screen shows the review count since boot. For malformed or rejected files the tracker keeps a bounded eight-entry retry delay table in RAM and continues later files. A successful transfer cannot fix a damaged CSV.

MongoDB stores additional raw GPS data in the configured samples collection name plus `_archive`. Include it in access controls, capacity planning and full database backups. There is no automatic expiry. Explicit session purge includes its archive. A digest is a lookup identifier, not an access control mechanism. Restrict external access through the existing authenticated proxy. Writes across collections are replayable, not one MongoDB transaction. A failed call may leave rows or partial archives until retry. Upload history counts requests, including replays.

## Run the repeatable checks

From the repository root, use Python 3.11 or newer in a virtual environment, Git, and a native C++ compiler on PATH. PlatformIO needs network access on a cold cache. Close any serial monitor before a connected run.

```sh
python -m pip install -r scripts/requirements-qualify.txt
python scripts/qualify.py --trials 100000
```

This runs 238 native checks across 17 suites, including the production transfer loop with simulated short reads, dropped responses, retries and malformed tails. It simulates 10,000 press sequences. A separate 3,600-row hour of synthetic observations stops on POST 19 and resumes. FastAPI receives the resulting blocks through TestClient with a duplicate delivery and an in-memory MongoDB substitute. Twenty-three API checks include the existing smoke scripts in isolation. Fourteen serial and download checks include 1,000 injected taps on a simulated target. Finally it builds the Heltec V2 firmware. A missing `src/secrets.h` triggers an isolated build using unreachable test endpoints.

Each run writes `qualification/<timestamp>/summary.json`. Capture console output separately for compiler and assertion details. A nonzero exit or missing summary is a failed or incomplete run. `HOST ONLY` leaves hardware unqualified. Never share secrets, raw coordinates or unredacted dumps.

## Before updating a field unit

1. Keep the old device powered outside known Wi-Fi coverage. Export its files with `python scripts/download_sessions.py --port COM3 --no-wipe`. Check the export against the device listing, file sizes and final rows. Keep an independent copy. Stop if any file is missing or truncated. Avoid erasing flash, formatting LittleFS or changing partitions.
2. Verify the existing file-v1 service with the runbook preflight. Confirm both LAN and hotspot routes point to the same dataset. A retry may resume on a different route. Verify the proxy forwards `X-Tracker-SHA256` and returns `X-Tracker-Receipt` unchanged. Require a 200 and matching body digest for each POST. An older API may ingest rows while leaving the tracker waiting for a receipt. Older firmware can still use the legacy API behavior.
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
| `uploaded`, `failed`, `pending`, `samples` | Compare confirmed removals, failures, queued files and active observations. A reboot queries the server checkpoint and may replay the final chunk. Check distinct server records, not POST counts. |
| `pollMax`, `dispatchMax`, `lost`, `sampleDrops`, `diskDrops`, `recovery` | Investigate input gaps above 30 ms or dispatch above 100 ms, any drops or a storage recovery state. These are firmware counters. Synthetic taps bypass the GPIO and cannot measure screen paint latency. |

## Required field evidence

- Test home alone, phone alone, both available, then neither. With BLE and GNSS recording, cut the phone link after several verified chunks. Restore it, then repeat with home only. Verify automatic retry without a manual sync. An intentional outage may fail the clean-sync gate. Preserve that trace and run a separate clean trial.
- Repeat with a controlled proxy dropping a response after the server commits. Reboot the bench unit halfway through a transfer. Compare exact timestamp, device, event and measurement values against the backup. Require no silent loss, no duplicate observations and no deletion before all receipts. Test conflicting timestamps and malformed files separately.
- Check physical taps, long holds and picker scrolling during BLE discovery, GPS recovery, full backlog upload and storage pressure. Film the button and panel together. Check at least 100 taps for misses and duplicates and measure visible response. Compare button timing with the diagnostic maxima.
- Test USB connected and battery operation, low voltage and recovery, cold startup without time, day rollover, nearly full storage and repeated resets on a spare unit. Verify export remains available. Run an overnight recording with independent sample counts, heap observations and reset logs.
- Stop release on any unexplained reboot, row discrepancy, lost press or persistent backlog after connectivity returns. Preserve failing logs and a minimal reproduction on this branch. Retest after every fix.
