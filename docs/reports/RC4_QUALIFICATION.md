# Heltec Wireless Tracker V2 — Firmware 3.0-rc4 Qualification Report

- **Date**: 2026-12-17 (local)
- **Branch**: `feature/lock-resilient-uploader`
- **Commit**: `16583e944bcdf5da56bef926351f737bbf54dca2` (HEAD == origin, tree clean)
- **Firmware under test**: 3.0-rc4 — "RC4 buffered V2 hardware SPI, measured input latency and verified phone-to-home recovery"
- **Baseline compared**: 3.0-rc3 (report: `qualification/final-20261217/REPORT.md`, PARTIAL PASS)
- **Verdict**: **NO-GO for in-car deployment this session** — see Status Summary below.

## Status Summary

| Phase | Scope | Result |
|-------|-------|--------|
| 1 | Repo/branch sync + doc review | PASS |
| 2 | Device identity capture + non-destructive backup | PASS |
| 3 | Host qualification gate (native + API + viewer + build) | PASS (host only; device not yet flashed at gate time) |
| 4 | API preflight (LAN + remote, file-v1 0.10.0) + archive verification | PASS (one security drift flagged) |
| 5 | Single flash of 3.0-rc4 + 300 s observation + 1000 automated taps | **FAIL (device gate)** — flash SUCCESS, device healthy on rc4; harness DIAG timeout at tap 9 + real `pollMax=49 > 30 ms` |
| 6 | Display/input timing gates (automated) + physical inspection | AUTOMATED: see Phase 5/6; PHYSICAL INSPECTION: PENDING |
| 7 | Moving-vehicle upload cycles (home + outage + phone) | PENDING — field conditions unavailable |
| 8 | Interrupted hotspot recovery / handoff | PENDING — field conditions unavailable |
| 9 | Extended soak (>= 8 h) | PENDING — field conditions unavailable |

**No vehicle-deployment approval is granted.** Phases 6 (physical), 7, 8 and 9 are
hardware/field-bound and were not executable today; they remain mandatory before
any car release, per the RC4 runbook and acceptance criteria.

---

## Phase 1 — Repository and document review — PASS

- Active branch `feature/lock-resilient-uploader` at `16583e94`; HEAD identical to
  `origin/feature/lock-resilient-uploader`; working tree clean before any change.
- No new branch created, no merge, no destructive git operation.
- `AGENTS.md`, `docs/CAR_DEPLOY.md` and the RC3 qualification report reviewed;
  RC4 source deltas against the RC3 baseline reviewed (buffered hardware-SPI
  display path, measured input-latency instrumentation, verified delivery
  receipts).
- `.gitignore` confirmed to cover `/qualification/`, `data/`, `*.bin`, `*.elf`,
  `.venv/`, `src/secrets.h` — all raw evidence stays local by construction.

## Phase 2 — Device identity and data backup — PASS

Captured via a raw serial capture script (not `qualify.py::diagnostic()`, which
enforces the RC4 version gate and would have rejected the RC3 device).
Evidence: `qualification/rc4-phase2-20261217-192820/` (private, not committed).

Pre-flash device state (3.0-rc3 baseline):

| Field | Value |
|-------|-------|
| Firmware | 3.0-rc3 |
| Boot id | `8f643e4d` |
| ELF sha256 prefix | `f09a9ab1d6b7da6b` (rollback ELF retained locally) |
| BLE / GPS / recording | rcState=4 (Ready), fix=1, rec=1 |
| Battery | 3.90 V, gate open, not charging |
| Uploader | uploaded=38, failed=0, last cycle `stage=verified ack=200` |
| Input/display | screen=0, input=1, events=0, lost=0 |
| Latency (RC3 baseline) | pollMax=64 ms; dispatchMax=0 (no dispatch cycle had run yet this boot) |
| Loss counters | sampleDrops=2, diskDrops=0 |
| Session | recorded=1228 samples this boot; dose 54.29 uSv cumulative |

Backup (non-destructive, `--no-wipe`):

