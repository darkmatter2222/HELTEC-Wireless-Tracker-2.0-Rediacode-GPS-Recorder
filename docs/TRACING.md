# Follow one failure from the tracker to the API

> **Active branch** · `feature/lock-resilient-uploader` · [Car deployment and acceptance](CAR_DEPLOY.md). Stay on this branch for rc4. This overrides the historical branch creation and hardware test workflow below. Keep the prior session branches and main untouched. Verify the existing file-v1 API first. RC4 needs no service change. Use the non-destructive car monitor for the field unit.


This guide applies to 3.0-rc4. Keep the original device powered. Capture evidence before restarting, clearing logs, changing networks or requesting another sync.

## In the field

1. On the 115200 baud serial console, send `DIAG`, `WIFISTAT`, `LOG`, then `LS`. Preserve both generations of the journal. Save the exact UTC time of the symptom, charging setup and whether the hotspot was still visible. Never send `LOGCLEAR` or `WIPE` during diagnosis.
2. For a controlled bench reproduction, run the [qualification procedure](QUALIFICATION.md). `qualification/<timestamp>/trace.jsonl` contains selected serial events plus a journal dump attempted even on a failed check. `diagnostics.jsonl` contains parsed snapshots. The host time on a dumped record is when it was read. Use the device uptime and `utc` for when it happened. A zero UTC means wall time was unavailable.
3. Find a `POST_FAIL`, `UPLOAD` failure, `REMOVE_FAIL`, or a `BOOT` with `wifiInFlight=1`. Copy the entire `trace` or `previous` ID. IDs consist of a random boot value, a cycle counter and a per-cycle POST counter, all in hexadecimal. The standalone `cycle` field is decimal. A zero POST means no specific request has been identified. Each retry gets a new ID. Use file, offset and hash prefix to connect retries.
4. Search the API container logs for `trace=<ID>`. Query the uploads collection by `requestId` to find successful history writes. Confirm the same time, tracker and offset. IDs aid correlation and are not authentication. A missing log can mean an upstream failure, a stripped header, expired logs or an interrupted request. Check proxy status and timeouts as well.
5. Use `at=file:line:function`, `origin`, and `cause` frames with the matching source revision. The API logs a SHA-256 prefix of its loaded Python file in `build`. The viewer logs request IDs and time to response headers in the browser console for calls through api.js. Failed requests appear as warnings. Enable debug output for successful calls.

## Read the evidence

| Last evidence | Interpretation |
|---|---|
| `skip vbat`, `ASSOC`, `connected` | Check voltage latch, profile, driver status, disconnect reason, channel and RSSI. A charger alone does not verify the pack voltage under load. |
| `FILE` without `POST` on live serial | Check open, length, memory, clock and TLS configuration failures. Successful individual POSTs appear on live serial. Only milestones and failures are saved to flash. |
| `POST_FAIL` | Compare offset, length, digest prefix, duration, HTTP result, receipt and link state. A negative HTTP result is a client transport failure. |
| `ingest_rejected` or `ingest_failed` | Inspect parse, validate, insert, confirm, metadata or history stage. Locate the exception in the recorded application frames. The API may already hold committed rows. |
| `ingest_committed` and no tracker acknowledgement | Check response delivery, proxy headers and link loss. Server completion cannot prove the tracker received the response. |
| `ACK`, `REMOVED`, `REMOVE_FAIL` | Confirm the last acknowledged byte before checking local deletion. Compare remaining files with `LS`. |
| `SKIP`, `STORE_REJECT`, `WRITE_FAIL`, `LOSS` | Separate missing fix or stale readings from storage failure, queue overflow and lost button events. Repeated rejection sites are sampled at powers of two. |
| `SLOW_UI`, `INPUT` | Match event to DIAG painted and paintScreen. Compare paintMs with composeUs, waitUs and spiUs. The latter includes pixel comparison, expansion and blocking transfer. Check bootPoll and runPoll against pollMax. |
| `FAILURE` | Each failed increment has a category in assocFail, fileFail or removeFail. DIAG preserves failAt (uptime ms), failStage, failCycle, failHttp and failTrace until the next failure or boot. Association has no HTTP trace. Inspect the journal for earlier events and reason codes. |
| `PARTIAL`, `RESUME`, `DELIVERED` | Follow full file hash and length across cycles. A chunk digest identifies one request. The home cursor must cover the acknowledged phone prefix and the server must verify the final file. |
| `logLost`, `clipped`, `journal=0` | Evidence is incomplete. The runner fails on these conditions. Check free space, journal initialization and backlog. |

## Match a crash to code

Keep `firmware.elf` from the flashing run private. It can contain credentials. `summary.json` gives the build SHA-256 and checkout. A dirty checkout requires preserving the exact local edits separately. A later rebuild can differ even with the same version. Compare `DIAG elf` to the first 16 hex digits of `built_elf_sha256`. Use the ID of the crashed build and the original PC and stack-pointer pairs. For example, replace the illustrative values below.

```sh
python scripts/decode_crash.py qualification/RUN/firmware.elf 0123456789abcdef "Backtrace: 0x42012345:0x3fce1234"
```

The decoder rejects mismatched symbols. Inlined or optimized frames may map to multiple lines. ROM addresses can remain unresolved. A power loss without a captured backtrace cannot be reconstructed from a reset code alone.

## Retention and privacy

The device has a 12-entry asynchronous queue and two rotating 12 KiB files. A full queue, flash error, low space or sudden reset can lose recent entries. Rotation ages out old entries even when drop counters are zero. RTC markers are best effort across resets. The logger avoids blocking input on filesystem writes. This is event tracing, not a continuous instruction trace.

Keep ELF files, server logs, device captures and exported sessions off public issues. Legacy serial commands and API history can contain identifiers, IPs and location data. Share only redacted excerpts. Keep server and proxy logs long enough to cover a trip. New diagnostic commands should never log credentials, bodies or exact coordinates. Use `TRACK_EVENT` for significant firmware transitions and include the request ID in any new transport.
