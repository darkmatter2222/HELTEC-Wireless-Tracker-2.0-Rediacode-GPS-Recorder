# Copilot Session Branch Management

> **Active branch** · `feature/lock-resilient-uploader` · [Car deployment and acceptance](../docs/CAR_DEPLOY.md). Stay on this branch for rc4. This overrides the historical branch creation and hardware test workflow below. Keep the prior session branches and main untouched. Verify the existing file-v1 API first. RC4 needs no service change. Use the non-destructive car monitor for the field unit.


> **3.0-rc4 · hardware pending** · Use the car runbook above. Retain the RC3 baseline and keep all raw evidence private. Confirm display transfers, physical navigation, unattended home and phone delivery, interrupted transfer recovery and extended operation before any car release.

> **3.0-rc3 · bench qualification 2026-12-17: PARTIAL PASS** · Report: `qualification/final-20261217/REPORT.md` (force-added — `/qualification/` is gitignored; evidence dirs and console logs stay local). Phase 6 (movement + hotspot) and the remote DuckDNS preflight are PENDING; **do not deploy to the car** until the latency finding (pollMax 59-64 ms > 30 ms gate, dispatchMax 106-212 ms > 100 ms gate; root cause = software bit-bang SPI full redraw in `src/ui.cpp`) is dispositioned. [Trace a failure](../docs/TRACING.md) — Read the [V3 qualification and handoff](../docs/QUALIFICATION.md) before flashing. Back up sessions and deploy the receipt-capable API first. These instructions supersede older guidance about deleting after any 2xx, automatic storage cleanup and home-first retries. The input, BLE and recording workers use separate queues or tasks.


These instructions apply to every Copilot Chat conversation in this repo.
Read and follow them before doing any other work.

---

## Session Branch Rule

A **session** maps 1-to-1 with a Copilot Chat conversation.
Every session must have its own dedicated git branch.

### At the start of every session (first thing you do)

1. Run `git branch --show-current` to see the current branch.
2. If the current branch is **`main`** (or `master`), immediately create and
   switch to a session branch:
   ```
   git checkout -b copilot/session-YYYYMMDD-HHMMSS
   ```
   Use the actual current date-time (UTC preferred, local is fine).
   Example: `copilot/session-20260502-143000`
3. If you are already on a `copilot/session-*` branch, stay on it — this is
   a resumed session. Do not create a second branch.
4. Announce the branch name to the user so they know which branch is active.

### After every turn in which you made file changes

**First run the test gate** (see [AGENTS.md → Testing](../AGENTS.md#testing)),
**then** commit. A turn is not finished while a suite is red or ERRORED.

| # | Command | Expected |
|---|---------|----------|
| 1 | `pio test -e native` | `238 test cases: 238 succeeded` across 17 suites |
| 2 | `pio run -e heltec_tracker_v2` *(only if any `src/` file changed)* | `SUCCESS` (RAM ≈ 16.9 %, Flash ≈ 60.5 %) |
| 3 | `pio run -e heltec_tracker_v2 -t upload --upload-port COM3` | `Hard resetting via RTS pin...` |
| 4 | `python scripts\test_device.py --port COM3` | **0 failed** out of 51 records |
| 5 | `python scripts\test_api_ingest.py` + `python scripts\test_api_recompute.py` *(if `api/` changed)* | both exit 0 |
| 6 | `python scripts\render_screens.py` *(if a TFT layout changed)* | `Done — 6 PNG files in docs/screens/` |

Rules:
- A suite that ERRORED (build failure) counts as a failure, not a skip.
- Never lower an expected total to make a run pass; find out why a case vanished.
- Skips are only for states the hardware cannot be in right now (no GPS fix
  indoors, queue already drained) — never for a real defect.
- **Missing coverage is part of the work.** Any new or changed decision must be
  extracted into the matching header-only namespace in `src/` and asserted by a
  case in that suite (create the suite if none exists) in the *same* turn —
  recipe: [AGENTS.md → Adding a test](../AGENTS.md#adding-a-test).
- When a total changes, update the suite table here, in `AGENTS.md`, and in the
  `Testing` section of `README.md` in the same commit.

Then run:

```powershell
git add -A
git commit -m "<type>: <short description of what changed this turn>"
git push --set-upstream origin HEAD
```

Commit message types: `feat`, `fix`, `refactor`, `docs`, `chore`.

Example commit after firmware change:
```
feat(ui): add double-long-press confirmation for stop-recording
```

**Do not skip the commit or push** even if the change is small or experimental.
The user's intent is that every turn's work is captured atomically and pushed
to the remote immediately.

If there is nothing to commit (no files changed), skip silently — do not report "nothing to commit" unless the user asks.

### Session wrap-up (when explicitly asked)

When the user says "done", "wrap up", "merge", or similar:
1. Show a summary of commits on the session branch vs main.
2. Ask the user if they want to merge/squash into main or leave the branch open.
3. Never merge without explicit user confirmation.

---

## Full technical context

See [AGENTS.md](../AGENTS.md) for hardware pinouts, subsystem descriptions,
build/deploy commands, code style rules, and lessons learned.
All rules in AGENTS.md apply alongside these session rules.

**Document maintenance rule**: After making any code changes in a session,
review both AGENTS.md and this file and update them to reflect what changed.
Both documents must stay in sync with the codebase at all times.