- `download_sessions.py --port COM3 --no-wipe --out C:\Users\ryans\tracker-backup-20261217-192923`
- Retrieved session `2026-12-17.csv`: 4752 bytes, 50 sample rows, 12-column rc3
  schema, real GPS coordinates and real RadiaCode dose rates, GPS event rows
  present. File left on device afterwards. Raw coordinates exist only in this
  gitignored backup and are excluded from this report.
- Independent server-side archive check: `GET /delivery/<RC3 digest>` returned
  HTTP 200 with `x-tracker-rows=1`, `x-tracker-review=0` — the archived RC3
  session is retrievable from the file-v1 API.
- Verification notes: `qualification/rc4-phase2-20261217-192820/backup_verification.txt` (private).

## Phase 3 — Host qualification gate — PASS (HOST ONLY)

Command: `python scripts/qualify.py --trials 1000000` (no `--port`; host-only mode).
Evidence: `qualification/20261217-192650/` (private); console log kept locally.

| Check | Result |
|-------|--------|
| Native suites | 17 suites, **238 cases: 238 succeeded** (incl. `test_delivery_native` 1,000,000 trials / 14 cases) |
| API checks | 23 passed |
| Viewer trace tests | PASS |
| V2 build | SUCCESS — RAM ~23.4 %, Flash ~60.6 % |
| Fixture sha256 | `0f99e6c34cdea8a6607cc6b502f54a5f53ddb0f2de6b1801ee61eb93de827940` |
| Built ELF sha256 | `780e64e7682dc9a9eff5e6774c0c67951b19f2a3930a765bd95aac238b2a3b6c` |
| Checkout | `16583e94...`, modified=false |

No assertion was weakened to obtain this result.

## Phase 4 — API preflight and archive verification — PASS (drift flagged)

The existing RC3-era **file-v1 API (0.10.0)** was used as-is; **no redeploy**.

- **LAN preflight**: `scripts/car_check.py --api http://192.168.86.48:8030/api --preflight`
  → PASS. Evidence: `qualification/car-20261217-192703/` (private).
- **Remote preflight**: executed server-side over SSH with `curl -H 'Host:
  susmannet.duckdns.org' https://localhost/...` (the dev machine has no hairpin
  NAT, so the DuckDNS path cannot be probed from the LAN).
  - `GET /api/health` → 200, `file-v1` protocol, mongo reachable, API 0.10.0,
    source id `aa59d8fd053f2b54`.
  - Ingest probe → HTTP 200 with `x-tracker-protocol: file-v1`, `x-tracker-next: 0`.
- **Archive route**: `/delivery/<digest>` verified with the real RC3 digest —
  HTTP 200, `content-type: text/csv`, rows=1, review=0.
- **Security drift (flagged, not fixed)**: the public ingress currently serves
  `/api/health` and the ingest probe **without** HTTP Basic auth
  (`noauth=200`). This is a drift from the documented auth posture in AGENTS.md.
  It contains no credentials exposure in itself, but the intended two-layer auth
  is not being enforced on the public path. **Fix requires explicit user
  approval; no change was made.**

## Phase 5 — Single flash of 3.0-rc4 — FAIL (device gate)

Approved by the user after the Phase 3 gate passed, with the RC3 ELF retained
for rollback. Single run, no re-flash on failure:

```
python scripts/qualify.py --port COM3 --flash --trials 100000 --taps 1000 --seconds 300
```

The runner re-runs the native gate, builds, flashes once, then verifies the
device DIAG gate (`display=1`, input accounting, zero loss counters, journal
completeness), exercises 1000 automated `UITAP` inputs, and observes for 300 s.

### Phase 5 result: FAIL (device gate) — flash SUCCESS, device healthy on rc4

Run exit code 1. The flash itself succeeded and the device is running 3.0-rc4 and
healthy; the runner's **device gate** failed at tap 9. Root cause established by
read-only analysis of the run evidence — **no COM3 re-touch, no re-flash**.

**What failed.** `diagnostic()` in `scripts/qualify.py` requires a reply line
starting with `[DIAG] ` (qualify.py:79). At tap 9 the device emitted the `[INPUT]`
and `[DIAG]` lines in the same serial flush window; the harness captured them
**merged into one line** — `[INPUT] ... at=ui.cp[DIAG] fw=3.0-rc4 ...` in
`trace.jsonl`. The `[DIAG] ` prefix check therefore failed and the 4 s DIAG timeout
(qualify.py:111) fired, ending the tap sequence at `timing.completed=8`.

**Device-side evidence that tap 9 actually completed.** The merged line carries the
full tap-9 DIAG payload — `events=9 painted=9 screen=1 paintScreen=1` — plus the
device-side timing `paintMs=27 waitUs=10497 spiUs=10456`. Snapshots 0-8 in
`diagnostics.jsonl` show baseline + taps 1-8 clean (`events=0..8`, `painted=events`),
boot id `33d170a6` stable across all 10 snapshots, uptime monotonic
10434 -> 10789 ms. No crash, no reboot, no hang during the tap sequence.

**Identity match.** `fw=3.0-rc4`, `boot=33d170a6`, `elf=780e64e7682dc9a9` ==
`built_elf_sha256` prefix `780e64e7...`; checkout `16583e94`, `modified=false`;
esptool hash-verified, "Hard resetting via RTS pin...".

**Device health — rc4 loss counters all ZERO.** `lost=0 sampleDrops=0 diskDrops=0
recovery=0 logLost=0 clipped=0 journal=1`. `failed=0` == `assocFail+fileFail+removeFail`.
(The `sampleDrops=2` figure in Phase 2 belongs to the **rc3** device before this
flash, not to rc4.)

**Post-flash delivery verified on-device.** The rc3 pending file
`2026-12-17.7182.up.csv` (5871 B) uploaded with `stage=verified ack=5871 total=5871
http=200 uploaded=1 pending=0` — the file-v1 ack path worked immediately after the
flash.

**Idle states are legitimate, not defects.** `fix=0` (indoors, no GPS fix) and
`ble=1` (Scanning per the `radiacode.h` enum Idle=0..Disconnected=5).

**The gate would still fail on a clean parse.** `timing_ok()` (qualify.py:114-116,
enforced at :176) requires `pollMax <= 30 ms`. The measured `pollMax=49 ms`
(bootPoll=42, runPoll=49) exceeds it. A re-run with correct line parsing would
therefore still FAIL `timing_ok` on pollMax — the harness artifact is **not** what
makes the device gate fail. This is the same class of finding as the unresolved RC3
latency concern, now narrowed to the poll-scheduling path.

**Harness limitation recorded, not fixed** (out of scope per instructions): the
runner polls DIAG every 25 ms against a ~35 ms tap cadence, so `[INPUT]`/`[DIAG]`
interleaving is near-certain over 1000 taps. This is a `qualify.py` robustness
finding for a future harness pass, not an rc4 defect.

**Disposition.** No re-flash and no re-measurement were performed: the single
approved flash is consumed, and a clean re-measurement cannot produce a PASS because
`pollMax` would still exceed the gate. **NO-GO stands.**

## Phase 6 — Display and input timing

### Automated gates (from the Phase 5 run)

Source: `qualification/20261217-193104/diagnostics.jsonl` (10 device DIAG
snapshots) + `summary.json`. The harness parsed **8 completed taps**; tap 9's
device-side values were recovered from the merged serial line. Percentiles below are
over the 8 completed taps (tap 9 shown separately). Boot id `33d170a6` stable across
all snapshots; uptime monotonic; no crash/reboot.

**Percentiles (8 completed taps)**

| Metric | p50 | p95 | p99 | max |
|--------|-----|-----|-----|-----|
| paintMs | 17 | 19 | 19 | 19 |
| composeUs | 6424 | 7353 | 7353 | 7353 |
| waitUs | 16 | 348 | 348 | 348 |
| spiUs | 10518 | 11232 | 11232 | 11232 |
| pixels | 7904 | 8240 | 8240 | 8240 |

Tap 9 (device-side, from the merged line): `paintMs=27`, `composeUs=6358`,
`waitUs=10497` (input dispatch ~10.5 ms), `spiUs=10456`, `pixels=7504`.

**Screen sequence (correct):** 0 -> 1 -> 2 -> 3 -> 0 -> 1 -> 2 -> 3 -> 0 across
baseline + taps 1-8; zero wrong screens.

**Gate status (automated metrics)**

| Gate | Required | Measured | Status |
|------|----------|----------|--------|
| lost inputs | 0 | 0 | PASS |
| wrong screens | 0 | 0 (sequence above correct) | PASS |
| late frames | 0 | 0 | PASS |
| dispatchMax | <= 100 ms | 0 ms (harness); device waitUs <= 10.5 ms | PASS |
| pollMax | <= 30 ms | **49 ms** (bootPoll=42, runPoll=49) | **FAIL (+19 ms)** |
| paintMax | <= 100 ms | 27 ms (device max; completed-tap max 19) | PASS |
| display / input | 1 / 1 | 1 / 1 | PASS |
| 1000 taps, 0 lost, 0 wrong | 1000 | run ended at tap 9 (harness timeout) | INCONCLUSIVE |

**Notes**

- `spiUs` (~10.5-11.2 ms) is the dominant paint cost. The rc3 ~1 s bit-bang full
  redraw is eliminated; the whole paint is now 17-27 ms.
- bootPoll=42 vs runPoll=49: the poll-latency exceedance is present **from boot**,
  not only under tap load.
- RC3's pollMax grew with uptime (46 -> 64 ms over 1115 s). This 10 s window cannot
  characterize long-run growth; the Phase 9 soak would, and it is PENDING.

Acceptance gates (fixed, not weakened): `pollMax <= 30 ms`, `dispatchMax <= 100 ms`,
`paintMax <= 100 ms`, `display=1`, `input=1`, zero lost inputs, zero wrong screens.

### Physical inspection — PENDING

Physical display/button inspection could not be performed this session (no
operator interaction available). Required before car release:

1. Orientation, colors, inversion sanity; no rainbow edges, stale text or flicker.
2. All screens render correctly (STATS, GPS, STORAGE, DOSE) plus the picker.
3. Physical short-press and long-press during recording, Wi-Fi association and
   upload cycles (not just automated `UITAP`).

## Phase 7 — Moving-vehicle upload cycles — PENDING

Required conditions (none available today):

- Vehicle run with real GPS fixes and an attached RadiaCode producing real
  measurements; no fabricated data.
- `python scripts/car_check.py --api <BASE> --network home --cycles 2 --seconds 900`
- `python scripts/car_check.py --api <BASE> --outage --cycles 2 --seconds 1800`
- Phone-hotspot leg via the remote base URL.
- Uploads must be automatic; **SYNC must never be issued**; server-side archive
  verified independently after each leg.

## Phase 8 — Interrupted hotspot recovery — PENDING

Required conditions (none available today):

- `python scripts/car_check.py --api <BASE> --handoff --cycles 2 --seconds 2700`
- A controllable **test** hotspot only (never the user's production hotspot);
  interruption applied to the test AP while a transfer is in flight; recovery
  to home verified.

## Phase 9 — Extended soak — PENDING

Required conditions (none available today):

- `python scripts/car_check.py --api <BASE> --min-seconds 28800 --seconds 30600 --cycles 8`
  (>= 8 h continuous operation).
- Host PC kept awake for the whole window; every unexpected failure investigated;
  battery protection never bypassed.

---

## RC3 `failed=1` — RESOLVED

The single uploader failure recorded in the RC3 bench session was transient
store-lock contention: the next cycle self-healed with zero data loss. The
failure counter is per-boot; the fresh boot (`8f643e4d`) captured in Phase 2
shows `failed=0`. No code change was made for this; it is recorded as resolved.

## RC3 -> RC4 latency comparison

RC3 baseline (bench 2026-12-17, PARTIAL PASS):

- `pollMax` 59-64 ms — **exceeds** the 30 ms gate.
- `dispatchMax` 106-212 ms — **exceeds** the 100 ms gate.
- Root cause identified: software bit-bang SPI full redraw in `src/ui.cpp`.
  RC4 replaces this with a buffered hardware-SPI display path plus measured
  input-latency instrumentation.

RC4 measured values from the Phase 5 run:

| Metric | RC3 baseline | rc4 (this run) | Direction |
|--------|--------------|----------------|-----------|
| pollMax | 59-64 ms (boot 46; grew over 1115 s) | 49 ms (boot 42) | improved, still > 30 gate |
| dispatchMax | 106-212 ms (grew 0 -> 212) | 0 ms (harness); device waitUs <= 10.5 ms | fixed |
| UI redraw | ~1 s bit-bang full redraw (root cause) | paintMax 19-27 ms; spiUs ~10.5-11.2 ms | root cause eliminated |
| late frames | tap window too short vs ~1 s redraw | 0 late | fixed |
| loss counters | rc3 device: sampleDrops=2 | all zero | clean |

**Disposition.** The RC3 root cause — software bit-bang SPI full redraw in
`src/ui.cpp` — is **eliminated**: dispatch latency went from 106-212 ms to ~0-10.5 ms
and the ~1 s redraw to 17-27 ms, with `spiUs` (~10.5 ms) now the dominant paint cost.
The remaining exceedance is **poll-scheduling latency** (`pollMax=49 > 30 ms`),
present at boot (42 ms) and under tap load (49 ms) — a different failure mode from
RC3's redraw-driven dispatch stall.

The gate is fixed at 30 ms by the acceptance criteria, so rc4 cannot pass it as-is.
Any disposition (gate revision, a poll-path change, or a longer-window measurement)
requires user direction and is out of scope for this session. The 10 s window also
cannot rule out RC3-style long-run poll growth; the Phase 9 soak would characterize
that, and it is PENDING.

## Ingress auth drift

See Phase 4. The public ingress is currently serving the tracker API paths
without the expected Basic-auth challenge. Flagged for user decision; not
changed in this session.

## Data protection statement

- No LittleFS format, flash erase, partition change, log clear or pairing reset
  was performed.
- Session data was backed up without wiping; raw coordinates stay only in the
  gitignored backup directory.
- No MongoDB deletes; no destructive legacy device suites were run on the field
  tracker.
- No credentials appear in this report or in any committed artifact.

## Recommendation

**NO-GO for in-car deployment.**

The Phase 5 device gate FAILED. The flash itself succeeded and the device is healthy
on 3.0-rc4 (fw/boot/elf identity verified, zero loss counters, correct screens, 0
late frames, post-flash upload `ack=200` verified), but two independent facts block
approval:

1. **Harness artifact**: the runner's `[DIAG]` prefix check was defeated at tap 9 by
   a serial line-merge, so the 1000-tap run ended early (8 taps completed). Recorded
   as a `qualify.py` robustness finding, not fixed (out of scope).
2. **Real timing finding**: `pollMax=49 ms > 30 ms` gate (bootPoll=42, runPoll=49).
   Even a clean re-measurement would fail `timing_ok()` on this gate, so the NO-GO is
   robust and cannot be cleared by a re-flash.

The RC3 root cause (bit-bang SPI full redraw, dispatchMax 106-212 ms, ~1 s redraw) is
eliminated in rc4 (dispatchMax ~0-10.5 ms, paintMax 19-27 ms). The remaining
poll-scheduling exceedance is a different failure mode from RC3's and cannot be
dispositioned without user direction.

Phases 6-physical, 7, 8 and 9 remain PENDING and are mandatory acceptance criteria;
they require field conditions not available in this session. No vehicle-deployment
approval is granted until all required checks pass. Re-run the qualification with
field conditions available before any vehicle release.