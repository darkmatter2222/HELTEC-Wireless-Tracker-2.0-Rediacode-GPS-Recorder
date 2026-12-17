"""Radiological Map Ingest API.

Accepts radiation/GPS session uploads from the Heltec field tracker
(or any client that produces the same CSV schema as the Android app)
and writes them into MongoDB.

Wire formats
------------

POST /ingest/csv
    Content-Type: text/csv (or application/octet-stream)
    Headers:
        X-Session-Id    required, e.g. "boot_328965" or "20260426_104210"
        X-Device-Id     optional, raw RadiaCode peer addr (no colons)
        X-Tracker-Id    optional, ESP32 chipId / MAC of the uploader
        X-Firmware      optional, firmware version string
    Body:
        timestampMs,uSvPerHour,cps,latitude,longitude,deviceId
        ...rows...

    The first row may be a header (auto-detected by the literal
    "timestampMs" prefix) and is skipped.

Endpoints
---------
GET    /health                          liveness + mongo ping
GET    /info                            collection counts, sample-rate stats, build info
GET    /sessions                        list sessions
POST   /ingest/csv                      upload one session (see above)
PATCH  /sessions/{id}                   rename display name
DELETE /sessions/{id}                   delete session + samples (requires confirm token)
POST   /admin/merge-sessions            merge N source sessions into one target
GET    /sessions/{id}/export            download session as CSV (format=internal|radiacode)
POST   /sessions/export-bulk            download multiple sessions merged as one CSV
POST   /admin/recompute-sessions        recompute session metadata from sample data
POST   /admin/backfill-accuracy         fill missing accuracyM<->hdop pairs (UERE=5.0)
POST   /admin/migrate-to-daily-sessions  one-shot migration (v0.5.0): rekey samples by local-eastern YYYY-MM-DD
GET    /admin/db-stats                  database size/storage metrics
GET    /admin/backups                   list available mongodump backups
POST   /admin/backup                   trigger a mongodump snapshot now
DELETE /admin/backup/{name}            delete a backup (requires confirm token)
POST   /admin/restore/{name}           restore a backup into mongo (requires confirm token)
"""
from __future__ import annotations

import base64
import csv
import glob
import io
import logging
import re
import traceback
from contextvars import ContextVar
from pathlib import Path
from fastapi.exception_handlers import http_exception_handler
from starlette.exceptions import HTTPException as StarletteHTTPException
from starlette.datastructures import Headers, MutableHeaders
import math as _math
import hashlib
import hmac
import os
import shutil
import subprocess
import time
import uuid
import zipfile
from contextlib import asynccontextmanager
from datetime import datetime, timezone
from typing import Any

import pymongo
from fastapi import FastAPI, Header, HTTPException, Query, Request
from fastapi.middleware.cors import CORSMiddleware
from fastapi.responses import JSONResponse, StreamingResponse
from pydantic import BaseModel
from pymongo import MongoClient
from pymongo.errors import BulkWriteError, PyMongoError

logging.basicConfig(level=logging.INFO,
                    format="%(asctime)s %(levelname)s %(name)s %(message)s")
log = logging.getLogger("tracker-ingest")
log.setLevel(logging.INFO)
_request_id = ContextVar("request_id", default="-")
_source_id = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()[:16]


class _SourceFilter(logging.Filter):
    def filter(self, record):
        # Keep each event on a single line even for user-defined display names.
        msg = record.getMessage().replace("\r", " ").replace("\n", " ")
        record.msg = (f"trace={_request_id.get()} build={_source_id} "
                      f"at={record.filename}:{record.lineno}:{record.funcName} {msg}")
        record.args = ()
        return True


log.addFilter(_SourceFilter())


def _failure(exc):
    # Frame names and line numbers only. Local variables, source text and
    # exception messages can contain payloads, Mongo connection strings or auth.
    frames = traceback.extract_tb(exc.__traceback__)
    own = [f for f in frames if f.filename == __file__]
    selected = own[-5:] or frames[-1:]
    return type(exc).__name__ + " " + ">".join(
        f"{Path(f.filename).name}:{f.lineno}:{f.name}" for f in selected)


class TraceRequests:
    """ASGI envelope covers validation failures and streamed responses too."""
    def __init__(self, app):
        self.app = app

    async def __call__(self, scope, receive, send):
        if scope["type"] != "http":
            return await self.app(scope, receive, send)
        headers = Headers(scope=scope)
        rid = headers.get("x-request-id", "")
        if not re.fullmatch(r"[a-fA-F0-9-]{16,64}", rid):
            rid = uuid.uuid4().hex
        token = _request_id.set(rid)
        start = time.monotonic()
        status, sent, complete, started = 500, 0, False, False

        async def traced_send(message):
            nonlocal status, sent, complete, started
            if message["type"] == "http.response.start":
                started = True
                status = message["status"]
                MutableHeaders(scope=message)["X-Request-ID"] = rid
            await send(message)
            if message["type"] == "http.response.body":
                sent += len(message.get("body", b""))
                complete = not message.get("more_body", False)

        try:
            await self.app(scope, receive, traced_send)
        except Exception as exc:
            log.error("request_failed cause=%s", _failure(exc))
            if started:
                raise
            await JSONResponse({"detail":"internal error, see X-Request-ID"}, status_code=500)(
                scope, receive, traced_send)
        finally:
            try:
                endpoint = scope.get("endpoint")
                code = getattr(endpoint, "__code__", None)
                log.log(logging.ERROR if status >= 500 or not complete else
                        logging.WARNING if status >= 400 else logging.INFO,
                        "response method=%s route=%s handler=%s:%d status=%d bytes=%d complete=%d ms=%.1f",
                        scope["method"], getattr(scope.get("route"), "path", "-"),
                        getattr(endpoint, "__name__", "-"), getattr(code, "co_firstlineno", 0),
                        status, sent, complete, (time.monotonic()-start)*1000)
            finally:
                _request_id.reset(token)


MONGO_URI         = os.getenv("MONGO_URI", "mongodb://mongo:27017")

def _redact_mongo_uri(uri: str) -> str:
    """Strip the password from a mongodb:// URI for logging / API responses.

    Returns e.g. 'mongodb://ryan:***@host:27017/?authSource=admin' when input has
    'mongodb://ryan:Welcome123%21@host:27017/?authSource=admin'. Leaves
    credential-free URIs untouched.
    """
    try:
        # Find '://user:password@' segment and replace password with '***'.
        scheme_end = uri.find("://")
        if scheme_end < 0:
            return uri
        at = uri.find("@", scheme_end + 3)
        if at < 0:
            return uri
        creds = uri[scheme_end + 3:at]
        colon = creds.find(":")
        if colon < 0:
            return uri  # no password
        return uri[:scheme_end + 3] + creds[:colon] + ":***" + uri[at:]
    except Exception:
        return "<redacted>"
MONGO_DB          = os.getenv("MONGO_DB", "radiacode")
SAMPLES_COLL      = os.getenv("MONGO_SAMPLES_COLLECTION", "tracker_samples")
SESSIONS_COLL     = os.getenv("MONGO_SESSIONS_COLLECTION", "tracker_sessions")
BACKUPS_COLL      = "tracker_backups"    # telemetry: one doc per backup attempt
UPLOADS_COLL      = "tracker_uploads"    # one doc per POST /ingest/csv call
MISSIONS_COLL     = "tracker_missions"   # Explorer: planned exploration zones
ANALYSES_COLL    = "tracker_analyses"   # Explorer: stored analysis results (rolling 10)
API_VERSION       = "0.10.0"
ARCHIVE = "file-v1"
MAX_BODY_BYTES    = int(os.getenv("MAX_BODY_BYTES", str(8 * 1024 * 1024)))   # 8 MB
INGEST_BATCH_SIZE = int(os.getenv("INGEST_BATCH_SIZE", "1000"))
# Cap on rows fetched by POST /export/time-range so a wide range cannot
# exhaust container memory (fetch + content build + zip all happen in RAM).
EXPORT_MAX_ROWS   = int(os.getenv("EXPORT_MAX_ROWS", "50000"))
BACKUP_DIR        = os.getenv("BACKUP_DIR", "/backups")  # host-mounted volume
BACKUP_KEEP_COUNT = 5  # rolling window — the cron script prunes to this many snapshots

# Reject any sample timestamp older than 2020-01-01 UTC.  The Heltec tracker
# firmware used to fall back to millis()-since-boot (a few hundred ms to a
# few days worth of ms) when GPS UTC was not yet acquired.  One such row is
# enough to make firstTsMs look like 1970 and the session span 56 years.
MIN_VALID_TS_MS = 1_577_836_800_000  # 2020-01-01 00:00:00 UTC


@asynccontextmanager
async def lifespan(app: FastAPI):
    log.info("connecting to mongo at %s (db=%s)", _redact_mongo_uri(MONGO_URI), MONGO_DB)
    client = MongoClient(MONGO_URI, serverSelectionTimeoutMS=5000)
    # Probe MongoDB with a retry loop so we survive server reboots where
    # MongoDB takes several seconds to become ready after the container
    # starts.  Previously a single ping() failure here caused FastAPI
    # "Application startup failed" which triggered a Docker restart loop,
    # compounding the downtime.  We retry for up to 60 s before giving up.
    _mongo_ready_deadline = time.time() + 60
    while True:
        try:
            client.admin.command("ping")
            break
        except Exception as exc:
            if time.time() >= _mongo_ready_deadline:
                raise RuntimeError(
                    f"MongoDB not ready after 60 s — giving up: {exc}"
                ) from exc
            log.warning("mongo not ready yet (%s), retrying in 2 s...", _failure(exc))
            time.sleep(2)
    db = client[MONGO_DB]
    samples = db[SAMPLES_COLL]
    sessions = db[SESSIONS_COLL]

    # Indexes (safe to call on every boot).
    samples.create_index([("sessionId", 1), ("timestampMs", 1)], name="session_ts")
    samples.create_index([("deviceId", 1), ("timestampMs", -1)], name="device_ts")
    samples.create_index([("loc", "2dsphere")], name="loc_2dsphere",
                         partialFilterExpression={"loc": {"$type": "object"}})
    # Per-row idempotency: same session+timestamp is the same sample.
    samples.create_index([("sessionId", 1), ("timestampMs", 1)],
                         name="session_ts_unique", unique=True)
    sessions.create_index([("sessionId", 1)], name="session_id_unique", unique=True)

    backups = db[BACKUPS_COLL]
    backups.create_index([("name", 1)], name="backup_name_unique", unique=True)
    backups.create_index([("tsMs", -1)], name="backup_ts_desc")

    uploads = db[UPLOADS_COLL]
    uploads.create_index([("sessionId", 1), ("receivedAt", -1)], name="upload_session_ts")

    missions_coll = db[MISSIONS_COLL]
    missions_coll.create_index(
        [("missionId", 1)], name="mission_id_unique", unique=True
    )
    missions_coll.create_index(
        [("status", 1), ("createdAt", -1)], name="mission_status_ts"
    )

    # File chunks double as restart checkpoints. Only completed, verified
    # chunks participate. Keep raw CSV separate from the map's unique index.
    archive = db[SAMPLES_COLL + "_archive"].with_options(
        write_concern=pymongo.write_concern.WriteConcern(w="majority", j=True, wtimeout=10000))
    archive.create_index([("transfer", 1), ("offset", 1)], unique=True)
    archive.create_index([("sessionId", 1), ("conflicts", -1)])
    archive.create_index([("fileSHA256", 1), ("verified", 1)])
    app.state.archive = archive
    app.state.mongo    = client
    app.state.db       = db
    app.state.samples  = samples
    app.state.sessions = sessions
    app.state.backups  = backups
    app.state.uploads  = uploads
    app.state.missions = missions_coll
    log.info("mongo ready; collections=%s,%s,%s,%s,%s",
             SAMPLES_COLL, SESSIONS_COLL, BACKUPS_COLL, UPLOADS_COLL, MISSIONS_COLL)
    try:
        yield
    finally:
        client.close()


app = FastAPI(title="Radiological Map Ingest", version=API_VERSION, lifespan=lifespan)
app.add_middleware(
    CORSMiddleware,
    allow_origins=["*"], allow_credentials=False,
    allow_methods=["*"], allow_headers=["*"],
    expose_headers=["Content-Disposition", "X-Request-ID"],
)


app.add_middleware(TraceRequests)


@app.exception_handler(StarletteHTTPException)
async def trace_http_failure(request, exc):
    # Do not echo arbitrary exception details into the application logs.
    log.warning("request_rejected status=%s cause=%s", exc.status_code, _failure(exc))
    return await http_exception_handler(request, exc)


# ---------- helpers ---------------------------------------------------------

def _safe_float(v: str) -> float | None:
    if v is None or v == "":
        return None
    try:
        return float(v)
    except ValueError:
        return None


def _safe_int(v: str) -> int | None:
    if v is None or v == "":
        return None
    try:
        return int(v)
    except ValueError:
        try:
            f = float(v)
            return int(f)
        except ValueError:
            return None


def _extract_basic_auth_user(auth_header: str) -> str:
    """Extract the username from an HTTP Basic Auth header value.

    Returns the decoded username string, or empty string if the header is
    absent, malformed, or not Basic scheme.  Never raises.
    """
    try:
        if not auth_header:
            return ""
        scheme, _, encoded = auth_header.partition(" ")
        if scheme.lower() != "basic" or not encoded:
            return ""
        decoded = base64.b64decode(encoded.strip()).decode("utf-8", errors="replace")
        return decoded.split(":", 1)[0]
    except Exception:
        return ""


def _parse_csv(body: str, session_id: str, header_device_id: str | None,
               tracker_id: str | None, firmware: str | None
               ) -> tuple[list[dict[str, Any]], int]:
    """Parse a CSV upload into Mongo-ready docs.

    Returns (valid_docs, rejected_count).  Rows with timestampMs < MIN_VALID_TS_MS
    (pre-2020, i.e. raw millis()-since-boot from old firmware) are counted but
    never inserted -- they would poison firstTsMs and make sessions span 56 years.

    Schema (per row):
        sessionId, deviceId, trackerId, firmware,
        timestampMs (int64), uSvPerHour, cps,
        latitude, longitude, loc {type:Point, coordinates:[lng,lat]}  (only if non-zero)
    """
    out: list[dict[str, Any]] = []
    rejected = 0
    try:
        rdr = csv.reader(io.StringIO(body))
        for row in rdr:
            if not row:
                continue
            # Skip header row.
            if row[0].strip().lower() == "timestampms":
                continue
            # Pad to minimum 6 cols defensively.
            while len(row) < 6:
                row.append("")
            ts   = _safe_int(row[0])
            usv  = _safe_float(row[1])
            cps  = _safe_float(row[2])
            lat  = _safe_float(row[3])
            lng  = _safe_float(row[4])
            dev  = row[5].strip() or (header_device_id or None)

            # Extended fields added in firmware 0.3.0 (columns 6-9).
            # Pre-0.3.0 uploads have 6 columns; these default to None.
            speed_kph   = _safe_float(row[6]) if len(row) > 6 else None
            bearing_deg = _safe_float(row[7]) if len(row) > 7 else None
            altitude_m  = _safe_float(row[8]) if len(row) > 8 else None
            hdop_val    = _safe_float(row[9]) if len(row) > 9 else None
            # Column 10 (event) added in firmware 0.7.0 -- GPS_LOST / GPS_REGAINED
            # transition markers. Normal samples leave this empty; event rows have
            # no lat/lng/dose values, only a timestamp + deviceId + tag. Stored on
            # the sample doc so the viewer can split polylines at gaps.
            event_tag   = row[10].strip() if len(row) > 10 and row[10].strip() else None
            # Column 11 (accuracyM) added in firmware 0.8.0 -- estimated horizontal
            # accuracy in metres. The firmware computes this from HDOP via the
            # `accuracyM = hdop * 5.0` UERE rule of thumb; the RadiaCode app track
            # importer carries the measured value directly. Stored alongside hdop
            # so consumers can pick whichever they prefer.
            accuracy_m  = _safe_float(row[11]) if len(row) > 11 else None

            if ts is None:
                rejected += 1
                continue
            # Server-side sanity gate: reject pre-2020 timestamps.  The firmware
            # now filters these out before writing to SD card, but old session
            # files created before that fix get uploaded verbatim and must be
            # caught here to prevent session metadata corruption.
            if ts < MIN_VALID_TS_MS:
                rejected += 1
                log.debug("ingest sessionId=%s rejecting row ts=%d (pre-2020)",
                          session_id, ts)
                continue
            doc: dict[str, Any] = {
                "sessionId":  session_id,
                "deviceId":   dev,
                "trackerId":  tracker_id,
                "firmware":   firmware,
                "timestampMs": ts,
                "uSvPerHour": usv,
                "cps":        cps,
                "latitude":   lat,
                "longitude":  lng,
            }
            # Store extended telemetry only when the firmware actually sent them
            # (non-None). This keeps documents from pre-0.3.0 uploads lean.
            if speed_kph   is not None: doc["speedKph"]   = speed_kph
            if bearing_deg is not None: doc["bearingDeg"] = bearing_deg
            if altitude_m  is not None: doc["altitudeM"]  = altitude_m
            if hdop_val    is not None: doc["hdop"]        = hdop_val
            if event_tag   is not None: doc["event"]       = event_tag
            if accuracy_m  is not None: doc["accuracyM"]   = accuracy_m
            if lat is not None and lng is not None and not (lat == 0.0 and lng == 0.0):
                doc["loc"] = {"type": "Point", "coordinates": [lng, lat]}
            out.append(doc)
    except csv.Error as e:
        log.warning("ingest sessionId=%s CSV parse error: %s", session_id, e)
        raise HTTPException(status_code=400, detail=f"Invalid CSV data: {e}")
    return out, rejected


@app.get("/health")
def health():
    """Liveness + Mongo reachability.

    200 when the Mongo ping succeeds, 503 when it does not. The compose
    healthcheck (curl -f on this route) and deploy.ps1 both gate on it, so a
    degraded server must report 503, not a soft 200.
    """
    try:
        app.state.mongo.admin.command("ping")
        mongo_ok = True
    except PyMongoError as e:
        log.warning("health: mongo ping failed: %s", _failure(e))
        mongo_ok = False
    return JSONResponse(
        content={
            "status":  "healthy" if mongo_ok else "degraded",
            "mongo":   mongo_ok,
            "delivery": ARCHIVE,
            "source": _source_id,
            "version": API_VERSION,
        },
        status_code=200 if mongo_ok else 503,
    )


@app.get("/info")
def info():
    """Build info, collection names, and live document counts."""
    return {
        "name":    "vega-tracker-ingest",
        "version": API_VERSION,
        "mongo": {
            "uri":         _redact_mongo_uri(MONGO_URI),
            "db":          MONGO_DB,
            "collections": [SAMPLES_COLL, SESSIONS_COLL, UPLOADS_COLL, BACKUPS_COLL],
            "samples":     app.state.samples.estimated_document_count(),
            "sessions":    app.state.sessions.estimated_document_count(),
        },
        "limits": {
            "max_body_bytes":    MAX_BODY_BYTES,
            "ingest_batch_size": INGEST_BATCH_SIZE,
            "export_max_rows":   EXPORT_MAX_ROWS,
        },
    }


@app.get("/sessions")
def list_sessions(
    limit: int           = Query(default=500, ge=1, le=5000),
    skip: int            = Query(default=0, ge=0),
    include_deleted: bool = Query(default=False),
):
    """List ingested sessions, newest first.  Response: {sessions, total}.

    sizeBytes is an estimate: samples * avg storageSize per sample from
    collStats. Accurate to within ~10% for typical sessions.

    By default, soft-deleted sessions (deletedAt is set) are excluded.
    Pass ?include_deleted=true to include them.
    """
    try:
        cs = app.state.samples.command("collStats", SAMPLES_COLL)
        avg_bytes = (cs["storageSize"] / cs["count"]) if cs.get("count") else 150.0
    except Exception:
        avg_bytes = 150.0  # fallback estimate

    # deletedAt=None matches both missing field and explicit null — both mean "active".
    filter_q = {} if include_deleted else {"deletedAt": None}
    total = app.state.sessions.count_documents(filter_q)
    cur = app.state.sessions.find(filter_q, sort=[("lastIngestMs", -1)],
                                  skip=skip, limit=limit)
    result = []
    for d in cur:
        samples = d.get("samples") or 0
        result.append({
            "sessionId":     d.get("sessionId"),
            "displayName":   d.get("displayName"),
            "deviceId":      d.get("deviceId"),
            "trackerId":     d.get("trackerId"),
            "firmware":      d.get("firmware"),
            "samples":       samples,
            "sizeBytes":     round(samples * avg_bytes),
            "firstTsMs":     d.get("firstTsMs"),
            "lastTsMs":      d.get("lastTsMs"),
            "firstIngestMs": d.get("firstIngestMs"),
            "lastIngestMs":  d.get("lastIngestMs"),
            "uploads":       d.get("uploads", 1),
            "deletedAt":     d.get("deletedAt"),
            "deletedBy":     d.get("deletedBy"),
        })
    return {"sessions": result, "total": total}


@app.get("/sessions/area")
def sessions_in_area(
    min_lat: float = Query(..., description="South boundary (decimal degrees)"),
    max_lat: float = Query(..., description="North boundary (decimal degrees)"),
    min_lng: float = Query(..., description="West boundary (decimal degrees)"),
    max_lng: float = Query(..., description="East boundary (decimal degrees)"),
):
    """Return all GPS samples inside a bounding box, grouped by session.

    Uses the 2dsphere index on `loc` so this runs in sub-second time regardless
    of total collection size.  Only returns samples that have a valid GPS fix
    (loc field present); event rows without coordinates are excluded.

    Response: { sessions: [{sessionId, meta, rows}], totalSamples }
    Each row has the same fields as the /sessions/{id} endpoint so the viewer
    can pass them straight through compactRows().
    """
    # GeoJSON polygon for the bbox.  For 2dsphere $geoWithin MongoDB picks the
    # smaller interior automatically so winding order doesn't matter for small areas.
    bbox_polygon = {
        "type": "Polygon",
        "coordinates": [[
            [min_lng, min_lat],
            [min_lng, max_lat],
            [max_lng, max_lat],
            [max_lng, min_lat],
            [min_lng, min_lat],
        ]],
    }

    # Only pull the fields compactRows() and the viewer need — keeps the
    # response small and the 2dsphere index hot.
    projection = {
        "_id": 0,
        "sessionId": 1,
        "timestampMs": 1,
        "latitude": 1,
        "longitude": 1,
        "uSvPerHour": 1,
        "cps": 1,
        "speedKph": 1,
        "bearingDeg": 1,
        "altitudeM": 1,
        "hdop": 1,
        "accuracyM": 1,
    }

    cursor = app.state.samples.find(
        {"loc": {"$geoWithin": {"$geometry": bbox_polygon}}},
        projection=projection,
        sort=[("sessionId", 1), ("timestampMs", 1)],
    )

    # Group rows by sessionId.
    by_session: dict[str, list] = {}
    total = 0
    for doc in cursor:
        sid = doc.get("sessionId", "")
        if sid not in by_session:
            by_session[sid] = []
        by_session[sid].append(doc)
        total += 1

    if not by_session:
        return {"sessions": [], "totalSamples": 0,
                "bbox": {"minLat": min_lat, "maxLat": max_lat,
                         "minLng": min_lng, "maxLng": max_lng}}

    # Fetch session metadata for every matched session in one query.
    session_ids = list(by_session.keys())
    session_metas: dict[str, dict] = {}
    for sm in app.state.sessions.find(
        {"sessionId": {"$in": session_ids}},
        projection={"_id": 0},
    ):
        sm_id = sm.get("sessionId")
        if sm_id:
            session_metas[sm_id] = sm

    # Build response, ordered by earliest sample in each session.
    result_sessions = []
    for sid, rows in by_session.items():
        result_sessions.append({
            "sessionId": sid,
            "meta": session_metas.get(sid, {"sessionId": sid}),
            "rows": rows,
        })
    result_sessions.sort(key=lambda x: x["rows"][0]["timestampMs"] if x["rows"] else 0)

    return {
        "sessions": result_sessions,
        "totalSamples": total,
        "bbox": {"minLat": min_lat, "maxLat": max_lat,
                 "minLng": min_lng, "maxLng": max_lng},
    }


@app.get("/sessions/{session_id}")
def session_detail(session_id: str, limit: int = 5000, skip: int = 0):
    """Return raw samples for a session (paged).  Default page size raised to
    5000 to match the viewer's fetch page size and reduce round-trips."""
    cur = (app.state.samples
           .find({"sessionId": session_id}, sort=[("timestampMs", 1)])
           .skip(skip).limit(limit))
    rows = []
    for d in cur:
        d["_id"] = str(d["_id"])
        rows.append(d)
    return {"sessionId": session_id, "skip": skip, "limit": limit, "rows": rows}


# ---- session management routes --------------------------------------------

class RenameBody(BaseModel):
    displayName: str


class MergeBody(BaseModel):
    sourceIds: list[str]
    targetId:  str


class BulkExportBody(BaseModel):
    ids:    list[str]
    format: str = "radiacode"


def _session_to_radiacode_csv(rows: list[dict]) -> str:
    """Convert sample rows to the RadiaCode track CSV format.

    The RadiaCode app exports:
        DateTime,DoseRate,DoseRateErr,TotalDose,CountRate,Latitude,Longitude,Accuracy,Comment
        2025-01-15 10:30:00.123,0.0880,0.0088,0.0024,6.1,47.6062,-122.3321,5.20,

    Where:
        DateTime     ISO-like  YYYY-MM-DD HH:MM:SS.mmm (UTC)
        DoseRate     µSv/h
        DoseRateErr  error estimate ≈ DoseRate × 0.10
        TotalDose    cumulative µSv (running integral over the track)
        CountRate    cps
        Latitude     decimal degrees (empty if no GPS)
        Longitude    decimal degrees (empty if no GPS)
        Accuracy     GPS accuracy m — prefers the measured `accuracyM` field;
                     falls back to `hdop * 5.0` (UERE rule) if only HDOP is
                     stored on the sample.
        Comment      empty
    """
    out = io.StringIO()
    w = csv.writer(out, lineterminator="\n")
    w.writerow(["DateTime", "DoseRate", "DoseRateErr", "TotalDose",
                "CountRate", "Latitude", "Longitude", "Accuracy", "Comment"])
    running_dose = 0.0
    prev_ts = None
    for row in sorted(rows, key=lambda r: r.get("timestampMs", 0)):
        ts_ms = row.get("timestampMs")
        usv   = row.get("uSvPerHour")
        cps   = row.get("cps")
        lat   = row.get("latitude")
        lng   = row.get("longitude")
        hdop  = row.get("hdop")
        acc_m = row.get("accuracyM")

        if ts_ms is None:
            continue
        dt_str = datetime.fromtimestamp(ts_ms / 1000, tz=timezone.utc).strftime(
            "%Y-%m-%d %H:%M:%S.") + f"{(ts_ms % 1000):03d}"

        if usv is not None and prev_ts is not None:
            interval_h = (ts_ms - prev_ts) / 3_600_000
            running_dose += usv * interval_h
        prev_ts = ts_ms

        err  = round(usv * 0.10, 6) if usv is not None else ""
        dose = round(running_dose, 6)
        # Prefer the measured/imported accuracy value; fall back to UERE
        # estimate from HDOP only if accuracyM is absent on this row.
        if acc_m is not None:
            acc = round(acc_m, 2)
        elif hdop is not None:
            acc = round(hdop * 5.0, 2)
        else:
            acc = ""

        lat_s = f"{lat:.6f}" if lat is not None and not (lat == 0 and lng == 0) else ""
        lng_s = f"{lng:.6f}" if lng is not None and not (lat == 0 and lng == 0) else ""
        if not lat_s:
            acc = ""

        w.writerow([
            dt_str,
            f"{usv:.6f}" if usv is not None else "",
            err,
            dose,
            f"{cps:.3f}" if cps is not None else "",
            lat_s,
            lng_s,
            acc,
            "",
        ])
    return out.getvalue()


def _session_to_internal_csv(rows: list[dict]) -> str:
    """Reproduce the firmware/tracker CSV format (v0.8.0+ 12-column schema)."""
    out = io.StringIO()
    w = csv.writer(out, lineterminator="\n")
    w.writerow(["timestampMs", "uSvPerHour", "cps", "latitude", "longitude",
                "deviceId", "speedKph", "bearingDeg", "altitudeM", "hdop",
                "event", "accuracyM"])
    for row in sorted(rows, key=lambda r: r.get("timestampMs", 0)):
        w.writerow([
            row.get("timestampMs", ""),
            row.get("uSvPerHour",  ""),
            row.get("cps",         ""),
            row.get("latitude",    ""),
            row.get("longitude",   ""),
            row.get("deviceId",    ""),
            row.get("speedKph",    ""),
            row.get("bearingDeg",  ""),
            row.get("altitudeM",   ""),
            row.get("hdop",        ""),
            row.get("event",       ""),
            row.get("accuracyM",   ""),
        ])
    return out.getvalue()


# Windows FILETIME epoch offset: 100-nanosecond ticks between 1601-01-01 and 1970-01-01.
# Used to produce Timestamp values matching the RadiaCode app's native .txt export.
_FILETIME_EPOCH_DIFF = 116_444_736_000_000_000


def _ms_to_filetime(ms: int) -> int:
    """Convert Unix epoch milliseconds to Windows FILETIME (100-ns ticks since 1601-01-01 UTC)."""
    return ms * 10_000 + _FILETIME_EPOCH_DIFF


def _fmt_num(v) -> str:
    """Format a float with minimal decimal places, matching RadiaCode's native style.
    e.g. 5.08 -> '5.08', 100.0 -> '100', 3.5 -> '3.5'
    """
    if v is None:
        return ""
    # Convert to float, strip trailing zeros after decimal point.
    s = f"{float(v):.10g}"  # up to 10 significant digits, no trailing zeros
    return s


def _has_gps(row: dict) -> bool:
    lat = row.get("latitude")
    lng = row.get("longitude")
    return (
        lat is not None and lng is not None
        and not (lat == 0 and lng == 0)
    )


def _bulk_insert(collection, docs):
    """Insert a list of documents and return (inserted, duplicates).

    Duplicate-key writes (code 11000 on the (sessionId, timestampMs) unique
    index) are idempotent re-uploads, NOT errors: they are counted as
    duplicates so the response stays honest and session sample counts never
    double. Any other failure propagates so the handler returns 500 and the
    device retries — a 2xx is the only signal that the data is durably
    stored, and the firmware deletes its file only after a 2xx.
    """
    if not docs:
        return 0, 0
    try:
        # ordered=False: every doc is attempted independently, so a re-upload
        # reports exactly which rows were new vs duplicate instead of
        # failing the whole batch on the first duplicate.
        result = collection.insert_many(docs, ordered=False)
        return len(result.inserted_ids), 0
    except BulkWriteError as bwe:
        # pymongo 4: details is the raw write result; writeErrors is the list
        # of per-doc errors ({'index': n, 'code': 11000, ...}).
        if not bwe.details or bwe.details.get("writeConcernErrors") or not bwe.details.get("writeErrors"):
            raise
        dups = 0
        for err in bwe.details.get("writeErrors", []):
            if (err.get("code") or 0) != 11000:
                raise
            dups += 1
        if bwe.details.get("nInserted") != len(docs) - dups:
            raise
        return len(docs) - dups, dups


def _bulk_upsert_merge(coll, docs: list[dict[str, Any]]) -> tuple[int, int, int]:
    """Upsert by {sessionId, timestampMs}, merging any new fields into existing
    docs via $set / $setOnInsert. Used by /ingest/csv-merge so that re-imports
    of historical data (e.g. the RadiaCode track files) can add new columns
    like `accuracyM` to rows that were ingested before the schema knew about
    them. Returns (inserted, modified, matched_unchanged)."""
    from pymongo import UpdateOne
    inserted  = 0
    modified  = 0
    unchanged = 0
    # Fields that should only be written once (immutable identity / source-of-truth):
    immutable_keys = {"sessionId", "timestampMs", "deviceId", "trackerId",
                      "firmware", "loc"}
    for i in range(0, len(docs), INGEST_BATCH_SIZE):
        batch = docs[i:i + INGEST_BATCH_SIZE]
        ops = []
        for d in batch:
            filt = {"sessionId": d["sessionId"], "timestampMs": d["timestampMs"]}
            set_doc = {k: v for k, v in d.items() if k not in immutable_keys}
            set_on_insert = {k: v for k, v in d.items() if k in immutable_keys}
            update = {}
            if set_doc:        update["$set"]         = set_doc
            if set_on_insert:  update["$setOnInsert"] = set_on_insert
            ops.append(UpdateOne(filt, update, upsert=True))
        if not ops:
            continue
        res = coll.bulk_write(ops, ordered=False)
        inserted  += res.upserted_count
        modified  += res.modified_count
        unchanged += res.matched_count - res.modified_count
    return inserted, modified, unchanged


def _session_to_radiacode_txt(rows: list[dict], gps_only: bool = False) -> str:
    """Produce a RadiaCode native .txt format (tab-separated with FILETIME timestamps).

    This exactly matches the format exported by the RadiaCode Android app:

      Track: YYYY-MM-DD HH-MM-SS<TAB><device><TAB> <TAB>EC
      Timestamp<TAB>Time<TAB>Latitude<TAB>Longitude<TAB>Accuracy<TAB>DoseRate<TAB>CountRate<TAB>Comment
      <FILETIME><TAB>YYYY-MM-DD HH:MM:SS<TAB>lat<TAB>lng<TAB>acc<TAB>dose<TAB>cps<TAB> 

    Timestamp: Windows FILETIME (100-nanosecond ticks since 1601-01-01 UTC).
    Time:      UTC datetime string YYYY-MM-DD HH:MM:SS.
    Accuracy:  metres (prefers measured accuracyM; falls back to hdop*5.0).
    Event-only rows (no dose/GPS data) are skipped — they have no meaning in this format.
    If gps_only is True, rows without a valid lat/lng are also dropped.
    """
    sorted_rows = sorted(rows, key=lambda r: r.get("timestampMs", 0))
    if gps_only:
        sorted_rows = [r for r in sorted_rows if _has_gps(r)]

    # Track header: use first row timestamp for the track date.
    if sorted_rows:
        first_ms = sorted_rows[0].get("timestampMs", 0)
        track_dt = datetime.fromtimestamp(first_ms / 1000, tz=timezone.utc)
        track_date_str = track_dt.strftime("%Y-%m-%d %H-%M-%S")
    else:
        track_date_str = datetime.now(tz=timezone.utc).strftime("%Y-%m-%d %H-%M-%S")

    # Device name: derive from the deviceId field on the first row that has one.
    device_name = "Radmap"
    for r in sorted_rows:
        dev = r.get("deviceId")
        if dev and len(dev) >= 6:
            device_name = f"RC-{dev[-6:]}"
            break
        elif dev:
            device_name = dev
            break

    out = io.StringIO()
    out.write(f"Track: {track_date_str}\t{device_name}\t \tEC\n")
    out.write("Timestamp\tTime\tLatitude\tLongitude\tAccuracy\tDoseRate\tCountRate\tComment\n")

    for row in sorted_rows:
        ts_ms = row.get("timestampMs")
        usv   = row.get("uSvPerHour")
        cps   = row.get("cps")
        lat   = row.get("latitude")
        lng   = row.get("longitude")
        hdop  = row.get("hdop")
        acc_m = row.get("accuracyM")

        if ts_ms is None:
            continue
        # Skip event-only rows (GPS_LOST / GPS_REGAINED markers with no dose data).
        if usv is None and cps is None:
            continue

        filetime = _ms_to_filetime(ts_ms)
        time_str = datetime.fromtimestamp(ts_ms / 1000, tz=timezone.utc).strftime("%Y-%m-%d %H:%M:%S")

        if acc_m is not None:
            acc = _fmt_num(acc_m)
        elif hdop is not None:
            acc = _fmt_num(hdop * 5.0)
        else:
            acc = ""

        lat_s  = _fmt_num(lat) if lat is not None and not (lat == 0 and (lng or 0) == 0) else ""
        lng_s  = _fmt_num(lng) if lng is not None and not (lat == 0 and (lng or 0) == 0) else ""
        dose_s = _fmt_num(usv) if usv is not None else ""
        cps_s  = _fmt_num(cps) if cps is not None else ""

        out.write(f"{filetime}\t{time_str}\t{lat_s}\t{lng_s}\t{acc}\t{dose_s}\t{cps_s}\t \n")

    return out.getvalue()


def _split_to_parts(content: str, max_bytes: int, header_line_count: int) -> list[str]:
    """Split newline-delimited content into chunks where each chunk (including
    its header re-attached) fits within max_bytes.  The first header_line_count
    lines are treated as header and prepended to every chunk.

    Returns a list of chunk strings (each already includes the header).
    """
    lines = content.split("\n")
    header_lines = lines[:header_line_count]
    data_lines   = [l for l in lines[header_line_count:] if l]  # skip blank trailing lines
    header_text  = "\n".join(header_lines) + "\n"
    header_bytes = len(header_text.encode("utf-8"))

    parts: list[str] = []
    current: list[str] = []
    current_bytes = header_bytes

    for line in data_lines:
        line_bytes = len((line + "\n").encode("utf-8"))
        if current_bytes + line_bytes > max_bytes and current:
            parts.append(header_text + "\n".join(current) + "\n")
            current = [line]
            current_bytes = header_bytes + line_bytes
        else:
            current.append(line)
            current_bytes += line_bytes

    if current:
        parts.append(header_text + "\n".join(current) + "\n")

    return parts if parts else [content]


def _fetch_all_rows(samples_coll, session_id: str) -> list[dict]:
    return list(samples_coll.find(
        {"sessionId": session_id},
        sort=[("timestampMs", 1)],
        projection={"_id": 0},
    ))


@app.patch("/sessions/{session_id}")
def rename_session(session_id: str, body: RenameBody):
    """Set a human-readable display name for a session.
    The internal sessionId (sample foreign key) is never changed.
    """
    name = body.displayName.strip()
    if not name:
        raise HTTPException(status_code=400, detail="displayName must not be empty")
    result = app.state.sessions.update_one(
        {"sessionId": session_id},
        {"$set": {"displayName": name}},
    )
    if result.matched_count == 0:
        raise HTTPException(status_code=404, detail=f"session {session_id!r} not found")
    log.info("renamed session %s -> displayName=%r", session_id, name)
    return {"sessionId": session_id, "displayName": name}


@app.delete("/sessions/{session_id}")
def delete_session(session_id: str, confirm: str = Query(default="")):
    """Soft-delete a session.  Sets deletedAt/deletedBy; samples are NOT removed.

    Requires confirm=DELETE_CONFIRMED.  The session can be fully restored at any
    time via PATCH /sessions/{id}/restore.  For permanent removal use
    POST /admin/purge/{id} (session must already be soft-deleted).
    """
    if confirm != "DELETE_CONFIRMED":
        raise HTTPException(
            status_code=400,
            detail="Pass ?confirm=DELETE_CONFIRMED to confirm soft-delete.",
        )
    now_ms = int(time.time() * 1000)
    result = app.state.sessions.update_one(
        {"sessionId": session_id, "deletedAt": None},
        {"$set": {"deletedAt": now_ms, "deletedBy": "web-ui"}},
    )
    if result.matched_count == 0:
        existing = app.state.sessions.find_one(
            {"sessionId": session_id}, projection={"deletedAt": 1}
        )
        if not existing:
            raise HTTPException(status_code=404, detail=f"session {session_id!r} not found")
        raise HTTPException(
            status_code=409,
            detail=f"session {session_id!r} is already soft-deleted",
        )
    log.warning("soft-deleted session %s", session_id)
    return {"softDeleted": session_id, "deletedAt": now_ms}


@app.patch("/sessions/{session_id}/restore")
def restore_session(session_id: str):
    """Restore a soft-deleted session.  Clears deletedAt and deletedBy.
    Samples are still in the database untouched — nothing was ever removed.
    """
    result = app.state.sessions.update_one(
        {"sessionId": session_id, "deletedAt": {"$ne": None}},
        {"$unset": {"deletedAt": "", "deletedBy": ""}},
    )
    if result.matched_count == 0:
        existing = app.state.sessions.find_one({"sessionId": session_id})
        if not existing:
            raise HTTPException(status_code=404, detail=f"session {session_id!r} not found")
        raise HTTPException(
            status_code=409,
            detail=f"session {session_id!r} is not soft-deleted; nothing to restore",
        )
    log.info("restored session %s", session_id)
    return {"restored": session_id}


@app.post("/admin/purge/{session_id}")
def purge_session(session_id: str, confirm: str = Query(default="")):
    """Permanently purge a soft-deleted session and ALL its samples.

    Requires confirm=PURGE_CONFIRMED.  The session must already be soft-deleted
    (deletedAt must be set) — this two-step requirement means accidental purges
    require at minimum two separate API calls.
    """
    if confirm != "PURGE_CONFIRMED":
        raise HTTPException(
            status_code=400,
            detail="Pass ?confirm=PURGE_CONFIRMED to confirm permanent purge.",
        )
    existing = app.state.sessions.find_one({"sessionId": session_id})
    if not existing:
        raise HTTPException(status_code=404, detail=f"session {session_id!r} not found")
    if not existing.get("deletedAt"):
        raise HTTPException(
            status_code=409,
            detail=(
                f"session {session_id!r} must be soft-deleted first."
                " Call DELETE /sessions/{id} before purging."
            ),
        )
    app.state.archive.delete_many({"sessionId": session_id})
    samples_del = app.state.samples.delete_many({"sessionId": session_id})
    app.state.sessions.delete_one({"sessionId": session_id})
    log.warning("PURGED session %s (%d samples removed)", session_id, samples_del.deleted_count)
    return {
        "purged":         session_id,
        "samplesRemoved": samples_del.deleted_count,
    }


@app.post("/admin/merge-sessions")
def merge_sessions(body: MergeBody):
    """Merge one or more source sessions into a target session.

    Samples from each sourceId are re-tagged with targetId and bulk-inserted
    into the samples collection (duplicates are skipped via unique index).
    Source sessions + their samples are then removed.

    The target session metadata is recomputed from the merged samples.
    """
    if not body.sourceIds:
        raise HTTPException(status_code=400, detail="sourceIds must not be empty")
    if body.targetId in body.sourceIds:
        raise HTTPException(status_code=400, detail="targetId must not appear in sourceIds")

    samples = app.state.samples
    sessions = app.state.sessions

    try:
        # Ensure target session exists (upsert a skeleton if needed).
        now_ms = int(time.time() * 1000)
        sessions.update_one(
            {"sessionId": body.targetId},
            {"$setOnInsert": {
                "sessionId":     body.targetId,
                "createdMs":     now_ms,
                "lastIngestMs":  now_ms,
                "firstIngestMs": now_ms,
            }},
            upsert=True,
        )

        total_moved = 0
        for src_id in body.sourceIds:
            src_rows = list(samples.find({"sessionId": src_id}, projection={"_id": 0}))
            # Re-tag all rows with targetId.
            for r in src_rows:
                r["sessionId"] = body.targetId
            inserted, _ = _bulk_insert(samples, src_rows)
            total_moved += inserted
            # Delete source samples + session record.
            samples.delete_many({"sessionId": src_id})
            sessions.delete_one({"sessionId": src_id})
            log.info("merge: moved %d rows from %s -> %s", inserted, src_id, body.targetId)

        # Recompute target session metadata.
        agg = list(samples.aggregate([
            {"$match":  {"sessionId": body.targetId, "timestampMs": {"$gte": MIN_VALID_TS_MS}}},
            {"$group":  {
                "_id":       None,
                "count":     {"$sum": 1},
                "firstTsMs": {"$min": "$timestampMs"},
                "lastTsMs":  {"$max": "$timestampMs"},
            }},
        ]))
        if agg:
            r = agg[0]
            sessions.update_one(
                {"sessionId": body.targetId},
                {"$set": {
                    "samples":      r["count"],
                    "firstTsMs":    r["firstTsMs"],
                    "lastTsMs":     r["lastTsMs"],
                    "lastIngestMs": now_ms,
                }},
            )
    except HTTPException:
        raise  # 400 validation errors must stay client errors, not 500s
    except Exception as e:
        log.error("merge-sessions FAILED: %s", _failure(e))
        raise HTTPException(status_code=500, detail=f"internal error: {e}")

    log.info("merge complete: target=%s sources=%s totalMoved=%d",
             body.targetId, body.sourceIds, total_moved)
    return {
        "targetId":   body.targetId,
        "merged":     body.sourceIds,
        "totalMoved": total_moved,
    }


@app.get("/sessions/{session_id}/export")
def export_session(session_id: str, format: str = Query(default="radiacode")):
    """Download session data as a CSV file.

    format=radiacode  — RadiaCode track CSV (compatible with official app / upload sites)
    format=internal   — original firmware schema (timestampMs,uSvPerHour,cps,...)
    """
    rows = _fetch_all_rows(app.state.samples, session_id)
    if not rows:
        raise HTTPException(status_code=404, detail=f"session {session_id!r} not found or empty")

    fmt = format.lower()
    if fmt == "radiacode":
        body = _session_to_radiacode_csv(rows)
        filename = f"{session_id}_radiacode.csv"
    elif fmt == "internal":
        body = _session_to_internal_csv(rows)
        filename = f"{session_id}_internal.csv"
    else:
        raise HTTPException(status_code=400, detail=f"unknown format {format!r}; use radiacode or internal")

    return StreamingResponse(
        iter([body]),
        media_type="text/csv",
        headers={"Content-Disposition": f'attachment; filename="{filename}"'},
    )


@app.post("/sessions/export-bulk")
async def export_bulk(request: Request):
    """Download multiple sessions merged into a single CSV file.

    Body JSON: { "ids": ["id1", "id2", ...], "format": "radiacode" }
    The rows are sorted chronologically across all selected sessions.
    """
    body = await request.json()
    ids    = body.get("ids", [])
    fmt    = body.get("format", "radiacode").lower()

    if not ids:
        raise HTTPException(status_code=400, detail="ids must not be empty")

    all_rows: list[dict] = []
    for sid in ids:
        all_rows.extend(_fetch_all_rows(app.state.samples, sid))

    if not all_rows:
        raise HTTPException(status_code=404, detail="no rows found for provided ids")

    if fmt == "radiacode":
        content  = _session_to_radiacode_csv(all_rows)
        filename = "bulk_export_radiacode.csv"
    elif fmt == "internal":
        content  = _session_to_internal_csv(all_rows)
        filename = "bulk_export_internal.csv"
    else:
        raise HTTPException(status_code=400, detail=f"unknown format {fmt!r}")

    return StreamingResponse(
        iter([content]),
        media_type="text/csv",
        headers={"Content-Disposition": f'attachment; filename="{filename}"'},
    )


@app.post("/admin/recompute-sessions")
def recompute_sessions():
    """Recompute firstTsMs, lastTsMs, and samples for every session from actual
    DB sample data (only counting rows with timestampMs >= MIN_VALID_TS_MS).
    Also purges any sample rows with pre-2020 timestamps.

    Call this once after upgrading the API to clear up sessions that were
    poisoned by millis()-since-boot timestamps from old firmware.
    """
    samples = app.state.samples
    sessions_coll = app.state.sessions

    # 1. Delete all pre-2020 sample rows.
    del_result = samples.delete_many({"timestampMs": {"$lt": MIN_VALID_TS_MS}})
    purged = del_result.deleted_count
    log.info("recompute-sessions: purged %d pre-2020 sample rows", purged)

    # 2. Recompute per-session stats from remaining samples.
    # v0.5.1: explicit $sort before $group so $last is deterministic (without
    # a sort, $last picks whichever document the storage engine yields last,
    # which is undefined). Also write deviceId/trackerId/firmware back to
    # session metadata -- the previous version computed them but discarded.
    pipeline = [
        {"$match": {"timestampMs": {"$gte": MIN_VALID_TS_MS}}},
        {"$sort":  {"sessionId": 1, "timestampMs": 1}},
        {"$group": {
            "_id":       "$sessionId",
            "samples":   {"$sum": 1},
            "firstTsMs": {"$min": "$timestampMs"},
            "lastTsMs":  {"$max": "$timestampMs"},
            "deviceId":  {"$last": "$deviceId"},
            "trackerId": {"$last": "$trackerId"},
            "firmware":  {"$last": "$firmware"},
        }},
    ]
    updated = 0
    for row in samples.aggregate(pipeline, allowDiskUse=True):
        sid = row["_id"]
        update_set = {
            "samples":   row["samples"],
            "firstTsMs": row["firstTsMs"],
            "lastTsMs":  row["lastTsMs"],
        }
        # Only overwrite identity fields when aggregation produced a value;
        # otherwise leave whatever the ingest path wrote (e.g. trackerId
        # from the X-Tracker-Id header may be the only source for sessions
        # with no per-row trackerId).
        if row.get("deviceId"):
            update_set["deviceId"]  = row["deviceId"]
        if row.get("trackerId"):
            update_set["trackerId"] = row["trackerId"]
        if row.get("firmware"):
            update_set["firmware"]  = row["firmware"]
        sessions_coll.update_one(
            {"sessionId": sid},
            {"$set": update_set},
            upsert=False,
        )
        updated += 1
        log.info("recompute-sessions: %s -> samples=%d firstTs=%d lastTs=%d",
                 sid, row["samples"], row["firstTsMs"], row["lastTsMs"])

    return {
        "purgedSampleRows": purged,
        "sessionsUpdated":  updated,
        "minValidTsMs":     MIN_VALID_TS_MS,
    }


@app.post("/admin/backfill-accuracy")
def backfill_accuracy():
    """Fill missing accuracyM <-> hdop pairs on every sample row.

    Uses the canonical UERE rule of thumb: accuracyM = hdop * 5.0.

    Two passes:
      1. Rows that have `hdop` but no `accuracyM` -> compute accuracyM = hdop*5.0,
         tag with accEstimated=true.
      2. Rows that have `accuracyM` but no `hdop` -> compute hdop = accuracyM/5.0,
         tag with hdopEstimated=true.

    Rows that already have both fields are left untouched. Rows that have
    neither (e.g. event marker rows, indoors-no-GPS rows) are also untouched.

    The *Estimated booleans let the viewer / downstream consumers tell
    measured from derived values.
    """
    samples_coll = app.state.samples

    UERE = 5.0  # cfg::GPS_UERE_M in firmware; canonical across the stack.

    # Pass 1: derive accuracyM from hdop.
    res_acc = samples_coll.update_many(
        {
            "hdop":      {"$exists": True, "$ne": None},
            "accuracyM": {"$exists": False},
        },
        [{"$set": {
            "accuracyM":    {"$multiply": ["$hdop", UERE]},
            "accEstimated": True,
        }}],
    )

    # Pass 2: derive hdop from accuracyM.
    res_hdop = samples_coll.update_many(
        {
            "accuracyM": {"$exists": True, "$ne": None},
            "hdop":      {"$exists": False},
        },
        [{"$set": {
            "hdop":          {"$divide": ["$accuracyM", UERE]},
            "hdopEstimated": True,
        }}],
    )

    log.info("backfill-accuracy: accuracyM filled on %d rows, hdop filled on %d rows (UERE=%.1f)",
             res_acc.modified_count, res_hdop.modified_count, UERE)

    return {
        "accuracyMFilled": res_acc.modified_count,
        "hdopFilled":      res_hdop.modified_count,
        "uereMeters":      UERE,
    }


@app.post("/admin/migrate-to-daily-sessions")
def migrate_to_daily_sessions(confirm: str = ""):
    """One-shot migration to the firmware v0.4.0+ day-bucketed schema.

    Re-keys every sample row so its sessionId is the local-eastern
    YYYY-MM-DD string of its timestampMs (using the America/New_York
    timezone, which honors DST automatically). Drops the
    {sessionId,timestampMs} unique index for the duration of the rewrite,
    deduplicates any rows that collide on the new key, recreates the
    unique index, then rebuilds the tracker_sessions metadata collection.

    Idempotent: safe to re-run after a partial failure. Old sessionIds
    that already match `^\\d{4}-\\d{2}-\\d{2}$` are untouched.

    Guard: ?confirm=MIGRATE_CONFIRMED is required.
    """
    if confirm != "MIGRATE_CONFIRMED":
        raise HTTPException(
            status_code=400,
            detail="confirm=MIGRATE_CONFIRMED query parameter required",
        )

    samples       = app.state.samples
    sessions_coll = app.state.sessions

    # 1. Purge anything before 2020 - those rows have no usable date anyway
    #    and would create bogus sessionIds like "1970-01-01".
    pre2020 = samples.delete_many({"timestampMs": {"$lt": MIN_VALID_TS_MS}})
    log.info("migrate: purged %d pre-2020 sample rows", pre2020.deleted_count)

    # 2. Drop the unique index. Updating sessionId in-place would otherwise
    #    fail on every row whose new key collides with an existing row in
    #    a different (old) session - we'll dedupe explicitly in step 4.
    try:
        samples.drop_index("session_ts_unique")
        log.info("migrate: dropped session_ts_unique index")
    except Exception as e:
        log.info("migrate: drop_index skipped (%s)", _failure(e))

    # 3. Rewrite sessionId on every sample using a server-side aggregation
    #    update so we don't pull the whole collection through Python.
    upd = samples.update_many(
        {},
        [
            {
                "$set": {
                    "sessionId": {
                        "$dateToString": {
                            "format":   "%Y-%m-%d",
                            "date":     {"$toDate": "$timestampMs"},
                            "timezone": "America/New_York",
                        }
                    }
                }
            }
        ],
    )
    log.info("migrate: rewrote sessionId on %d sample rows", upd.modified_count)

    # 4. Deduplicate rows that now collide on {sessionId,timestampMs}.
    #    For each duplicate group we keep the first _id and delete the rest.
    dedup_pipeline = [
        {"$group": {
            "_id":  {"sessionId": "$sessionId", "timestampMs": "$timestampMs"},
            "ids":  {"$push": "$_id"},
            "n":    {"$sum": 1},
        }},
        {"$match": {"n": {"$gt": 1}}},
    ]
    removed_dupes = 0
    for grp in samples.aggregate(dedup_pipeline, allowDiskUse=True):
        ids = grp["ids"]
        # keep ids[0], delete the rest
        r = samples.delete_many({"_id": {"$in": ids[1:]}})
        removed_dupes += r.deleted_count
    log.info("migrate: removed %d duplicate sample rows", removed_dupes)

    # 5. Recreate the unique index.
    samples.create_index(
        [("sessionId", 1), ("timestampMs", 1)],
        name="session_ts_unique",
        unique=True,
    )
    log.info("migrate: recreated session_ts_unique index")

    # 6. Drop legacy session metadata documents whose ids don't match the
    #    new YYYY-MM-DD format. The recompute pass below will rebuild them.
    legacy = sessions_coll.delete_many(
        {"sessionId": {"$not": {"$regex": r"^\d{4}-\d{2}-\d{2}$"}}}
    )
    log.info("migrate: dropped %d legacy session metadata rows", legacy.deleted_count)

    # 7. Rebuild tracker_sessions metadata from the now-renamed samples.
    # v0.5.1: explicit $sort so $last is deterministic.
    pipeline = [
        {"$match": {"timestampMs": {"$gte": MIN_VALID_TS_MS}}},
        {"$sort":  {"sessionId": 1, "timestampMs": 1}},
        {"$group": {
            "_id":       "$sessionId",
            "samples":   {"$sum": 1},
            "firstTsMs": {"$min": "$timestampMs"},
            "lastTsMs":  {"$max": "$timestampMs"},
            "deviceId":  {"$last": "$deviceId"},
            "trackerId": {"$last": "$trackerId"},
            "firmware":  {"$last": "$firmware"},
        }},
    ]
    rebuilt = 0
    for row in samples.aggregate(pipeline, allowDiskUse=True):
        sid = row["_id"]
        sessions_coll.update_one(
            {"sessionId": sid},
            {"$set": {
                "sessionId": sid,
                "samples":   row["samples"],
                "firstTsMs": row["firstTsMs"],
                "lastTsMs":  row["lastTsMs"],
                "deviceId":  row.get("deviceId"),
                "trackerId": row.get("trackerId"),
                "firmware":  row.get("firmware"),
            }},
            upsert=True,
        )
        rebuilt += 1
        log.info("migrate: rebuilt session %s samples=%d firstTs=%d lastTs=%d",
                 sid, row["samples"], row["firstTsMs"], row["lastTsMs"])

    return {
        "purgedPre2020":      pre2020.deleted_count,
        "sampleRowsUpdated":  upd.modified_count,
        "duplicatesRemoved":  removed_dupes,
        "legacySessionsDropped": legacy.deleted_count,
        "sessionsRebuilt":    rebuilt,
        "timezone":           "America/New_York",
        "apiVersion":         API_VERSION,
    }


# ---- database stats --------------------------------------------------------

@app.get("/admin/db-stats")
def db_stats():
    """Return storage-level metrics for the radiacode database.

    Sizes are in bytes.  storageSize is the actual on-disk WiredTiger footprint
    (after compression); dataSize is the uncompressed BSON size.
    """
    db = app.state.db
    try:
        dbs = db.command("dbStats")
        ss  = db.command("collStats", "tracker_samples")
        qs  = db.command("collStats", "tracker_sessions")
    except Exception as e:
        raise HTTPException(status_code=503, detail=f"mongo error: {e}")

    avg_sample_bytes = (ss["storageSize"] / ss["count"]) if ss.get("count") else 0

    return {
        "db":              MONGO_DB,
        "dbDataSize":      dbs.get("dataSize", 0),
        "dbStorageSize":   dbs.get("storageSize", 0),
        "dbIndexSize":     dbs.get("indexSize", 0),
        "dbObjects":       dbs.get("objects", 0),
        "samples": {
            "count":        ss.get("count", 0),
            "dataSize":     ss.get("size", 0),
            "storageSize":  ss.get("storageSize", 0),
            "avgDocBytes":  round(avg_sample_bytes, 1),
        },
        "sessions": {
            "count":        qs.get("count", 0),
            "dataSize":     qs.get("size", 0),
            "storageSize":  qs.get("storageSize", 0),
        },
        "backupDir":       BACKUP_DIR,
        "mongodumpAvail":  shutil.which("mongodump") is not None,
        "keepCount":       BACKUP_KEEP_COUNT,
        "lastBackup":      (lambda d: {
            "name":       d.get("name"),
            "tsMs":       d.get("tsMs"),
            "source":     d.get("source"),
            "status":     d.get("status"),
            "sizeBytes":  d.get("sizeBytes"),
            "elapsedSec": d.get("elapsedSec"),
        } if d else None)(
            app.state.backups.find_one(
                {"status": "success"},
                sort=[("tsMs", -1)],
                projection={"_id": 0},
            )
        ),
    }


# ---- backup helpers --------------------------------------------------------

def _backup_path(name: str) -> str:
    """Resolve backup directory safely — rejects path traversal attempts."""
    if "/" in name or "\\" in name or ".." in name or not name:
        raise HTTPException(status_code=400, detail="invalid backup name")
    return os.path.join(BACKUP_DIR, name)


def _dir_size(path: str) -> int:
    """Recursively sum file sizes under a directory."""
    total = 0
    for root, _, files in os.walk(path):
        for f in files:
            try:
                total += os.path.getsize(os.path.join(root, f))
            except OSError:
                pass
    return total


def _record_backup(backups_coll, name: str, ts_ms: int, size_bytes: int,
                   elapsed_sec: float, source: str, status: str) -> None:
    """Upsert a backup telemetry record into tracker_backups."""
    try:
        backups_coll.update_one(
            {"name": name},
            {"$set": {
                "name":       name,
                "tsMs":       ts_ms,
                "sizeBytes":  size_bytes,
                "elapsedSec": elapsed_sec,
                "source":     source,   # "manual" | "cron"
                "status":     status,   # "success" | "failed"
                "scope":      "all",    # full-database dump (no --db filter)
            }},
            upsert=True,
        )
    except Exception as e:
        log.warning("backup: failed to write telemetry to mongo: %s", _failure(e))


def _list_backups():
    os.makedirs(BACKUP_DIR, exist_ok=True)
    entries = []
    for path in sorted(glob.glob(os.path.join(BACKUP_DIR, "*")), reverse=True):
        if not os.path.isdir(path):
            continue
        name = os.path.basename(path)
        total = _dir_size(path)
        ts_ms = None
        try:
            dt = datetime.strptime(name, "%Y-%m-%d_%H-%M-%S")
            ts_ms = int(dt.replace(tzinfo=timezone.utc).timestamp() * 1000)
        except ValueError:
            pass
        entries.append({"name": name, "sizeBytes": total, "tsMs": ts_ms})
    return entries


@app.get("/admin/backups")
def list_backups():
    """List all available mongodump backup snapshots in BACKUP_DIR.

    Each entry is enriched with telemetry from tracker_backups (source,
    status, elapsedSec) when available.  Backups created before telemetry
    was introduced show source='unknown'.
    """
    fs_entries = _list_backups()

    # Enrich with DB telemetry (source, status, elapsed).
    try:
        telem_map = {
            doc["name"]: doc
            for doc in app.state.backups.find(
                {"name": {"$in": [e["name"] for e in fs_entries]}},
                projection={"_id": 0},
            )
        }
    except Exception as e:
        log.warning("list_backups: telemetry fetch failed: %s", _failure(e))
        telem_map = {}

    for entry in fs_entries:
        telem = telem_map.get(entry["name"])
        if telem:
            entry["source"]     = telem.get("source", "unknown")
            entry["status"]     = telem.get("status", "success")
            entry["elapsedSec"] = telem.get("elapsedSec")
        else:
            # Pre-telemetry backup — directory exists but no DB record.
            entry["source"]     = "unknown"
            entry["status"]     = "success"
            entry["elapsedSec"] = None

    return {
        "backupDir":      BACKUP_DIR,
        "backups":        fs_entries,
        "mongodumpAvail": shutil.which("mongodump") is not None,
        "keepCount":      BACKUP_KEEP_COUNT,
    }


@app.post("/admin/backup")
def create_backup(source: str = Query(default="manual")):
    """Trigger a mongodump snapshot of ALL databases.

    Dumps every non-local database (radiacode, admin, etc.) to
    BACKUP_DIR/<YYYY-MM-DD_HH-MM-SS>/ with gzip compression.

    ?source=manual (default) — triggered from the web UI
    ?source=cron             — triggered by the weekly cron job

    Each attempt is recorded in tracker_backups for audit/telemetry.
    """
    # Sanitise source to a known value.
    if source not in ("manual", "cron"):
        source = "manual"

    if not shutil.which("mongodump"):
        raise HTTPException(status_code=501, detail="mongodump is not installed in this container")

    ts_name = datetime.now(tz=timezone.utc).strftime("%Y-%m-%d_%H-%M-%S")
    dest    = os.path.join(BACKUP_DIR, ts_name)
    ts_ms   = int(time.time() * 1000)
    os.makedirs(BACKUP_DIR, exist_ok=True)

    # No --db flag — dumps ALL databases (radiacode, admin, ...) excluding local.
    cmd = [
        "mongodump",
        f"--uri={MONGO_URI}",
        f"--out={dest}",
        "--gzip",
    ]
    log.info("backup: starting full mongodump (source=%s) -> %s", source, dest)
    t0 = time.monotonic()
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        shutil.rmtree(dest, ignore_errors=True)
        _record_backup(app.state.backups, ts_name, ts_ms, 0, 300.0, source, "failed")
        raise HTTPException(status_code=504, detail="mongodump timed out after 300s")

    elapsed = round(time.monotonic() - t0, 2)

    if result.returncode != 0:
        shutil.rmtree(dest, ignore_errors=True)
        log.error("backup failed source=%s exit=%d", source, result.returncode)
        _record_backup(app.state.backups, ts_name, ts_ms, 0, elapsed, source, "failed")
        raise HTTPException(status_code=500, detail=f"mongodump failed: {result.stderr[:400]}")

    total = _dir_size(dest)
    _record_backup(app.state.backups, ts_name, ts_ms, total, elapsed, source, "success")
    log.info("backup: completed %s source=%s in %.2fs size=%d bytes",
             ts_name, source, elapsed, total)
    return {
        "backup":     ts_name,
        "sizeBytes":  total,
        "elapsedSec": elapsed,
        "source":     source,
        "dest":       dest,
    }


@app.delete("/admin/backup/{backup_name}")
def delete_backup(backup_name: str, confirm: str = Query(default="")):
    """Permanently delete a backup directory.  Requires confirm=DELETE_CONFIRMED."""
    if confirm != "DELETE_CONFIRMED":
        raise HTTPException(status_code=400,
                            detail="Pass ?confirm=DELETE_CONFIRMED to confirm deletion.")
    path = _backup_path(backup_name)
    if not os.path.isdir(path):
        raise HTTPException(status_code=404, detail=f"backup {backup_name!r} not found")
    shutil.rmtree(path)
    log.warning("DELETED backup %s", path)
    return {"deleted": backup_name}


@app.post("/admin/restore/{backup_name}")
def restore_backup(backup_name: str, confirm: str = Query(default="")):
    """Restore a full mongodump backup (ALL databases).

    WARNING: uses --drop which drops each collection before restoring.  This
    DESTROYS all current data in every database in the dump.
    Requires confirm=RESTORE_CONFIRMED.
    """
    if confirm != "RESTORE_CONFIRMED":
        raise HTTPException(status_code=400,
                            detail="Pass ?confirm=RESTORE_CONFIRMED to confirm restore.")
    if not shutil.which("mongorestore"):
        raise HTTPException(status_code=501, detail="mongorestore is not installed")

    path = _backup_path(backup_name)
    if not os.path.isdir(path):
        raise HTTPException(status_code=404, detail=f"backup {backup_name!r} not found")

    # Restore from the backup root — mongorestore recurses into per-db subdirectories.
    # No --db flag so every database in the dump is restored.
    cmd = [
        "mongorestore",
        f"--uri={MONGO_URI}",
        "--drop",    # drop existing collections before restore
        "--gzip",
        path,
    ]
    log.warning("restore: starting full mongorestore from %s (--drop)", path)
    t0 = time.monotonic()
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=300)
    except subprocess.TimeoutExpired:
        raise HTTPException(status_code=504, detail="mongorestore timed out after 300s")

    elapsed = round(time.monotonic() - t0, 2)
    if result.returncode != 0:
        log.error("restore failed exit=%d", result.returncode)
        raise HTTPException(status_code=500, detail=f"mongorestore failed: {result.stderr[:400]}")

    log.warning("restore: completed from %s in %.2fs", backup_name, elapsed)
    return {
        "restored":   backup_name,
        "elapsedSec": elapsed,
        "stdout":     result.stdout[-500:] if result.stdout else "",
    }


@app.get("/sessions/{session_id}/uploads")
def session_uploads(session_id: str, limit: int = 100):
    """Return the upload history for a session, newest first.

    Each document records one POST /ingest/csv call: timestamp, payload size,
    row counts (seen/accepted/rejected/inserted/duplicate), client IP,
    authenticated username, firmware version, and processing duration.
    """
    cur = app.state.uploads.find(
        {"sessionId": session_id},
        sort=[("receivedAt", -1)],
        limit=limit,
        projection={"_id": 0},
    )
    return list(cur)


@app.get("/admin/daily-stats")
def admin_daily_stats(days: int = 90, tz: str = "America/New_York"):
    """Return per-day upload activity aggregated from tracker_uploads, oldest first.

    Each entry: {date, uploads, rowsInserted, rowsRejected}.
    Date is localised to the requested timezone (default America/New_York), YYYY-MM-DD.
    Only the most recent `days` days of data are returned (default 90).
    """
    cutoff_ms = int((time.time() - days * 86400) * 1000)
    pipeline = [
        {"$match": {"receivedAt": {"$gte": cutoff_ms}}},
        {"$project": {
            "date": {"$dateToString": {
                "format":   "%Y-%m-%d",
                "date":     {"$toDate": "$receivedAt"},
                "timezone": tz,
            }},
            "rowsInserted": 1,
            "rowsRejected": 1,
        }},
        {"$group": {
            "_id":          "$date",
            "uploads":      {"$sum": 1},
            "rowsInserted": {"$sum": "$rowsInserted"},
            "rowsRejected": {"$sum": "$rowsRejected"},
        }},
        {"$sort": {"_id": 1}},
        {"$project": {
            "_id":          0,
            "date":         "$_id",
            "uploads":      1,
            "rowsInserted": 1,
            "rowsRejected": 1,
        }},
    ]
    return list(app.state.uploads.aggregate(pipeline))


def _checked_chunk(body, digest, tracker, docs, rejected, archive=False):
    """Only the opt-in receipt protocol enforces the complete tracker schema."""
    if not tracker or not hmac.compare_digest(hashlib.sha256(body).hexdigest(), digest):
        raise HTTPException(400, "missing tracker or digest mismatch")
    if rejected or not body.endswith(b"\n") or b"\x00" in body:
        raise HTTPException(422, "rejected rows or incomplete chunk")
    try:
        lines = body.decode("utf-8").splitlines()
    except UnicodeDecodeError as exc:
        raise HTTPException(422, "invalid UTF-8") from exc
    header = ("timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,"
              "speedKph,bearingDeg,altitudeM,hdop,event,accuracyM")
    if lines and lines[0] == header:
        lines = lines[1:]
    if len(lines) != len(docs):
        raise HTTPException(422, "unexpected row count")
    stamps = set()
    for line, doc in zip(lines, docs):
        cols = line.split(",")
        ts = doc["timestampMs"]
        if (len(cols) != 12 or not cols[0].isdigit() or (ts in stamps and not archive)
                or ts > int(time.time() * 1000) + 86400000
                or not doc.get("deviceId")):
            raise HTTPException(422, "invalid or repeated sample identity")
        stamps.add(ts)
        event = doc.get("event")
        if event:
            if event not in ("GPS_LOST", "GPS_REGAINED") or any(cols[1:5] + cols[6:10] + cols[11:]):
                raise HTTPException(422, "invalid transition")
        elif (any(doc.get(k) is None for k in ("latitude", "longitude", "uSvPerHour", "cps"))
              or abs(doc["latitude"]) > 90 or abs(doc["longitude"]) > 180):
            raise HTTPException(422, "invalid observation")
        for i in (1, 2, 3, 4, 6, 7, 8, 9, 11):
            if cols[i]:
                value = _safe_float(cols[i])
                if value is None or not _math.isfinite(value):
                    raise HTTPException(422, "invalid number")


def _compare_rows(collection, session, docs, *, allow_missing=False):
    # Preserve all occurrences, including a GPS transition and sample at one ms.
    expected = list({doc["timestampMs"] for doc in docs})
    stored = {row["timestampMs"]: row for row in collection.find(
        {"sessionId": session, "timestampMs": {"$in": expected}})}
    conflicts = []
    for index, source in enumerate(docs):
        row = stored.get(source["timestampMs"])
        if row is None:
            if allow_missing:
                continue
            raise HTTPException(503, "unconfirmed rows")
        if any(row.get(k) != source.get(k) for k in
               ("trackerId", "deviceId", "uSvPerHour", "cps", "latitude", "longitude",
                "speedKph", "bearingDeg", "altitudeM", "hdop", "accuracyM", "event", "loc")):
            conflicts.append(index)
    return conflicts


def _file_context(headers, session, tracker, offset, body):
    file_hash = headers.get("x-file-sha256", "")
    length = headers.get("x-file-bytes", "")
    if (not tracker or not re.fullmatch("[0-9a-f]{64}", file_hash)
            or not re.fullmatch("[1-9][0-9]{0,7}", length) or offset is None):
        raise HTTPException(400, "invalid file envelope")
    length = int(length)
    if length > 16*1024*1024 or not body or len(body) > 32768:
        raise HTTPException(413, "file or chunk too large")
    transfer = hashlib.sha256(f"{session}\0{tracker}\0{file_hash}\0{length}".encode()).hexdigest()
    return dict(transfer=transfer, fileSHA256=file_hash, fileBytes=length,
                trackerId=tracker, sessionId=session)


def _cursor(ctx):
    # Repeat the final chunk on lost final ACK so the file is reverified.
    cursor = 0
    for part in app.state.archive.find({"transfer": ctx["transfer"]},
                                       {"offset": 1, "end": 1}).sort("offset", 1):
        if part["offset"] != cursor or part["end"] >= ctx["fileBytes"]:
            break
        cursor = part["end"]
    return cursor


def _check_position(ctx, offset, body, digest):
    end = offset + len(body)
    coll = app.state.archive
    key = {"transfer": ctx["transfer"]}
    if end > ctx["fileBytes"] or (offset and not coll.find_one({**key, "end": offset}, {"_id": 1})):
        raise HTTPException(409, "missing predecessor or invalid length")
    old = coll.find_one({**key, "offset": offset})
    if old and (old["digest"] != digest or old["data"] != body):
        raise HTTPException(409, "different chunk at committed offset")


def _archive(ctx, offset, body, digest, conflicts, docs):
    # Metadata and canonical rows have already been written.
    # The append-only chunk is the commit point. A dropped reply is safe to replay.
    coll = app.state.archive
    key = {"transfer": ctx["transfer"], "offset": offset}
    end = offset + len(body)
    record = {**ctx, **key, "end": end, "data": body, "digest": digest,
              "receivedAt": int(time.time()*1000), "requestId": _request_id.get(),
              "conflicts": len(conflicts), "conflictRows": conflicts,
              "rows": len(docs)}
    coll.update_one(key, {"$setOnInsert": record}, upsert=True)
    stored = coll.find_one(key)
    if not stored or stored["data"] != body or stored["end"] != end:
        raise HTTPException(503, "archive readback failed")
    headers = {"X-Tracker-Protocol": ARCHIVE, "X-Tracker-Receipt": digest,
               "X-Tracker-Review": str(stored["conflicts"])}
    if end == ctx["fileBytes"]:
        checksum = hashlib.sha256()
        pos = reviews = rows = 0
        for part in coll.find({"transfer": ctx["transfer"]}).sort("offset", 1):
            if part["offset"] != pos:
                raise HTTPException(409, "archive gap")
            checksum.update(part["data"])
            pos += len(part["data"])
            reviews += part["conflicts"]
            rows += part["rows"]
        if pos != end or checksum.hexdigest() != ctx["fileSHA256"]:
            raise HTTPException(409, "whole file mismatch")
        coll.update_one(key, {"$set": {"verified": True, "fileConflicts": reviews,
                                       "fileRows": rows}})
        headers.update({"X-File-Receipt": ctx["fileSHA256"], "X-Tracker-Review": str(reviews)})
        log.info("file_verified hash=%s bytes=%d rows=%d review=%d",
                 ctx["fileSHA256"], end, rows, reviews)
    return headers


@app.get("/delivery/{digest}")
def delivery_proof(digest: str):
    """Re-read the archive for a known digest. Never return GPS or raw bytes."""
    if not re.fullmatch("[0-9a-f]{64}", digest):
        raise HTTPException(400, "invalid digest")
    coll = app.state.archive
    final = coll.find_one({"fileSHA256": digest, "verified": True})
    if not final:
        raise HTTPException(404, "no completed transfer")
    checksum = hashlib.sha256()
    pos = rows = review = 0
    for part in coll.find({"transfer": final["transfer"]}).sort("offset", 1):
        if part["offset"] != pos:
            raise HTTPException(409, "archive gap")
        checksum.update(part["data"])
        pos += len(part["data"])
        rows += part["rows"]
        review += part["conflicts"]
    if pos != final["fileBytes"] or checksum.hexdigest() != digest:
        raise HTTPException(409, "archive mismatch")
    return JSONResponse({"sha256": digest, "bytes": pos, "rows": rows, "review": review},
                        headers={"Cache-Control": "no-store"})


@app.post("/ingest/csv")
async def ingest_csv(
    request: Request,
    x_session_id: str = Header(..., alias="X-Session-Id"),
    x_device_id:  str | None = Header(None, alias="X-Device-Id"),
    x_tracker_id: str | None = Header(None, alias="X-Tracker-Id"),
    x_firmware:   str | None = Header(None, alias="X-Firmware"),
):
    _t0          = time.monotonic()
    client_ip    = request.client.host if request.client else ""
    username     = _extract_basic_auth_user(request.headers.get("authorization", ""))
    digest = request.headers.get("x-tracker-sha256")
    if (x_firmware or "").startswith("3.") and not digest:
        raise HTTPException(400, "tracker digest required")
    if digest is not None and (len(digest) != 64 or not digest.isascii()):
        raise HTTPException(400, "invalid digest")
    body = bytearray()
    async for block in request.stream():
        if len(body) + len(block) > MAX_BODY_BYTES:
            raise HTTPException(413, "body too large")
        body.extend(block)
    body = bytes(body)
    if not body:
        raise HTTPException(status_code=400, detail="empty body")
    if len(body) > MAX_BODY_BYTES:
        raise HTTPException(status_code=413, detail=f"body > {MAX_BODY_BYTES} bytes")

    raw_offset = request.headers.get("x-tracker-offset", "")
    offset = int(raw_offset) if re.fullmatch(r"[0-9]{1,10}", raw_offset) else None
    log.info("ingest_begin fw=%s bytes=%d offset=%s hash=%s",
             (x_firmware or "-")[:32], len(body), offset, hashlib.sha256(body).hexdigest()[:12])
    protocol = request.headers.get("x-tracker-protocol")
    if (protocol and protocol != ARCHIVE) or (x_firmware == "3.0-rc3" and protocol != ARCHIVE):
        raise HTTPException(400, "file protocol required")
    ctx = None
    stage = "envelope"
    try:
        if protocol:
            ctx = _file_context(request.headers, x_session_id, x_tracker_id, offset, body)
            if not digest or hashlib.sha256(body).hexdigest() != digest:
                raise HTTPException(400, "missing or mismatched digest")
            if request.headers.get("x-tracker-probe") == "1":
                if offset != 0 or body != b"?":
                    raise HTTPException(400, "invalid probe")
                return JSONResponse({"protocol": ARCHIVE}, headers={
                    "X-Tracker-Protocol": ARCHIVE, "X-Tracker-Next": str(_cursor(ctx))})
            _check_position(ctx, offset, body, digest)
        stage = "parse"
        text = body.decode("utf-8", errors="replace")
        docs, rejected = _parse_csv(text, x_session_id, x_device_id, x_tracker_id, x_firmware)

        receipt = {}
        if digest is not None:
            stage = "validate"
            _checked_chunk(body, digest, x_tracker_id, docs, rejected, bool(ctx))
            receipt = {"X-Tracker-Receipt": digest}

        if not docs and rejected > 0:
            log.error("ingest sessionId=%s ALL %d rows rejected (pre-2020 timestamps); "
                      "old firmware artifact -- not inserting", x_session_id, rejected)
            raise HTTPException(
                status_code=400,
                detail=f"All {rejected} rows have pre-2020 timestamps (old firmware artifact). "
                       "Flash updated firmware to stop recording millis()-since-boot as timestamps.",
            )
        if not docs and rejected == 0:
            # Header-only upload accepted: valid request with no data rows
            # (e.g., a day file that was created but had zero GPS samples).
            # This prevents the device from looping forever on a stuck 107-byte file.
            if ctx:
                if offset or len(body) != ctx["fileBytes"]:
                    raise HTTPException(422, "header without data")
                receipt = _archive(ctx, offset, body, digest, [], [])
            log.info("ingest sessionId=%s header-only upload (0 data rows)", x_session_id)
            return JSONResponse(
                content={
                    "sessionId": x_session_id,
                    "received": 0,
                    "valid": 0,
                    "rejected": 0,
                    "inserted": 0,
                    "duplicates": 0,
                    "firstTsMs": 0,
                    "lastTsMs": 0,
                },
                status_code=200, headers=receipt,
            )
        if not docs:
            raise HTTPException(status_code=400, detail="no parseable rows")

        if digest and not ctx and _compare_rows(app.state.samples, x_session_id, docs, allow_missing=True):
            raise HTTPException(409, "conflicting stored sample")
        stage = "insert"
        # Ordered first occurrence wins inside a chunk, even with unordered Mongo writes.
        unique = {}
        for doc in docs:
            unique.setdefault(doc["timestampMs"], doc)
        inserted, duplicates = _bulk_insert(app.state.samples, list(unique.values()) if ctx else docs)
        conflicts = []
        if digest is not None:
            stage = "confirm"
            conflicts = _compare_rows(app.state.samples, x_session_id, docs)
            if conflicts and not ctx:
                raise HTTPException(409, "conflicting stored sample")
            if conflicts:
                log.warning("conflict_preserve rows=%d firstIndex=%d", len(conflicts), conflicts[0])
            duplicates = len(docs) - inserted - len(conflicts)

        now_ms = int(time.time() * 1000)
        # first_ts/last_ts computed ONLY from the validated (>= MIN_VALID_TS_MS) docs.
        # This is critical: using $min on raw rows lets one bad row permanently
        # corrupt firstTsMs for the session.
        first_ts = min(d["timestampMs"] for d in docs)
        last_ts  = max(d["timestampMs"] for d in docs)

        # v0.5.1: derive deviceId from CSV row data, not just the X-Device-Id header.
        # Firmware never sends that header -- it embeds the RadiaCode MAC in row
        # column 6 -- so the session-metadata deviceId was always null. Pick the
        # last non-empty value (rows are in timestamp order within the upload).
        derived_device_id = x_device_id
        for d in reversed(docs):
            v = d.get("deviceId")
            if v:
                derived_device_id = v
                break

        # Upsert session metadata.  Use $min/$max only over valid timestamps.
        # NOTE: firstTsMs uses $min which means a subsequent upload with a smaller
        # but still-valid timestamp is fine (correct early boundary).  But we
        # must never let pre-2020 values reach here -- filtered above.
        stage = "metadata"
        # Never increment a counter for a partially committed retry. The indexed
        # count also repairs a stale session left by a previous mixed 409.
        counts = {"samples": app.state.samples.count_documents({"sessionId": x_session_id})} if digest else {}
        app.state.sessions.update_one(
            {"sessionId": x_session_id},
            {
                "$set": {
                    "sessionId":     x_session_id,
                    "deviceId":      derived_device_id,
                    "trackerId":     x_tracker_id,
                    "firmware":      x_firmware,
                    "lastIngestMs":  now_ms,
                },
                "$min": {"firstTsMs": first_ts, "firstIngestMs": now_ms},
                "$max": {"lastTsMs": last_ts, **counts},
                "$inc": {"uploads": 1, **({} if digest else {"samples": inserted})},
                "$setOnInsert": {"createdMs": now_ms},
            },
            upsert=True,
        )

        log.info(
            "ingest_rows sessionId=%s received=%d valid=%d rejected=%d inserted=%d dup=%d "
            "firstTsMs=%d lastTsMs=%d ip=%s user=%s durationMs=%d",
            x_session_id, len(docs) + rejected, len(docs), rejected,
            inserted, duplicates, first_ts, last_ts, client_ip, username or "(none)",
            int((time.monotonic() - _t0) * 1000),
        )

        # Record one document per upload call for the upload-history UI.
        stage = "history"
        if ctx:
            stage = "archive"
            receipt = _archive(ctx, offset, body, digest, conflicts, docs)
            stage = "history"
        app.state.uploads.insert_one({
            "fileSHA256": ctx["fileSHA256"] if ctx else None,
            "fileVerified": "X-File-Receipt" in receipt,
            "rowsForReview": len(conflicts),
            "requestId": _request_id.get(),
            "offsetBytes": offset,
            "sessionId":    x_session_id,
            "receivedAt":   now_ms,
            "clientIp":     client_ip,
            "username":     username,
            "payloadBytes": len(body),
            "trackerId":    x_tracker_id,
            "firmware":     x_firmware,
            "rowsSeen":     len(docs) + rejected,
            "rowsAccepted": len(docs),
            "rowsRejected": rejected,
            "rowsInserted": inserted,
            "rowsDuplicate": duplicates,
            "durationMs":   int((time.monotonic() - _t0) * 1000),
            "httpStatus":   200,
            "chunkSHA256":  digest,
        })

        log.info("ingest_committed receipt=%d inserted=%d duplicates=%d ms=%.1f",
                 bool(receipt), inserted, duplicates, (time.monotonic()-_t0)*1000)
        return JSONResponse({
            "sessionId":   x_session_id,
            "received":    len(docs) + rejected,
            "valid":       len(docs),
            "rejected":    rejected,
            "inserted":    inserted,
            "duplicates":  duplicates,
            "forReview": len(conflicts),
            "firstTsMs":   first_ts,
            "lastTsMs":    last_ts,
        }, headers=receipt)
    except HTTPException as exc:
        log.warning("ingest_rejected stage=%s status=%d", stage, exc.status_code)
        raise  # 400/413 payload errors must stay client errors, not 500s
    except Exception as _e:
        log.error("ingest_failed stage=%s cause=%s", stage, _failure(_e))
        raise HTTPException(status_code=500, detail="ingest failed, see X-Request-ID") from None


@app.post("/ingest/csv-merge")
async def ingest_csv_merge(
    request: Request,
    x_session_id: str = Header(..., alias="X-Session-Id"),
    x_device_id:  str | None = Header(None, alias="X-Device-Id"),
    x_tracker_id: str | None = Header(None, alias="X-Tracker-Id"),
    x_firmware:   str | None = Header(None, alias="X-Firmware"),
):
    """Like /ingest/csv, but performs an UPSERT-MERGE on the
    (sessionId, timestampMs) key instead of insert-or-skip. New columns
    in the CSV are $set onto matching existing docs, so re-ingesting an
    expanded version of historical data (e.g. RadiaCode track files now
    including accuracyM) backfills the new field rather than dropping it.

    Identity fields (sessionId, timestampMs, deviceId, trackerId, firmware,
    loc) are only written on insert -- they are never overwritten on an
    existing doc.

    The firmware uploader should NOT use this endpoint -- it's an admin
    path for one-shot enrichment runs.
    """
    body = await request.body()
    if not body:
        raise HTTPException(status_code=400, detail="empty body")
    if len(body) > MAX_BODY_BYTES:
        raise HTTPException(status_code=413, detail=f"body > {MAX_BODY_BYTES} bytes")

    log.info("ingest-merge sessionId=%s tracker=%s firmware=%s bodyBytes=%d",
             x_session_id, x_tracker_id, x_firmware, len(body))

    try:
        text = body.decode("utf-8", errors="replace")
        docs, rejected = _parse_csv(text, x_session_id, x_device_id, x_tracker_id, x_firmware)
        if not docs and rejected == 0:
            # Header-only upload: valid request with no data rows.
            log.info("ingest-merge sessionId=%s header-only upload (0 data rows)", x_session_id)
            return JSONResponse({
                "sessionId":  x_session_id,
                "valid":      0,
                "rejected":   0,
                "inserted":   0,
                "modified":   0,
                "unchanged":  0,
            })
        if not docs:
            raise HTTPException(status_code=400, detail="no parseable rows")

        inserted, modified, unchanged = _bulk_upsert_merge(app.state.samples, docs)
    except HTTPException:
        raise  # 400 payload errors must stay client errors, not 500s
    except Exception as e:
        log.error("ingest-merge FAILED: %s", _failure(e))
        raise HTTPException(status_code=500, detail=f"internal error: {e}")

    log.info("ingest-merge OK sessionId=%s valid=%d inserted=%d modified=%d unchanged=%d rejected=%d",
             x_session_id, len(docs), inserted, modified, unchanged, rejected)
    return JSONResponse({
        "sessionId":  x_session_id,
        "valid":      len(docs),
        "rejected":   rejected,
        "inserted":   inserted,
        "modified":   modified,
        "unchanged":  unchanged,
    })


# ---- time-range export endpoints ------------------------------------------

@app.get("/export/time-range/preview")
def export_time_range_preview(startMs: int, endMs: int, gpsOnly: bool = False):
    """Return row count and size estimate for a time-range export without fetching data.

    Useful for the frontend to show the user what they'll get before committing
    to the download.  Uses count_documents (fast index scan) rather than fetching rows.
    """
    if startMs >= endMs:
        raise HTTPException(status_code=400, detail="startMs must be < endMs")

    query: dict = {"timestampMs": {"$gte": startMs, "$lte": endMs}}
    if gpsOnly:
        # Only count rows that have a real GPS fix (non-null, non-zero lat+lng).
        query["latitude"]  = {"$exists": True, "$nin": [None, 0.0]}
        query["longitude"] = {"$exists": True, "$nin": [None, 0.0]}

    count = app.state.samples.count_documents(query)

    # Rough byte estimate: ~90 bytes per row for radiacode_txt, ~75 for CSV.
    # Use the larger estimate so we don't surprise users with an unexpected zip.
    est_bytes = count * 90
    max_bytes = 9 * 1024 * 1024  # 9 MB
    # Ceiling division for number of files.
    est_files = max(1, (est_bytes + max_bytes - 1) // max_bytes)

    return {
        "startMs":        startMs,
        "endMs":          endMs,
        "rowCount":       count,
        "estimatedBytes": est_bytes,
        "estimatedMB":    round(est_bytes / (1024 * 1024), 2),
        "estimatedFiles": est_files,
    }


@app.post("/export/time-range")
async def export_time_range(request: Request):
    """Export all samples within a time window, auto-splitting into a ZIP when
    any single file would exceed maxBytesPerFile (default 9 MB).

    Request body (JSON):
        startMs          int   Unix epoch ms, inclusive
        endMs            int   Unix epoch ms, inclusive
        format           str   radiacode_txt | radiacode | internal
        maxBytesPerFile  int   optional, default 9437184 (9 MB)

    Response:
        text/plain       — single .txt file when format=radiacode_txt and data <= limit
        text/csv         — single .csv file when format=radiacode|internal and data <= limit
        application/zip  — ZIP archive with multiple part files when data > limit
    """
    body = await request.json()
    start_ms  = body.get("startMs")
    end_ms    = body.get("endMs")
    fmt       = body.get("format", "radiacode_txt").lower()
    max_bytes = int(body.get("maxBytesPerFile", 9 * 1024 * 1024))
    ui_label  = body.get("label", "")  # optional human-readable range name for filename
    gps_only  = bool(body.get("gpsOnly", False))

    if start_ms is None or end_ms is None:
        raise HTTPException(status_code=400, detail="startMs and endMs are required")
    if start_ms >= end_ms:
        raise HTTPException(status_code=400, detail="startMs must be < endMs")
    if fmt not in ("radiacode_txt", "radiacode_trk", "radiacode", "internal"):
        raise HTTPException(status_code=400,
                            detail=f"unknown format {fmt!r}; use radiacode_txt, radiacode_trk, radiacode, or internal")

    # Hard cap: fetch at most EXPORT_MAX_ROWS + 1 so a wide range cannot
    # exhaust container memory (rows + content string + zip all live in RAM).
    rows = list(app.state.samples.find(
        {"timestampMs": {"$gte": start_ms, "$lte": end_ms}},
        sort=[("timestampMs", 1)],
        projection={"_id": 0},
        limit=EXPORT_MAX_ROWS + 1,
    ))
    if len(rows) > EXPORT_MAX_ROWS:
        raise HTTPException(
            status_code=413,
            detail=f"range contains more than {EXPORT_MAX_ROWS} rows; "
                   "narrow the window (check /export/time-range/preview first)",
        )

    # Filter to GPS-locked rows client-requested (or always for radiacode_txt/radiacode_trk
    # which require coordinates to be meaningful).
    if gps_only or fmt in ("radiacode_txt", "radiacode_trk"):
        rows = [r for r in rows if _has_gps(r) and r.get("uSvPerHour") is not None]

    if not rows:
        raise HTTPException(status_code=404,
                            detail="no data found in the specified time range")

    # Date range label for filenames — always include the actual dates so the file
    # is self-describing regardless of which preset the user picked.
    start_dt_str = datetime.fromtimestamp(start_ms / 1000, tz=timezone.utc).strftime("%Y-%m-%d")
    end_dt_str   = datetime.fromtimestamp(end_ms   / 1000, tz=timezone.utc).strftime("%Y-%m-%d")
    import re as _re
    if start_dt_str == end_dt_str:
        date_slug = start_dt_str          # single day: just one date
    else:
        date_slug = f"{start_dt_str}_to_{end_dt_str}"
    range_label = date_slug               # e.g. "2026-05-01_to_2026-05-31"
    # Format suffix keeps the filename unambiguous when format != file extension.
    fmt_slug_map = {"radiacode_txt": "radiacode", "radiacode_trk": "radiacode", "radiacode": "radiacode-csv", "internal": "internal-csv"}
    fmt_slug = fmt_slug_map.get(fmt, fmt)

    log.info("export/time-range: %d rows, format=%s, range=%s", len(rows), fmt, range_label)

    # Generate the full export content.
    if fmt == "radiacode_txt":
        content      = _session_to_radiacode_txt(rows, gps_only=True)
        ext          = "txt"
        mime         = "text/plain"
        header_lines = 2  # "Track: ..." + column header
    elif fmt == "radiacode_trk":
        content      = _session_to_radiacode_txt(rows, gps_only=True)
        ext          = "rctrk"
        mime         = "text/plain"
        header_lines = 2  # "Track: ..." + column header
    elif fmt == "radiacode":
        content      = _session_to_radiacode_csv(rows)
        ext          = "csv"
        mime         = "text/csv"
        header_lines = 1
    else:  # internal
        content      = _session_to_internal_csv(rows)
        ext          = "csv"
        mime         = "text/csv"
        header_lines = 1

    content_bytes = content.encode("utf-8")

    if len(content_bytes) <= max_bytes:
        # Single file — stream directly.
        filename = f"radmap_{range_label}_{fmt_slug}.{ext}"
        return StreamingResponse(
            iter([content_bytes]),
            media_type=mime,
            headers={"Content-Disposition": f'attachment; filename="{filename}"'},
        )

    # Multiple files needed — split at row boundaries and ZIP them.
    parts = _split_to_parts(content, max_bytes, header_lines)
    zip_buf = io.BytesIO()
    with zipfile.ZipFile(zip_buf, "w", zipfile.ZIP_DEFLATED) as zf:
        for i, part_text in enumerate(parts, start=1):
            fname = f"radmap_{range_label}_{fmt_slug}_part{i:02d}.{ext}"
            zf.writestr(fname, part_text.encode("utf-8"))

    zip_bytes    = zip_buf.getvalue()
    zip_filename = f"radmap_{range_label}_{fmt_slug}_{len(parts)}parts.zip"
    log.info("export/time-range: split into %d parts, zip size=%d bytes",
             len(parts), len(zip_bytes))

    return StreamingResponse(
        iter([zip_bytes]),
        media_type="application/zip",
        headers={"Content-Disposition": f'attachment; filename="{zip_filename}"'},
    )


# ===========================================================================
# Explorer: Missions CRUD
# ===========================================================================

class MissionCreate(BaseModel):
    name: str
    polygon: dict          # GeoJSON Polygon
    centroid: list         # [lng, lat]
    areaKm2: float = 0.0
    score: float = 0.0
    notes: str = ""


class MissionUpdate(BaseModel):
    name: str | None = None
    status: str | None = None   # planning | active | complete | abandoned
    notes: str | None = None
    polygon: dict | None = None


@app.get("/missions")
def list_missions(status: str | None = Query(default=None)):
    """List all exploration missions, newest first."""
    filt: dict = {}
    if status:
        filt["status"] = status
    cur = app.state.missions.find(filt, projection={"_id": 0},
                                   sort=[("createdAt", -1)])
    return list(cur)


@app.post("/missions", status_code=201)
def create_mission(body: MissionCreate):
    """Create a new exploration mission from a committed zone."""
    now_ms = int(time.time() * 1000)
    doc = {
        "missionId":   str(uuid.uuid4()),
        "name":        body.name.strip() or "Untitled Mission",
        "status":      "planning",
        "polygon":     body.polygon,
        "centroid":    body.centroid,
        "areaKm2":     body.areaKm2,
        "score":       body.score,
        "notes":       body.notes,
        "createdAt":   now_ms,
        "activatedAt": None,
        "completedAt": None,
    }
    app.state.missions.insert_one(doc)
    doc.pop("_id", None)
    log.info("mission created: %s [%s]", doc["missionId"], doc["name"])
    return doc


@app.patch("/missions/{mission_id}")
def update_mission(mission_id: str, body: MissionUpdate):
    """Update mission name, status, notes, or polygon."""
    now_ms  = int(time.time() * 1000)
    updates: dict = {}
    if body.name is not None:
        updates["name"] = body.name.strip()
    if body.status is not None:
        allowed = {"planning", "active", "complete", "abandoned"}
        if body.status not in allowed:
            raise HTTPException(400, detail=f"status must be one of {sorted(allowed)}")
        updates["status"] = body.status
        if body.status == "active":
            updates["activatedAt"] = now_ms
        elif body.status in ("complete", "abandoned"):
            updates["completedAt"] = now_ms
    if body.notes is not None:
        updates["notes"] = body.notes
    if body.polygon is not None:
        updates["polygon"] = body.polygon
        coords = body.polygon.get("coordinates", [[]])[0]
        if coords:
            lngs_c = [c[0] for c in coords]
            lats_c = [c[1] for c in coords]
            updates["centroid"] = [
                round(sum(lngs_c) / len(lngs_c), 6),
                round(sum(lats_c) / len(lats_c), 6),
            ]
    if not updates:
        raise HTTPException(400, detail="no fields to update")
    result = app.state.missions.update_one({"missionId": mission_id}, {"$set": updates})
    if result.matched_count == 0:
        raise HTTPException(404, detail=f"mission {mission_id!r} not found")
    doc = app.state.missions.find_one({"missionId": mission_id}, projection={"_id": 0})
    return doc


@app.delete("/missions/{mission_id}")
def delete_mission(mission_id: str):
    """Permanently delete a mission."""
    result = app.state.missions.delete_one({"missionId": mission_id})
    if result.deleted_count == 0:
        raise HTTPException(404, detail=f"mission {mission_id!r} not found")
    return {"deleted": mission_id}


@app.get("/missions/{mission_id}/coverage-grid")
def mission_coverage_grid(
    mission_id:    str,
    grid_deg:      float = Query(default=0.0005),  # ~50 m cells
    max_speed_kph: float = Query(default=50.0),
    max_hdop:      float = Query(default=3.0),
    max_accuracy_m: float = Query(default=15.0),
    max_cells:     int   = Query(default=8000),
):
    """Return a coarse grid of covered cells inside the mission polygon bbox.

    Each cell has the lat/lng centroid, average dose rate, and sample count.
    Used by the live-tracking map to show historical coverage without
    streaming millions of individual sample points to the browser.
    """
    mission = app.state.missions.find_one({"missionId": mission_id}, projection={"_id": 0})
    if not mission:
        raise HTTPException(404, detail=f"mission {mission_id!r} not found")

    coords = mission.get("polygon", {}).get("coordinates", [[]])[0]
    if not coords:
        return {"cells": [], "coveragePct": 0.0, "sampleCount": 0}

    lngs = [c[0] for c in coords]
    lats = [c[1] for c in coords]
    min_lat, max_lat = min(lats), max(lats)
    min_lng, max_lng = min(lngs), max(lngs)

    quality_filter: dict = {
        "latitude":  {"$exists": True, "$nin": [None, 0.0],
                      "$gte": min_lat, "$lte": max_lat},
        "longitude": {"$exists": True, "$nin": [None, 0.0],
                      "$gte": min_lng, "$lte": max_lng},
        "$and": [
            {"$or": [{"speedKph":  {"$exists": False}}, {"speedKph":  None},
                     {"speedKph":  {"$lte": max_speed_kph}}]},
            {"$or": [{"hdop":      {"$exists": False}}, {"hdop":      None},
                     {"hdop":      {"$lte": max_hdop}}]},
            {"$or": [{"accuracyM": {"$exists": False}}, {"accuracyM": None},
                     {"accuracyM": {"$lte": max_accuracy_m}}]},
        ],
    }

    pipeline = [
        {"$match": quality_filter},
        {"$project": {
            "lat_i": {"$toInt": {"$round": [{"$divide": ["$latitude",  grid_deg]}]}},
            "lng_i": {"$toInt": {"$round": [{"$divide": ["$longitude", grid_deg]}]}},
            "uSvPerHour": 1,
        }},
        {"$group": {
            "_id":    {"lat_i": "$lat_i", "lng_i": "$lng_i"},
            "count":  {"$sum": 1},
            "avgDose": {"$avg": "$uSvPerHour"},
        }},
        {"$sort": {"count": -1}},
        {"$limit": max_cells},
        {"$project": {
            "_id": 0,
            "lat": {"$round": [{"$multiply": ["$_id.lat_i", grid_deg]}, 6]},
            "lng": {"$round": [{"$multiply": ["$_id.lng_i", grid_deg]}, 6]},
            "count": 1,
            "avgDose": {"$ifNull": ["$avgDose", 0.0]},
        }},
    ]

    cells = list(app.state.samples.aggregate(pipeline, allowDiskUse=True))

    # coverage % vs total bbox cells
    total_lat_cells = max(1, round((max_lat - min_lat) / grid_deg))
    total_lng_cells = max(1, round((max_lng - min_lng) / grid_deg))
    total_cells_count = total_lat_cells * total_lng_cells
    coverage_pct = round(len(cells) / total_cells_count * 100, 1) if total_cells_count else 0.0

    return {
        "cells": cells,
        "coveragePct": coverage_pct,
        "sampleCount": sum(c["count"] for c in cells),
        "gridDeg": grid_deg,
    }


# ===========================================================================
# Explorer: Coverage Gap Analysis
# ===========================================================================

@app.get("/explorer/analyses/latest")
def get_latest_analysis():
    """Return the most recently stored coverage analysis result (for recall on page load)."""
    doc = app.state.db[ANALYSES_COLL].find_one({}, sort=[("runAt", -1)], projection={"_id": 0})
    if not doc:
        raise HTTPException(404, detail="no analyses found")
    return doc


@app.get("/explorer/zone-coverage")
def zone_coverage(
    min_lat:       float = Query(...),
    max_lat:       float = Query(...),
    min_lng:       float = Query(...),
    max_lng:       float = Query(...),
    grid_deg:      float = Query(default=0.0005),
    max_speed_kph: float = Query(default=50.0),
    max_hdop:      float = Query(default=3.0),
    max_accuracy_m: float = Query(default=15.0),
    max_return:    int   = Query(default=8000),
):
    """Return covered/uncovered grid cells within a zone bounding box.

    Covered cells contain ≥1 quality-filtered sample.  Uncovered cells are
    empty grid squares in the same bounding box.  Used by the Explorer map
    to show exactly what still needs to be visited inside a selected zone.
    """
    samples = app.state.samples
    quality_filter: dict = {
        "latitude":  {"$exists": True, "$nin": [None, 0.0],
                      "$gte": min_lat, "$lte": max_lat},
        "longitude": {"$exists": True, "$nin": [None, 0.0],
                      "$gte": min_lng, "$lte": max_lng},
        "$and": [
            {"$or": [{"speedKph":  {"$exists": False}}, {"speedKph":  None},
                     {"speedKph":  {"$lte": max_speed_kph}}]},
            {"$or": [{"hdop":      {"$exists": False}}, {"hdop":      None},
                     {"hdop":      {"$lte": max_hdop}}]},
            {"$or": [{"accuracyM": {"$exists": False}}, {"accuracyM": None},
                     {"accuracyM": {"$lte": max_accuracy_m}}]},
        ],
    }
    pipeline = [
        {"$match": quality_filter},
        {"$project": {
            "lat_i": {"$toInt": {"$round": [{"$divide": ["$latitude",  grid_deg]}]}},
            "lng_i": {"$toInt": {"$round": [{"$divide": ["$longitude", grid_deg]}]}},
        }},
        {"$group": {"_id": {"lat_i": "$lat_i", "lng_i": "$lng_i"},
                    "count": {"$sum": 1}}},
        {"$project": {"_id": 0, "lat_i": "$_id.lat_i",
                      "lng_i": "$_id.lng_i", "count": 1}},
    ]
    covered_docs = list(samples.aggregate(pipeline, allowDiskUse=True))
    covered_set = {(d["lat_i"], d["lng_i"]) for d in covered_docs}

    box_min_lat_i = int(_math.floor(min_lat / grid_deg))
    box_max_lat_i = int(_math.ceil( max_lat / grid_deg))
    box_min_lng_i = int(_math.floor(min_lng / grid_deg))
    box_max_lng_i = int(_math.ceil( max_lng / grid_deg))
    total_cells = (box_max_lat_i - box_min_lat_i + 1) * (box_max_lng_i - box_min_lng_i + 1)

    uncovered: list[tuple[int, int]] = []
    for lat_i in range(box_min_lat_i, box_max_lat_i + 1):
        for lng_i in range(box_min_lng_i, box_max_lng_i + 1):
            if (lat_i, lng_i) not in covered_set:
                uncovered.append((lat_i, lng_i))

    coverage_pct = round(len(covered_set) / total_cells * 100, 1) if total_cells else 0.0

    def cell_ll(lat_i, lng_i):
        return [round(lat_i * grid_deg, 6), round(lng_i * grid_deg, 6)]

    return {
        "coveredCells":   [cell_ll(d["lat_i"], d["lng_i"]) for d in covered_docs[:max_return]],
        "uncoveredCells": [cell_ll(li, gi) for li, gi in uncovered[:max_return]],
        "coveragePct":    coverage_pct,
        "coveredCount":   len(covered_set),
        "uncoveredCount": len(uncovered),
        "totalCells":     total_cells,
        "sampleCount":    sum(d.get("count", 0) for d in covered_docs),
        "gridDeg":        grid_deg,
    }


@app.post("/explorer/analyze-coverage")
def analyze_coverage(
    max_speed_kph:     float = Query(default=50.0),
    max_hdop:          float = Query(default=3.0),
    max_accuracy_m:    float = Query(default=15.0),
    grid_deg:          float = Query(default=0.002),
    top_n:             int   = Query(default=15),
    padding_factor:    float = Query(default=0.15),
    min_cluster_cells: int   = Query(default=5),
    max_zone_sq_mi:    float = Query(default=25.0),
    min_zone_sq_mi:    float = Query(default=0.3),
    dist_peak_km:      float = Query(default=5.0),
):
    """Compute coverage gap analysis over the quality-filtered sample set.

    Each qualifying sample must satisfy:
      speedKph  <= max_speed_kph  (or missing/null)
      hdop      <= max_hdop       (or missing/null)
      accuracyM <= max_accuracy_m (or missing/null)

    The world is divided into a lat/lng grid of grid_deg resolution.  Covered
    cells are those containing at least one qualifying sample.  Gap cells in the
    padded bounding box are flood-filled into contiguous regions and ranked by
    a Gaussian score rewarding zones near dist_peak_km from the data centre-of-mass.

    max_zone_sq_mi / min_zone_sq_mi filter out zones that are too large (spanning
    the whole map) or too small (irrelevant noise).

    Result is stored to tracker_analyses so it can be recalled on page load.

    Returns a GeoJSON FeatureCollection with metadata about the run.
    """
    samples = app.state.samples

    quality_filter: dict = {
        "latitude":  {"$exists": True, "$nin": [None, 0.0]},
        "longitude": {"$exists": True, "$nin": [None, 0.0]},
        "$and": [
            {"$or": [{"speedKph":  {"$exists": False}}, {"speedKph":  None},
                     {"speedKph":  {"$lte": max_speed_kph}}]},
            {"$or": [{"hdop":      {"$exists": False}}, {"hdop":      None},
                     {"hdop":      {"$lte": max_hdop}}]},
            {"$or": [{"accuracyM": {"$exists": False}}, {"accuracyM": None},
                     {"accuracyM": {"$lte": max_accuracy_m}}]},
        ],
    }

    pipeline = [
        {"$match": quality_filter},
        {"$project": {
            "lat_i": {"$toInt": {"$round": [{"$divide": ["$latitude",  grid_deg]}]}},
            "lng_i": {"$toInt": {"$round": [{"$divide": ["$longitude", grid_deg]}]}},
        }},
        {"$group": {"_id": {"lat_i": "$lat_i", "lng_i": "$lng_i"}}},
        {"$project": {"_id": 0, "lat_i": "$_id.lat_i", "lng_i": "$_id.lng_i"}},
    ]

    t0 = time.monotonic()
    try:
        covered_docs = list(samples.aggregate(pipeline, allowDiskUse=True))
    except Exception as exc:
        raise HTTPException(500, detail=f"coverage aggregation failed: {exc}")

    elapsed_agg = round(time.monotonic() - t0, 2)
    log.info("analyze-coverage: %d covered cells in %.2fs", len(covered_docs), elapsed_agg)

    if not covered_docs:
        return {
            "type": "FeatureCollection", "features": [],
            "metadata": {"coveredCells": 0, "gapRegions": 0,
                         "message": "no qualifying samples found"},
        }

    # Build covered set and compute bbox in integer cell indices
    covered_set: set[tuple[int, int]] = {(d["lat_i"], d["lng_i"]) for d in covered_docs}
    lat_is = [d["lat_i"] for d in covered_docs]
    lng_is = [d["lng_i"] for d in covered_docs]
    min_lat_i, max_lat_i = min(lat_is), max(lat_is)
    min_lng_i, max_lng_i = min(lng_is), max(lng_is)
    center_lat_i = sum(lat_is) / len(lat_is)
    center_lng_i = sum(lng_is) / len(lng_is)

    # Padded bbox
    lat_pad = max(int((max_lat_i - min_lat_i) * padding_factor), 10)
    lng_pad = max(int((max_lng_i - min_lng_i) * padding_factor), 10)
    box_min_lat = min_lat_i - lat_pad
    box_max_lat = max_lat_i + lat_pad
    box_min_lng = min_lng_i - lng_pad
    box_max_lng = max_lng_i + lng_pad

    # Safety: clamp to 2M candidate cells
    total_cells = (box_max_lat - box_min_lat + 1) * (box_max_lng - box_min_lng + 1)
    if total_cells > 2_000_000:
        lat_pad = lng_pad = 30
        box_min_lat = min_lat_i - lat_pad; box_max_lat = max_lat_i + lat_pad
        box_min_lng = min_lng_i - lng_pad; box_max_lng = max_lng_i + lng_pad
        log.warning("analyze-coverage: bbox clamped (%d -> %d cells)", total_cells,
                    (box_max_lat - box_min_lat + 1) * (box_max_lng - box_min_lng + 1))

    # Collect gap cells
    gap_cells: set[tuple[int, int]] = set()
    for lat_i in range(box_min_lat, box_max_lat + 1):
        for lng_i in range(box_min_lng, box_max_lng + 1):
            if (lat_i, lng_i) not in covered_set:
                gap_cells.add((lat_i, lng_i))

    # Flood-fill into contiguous regions (BFS)
    visited: set[tuple[int, int]] = set()
    regions: list[list[tuple[int, int]]] = []
    DIRS = ((-1, 0), (1, 0), (0, -1), (0, 1))
    for start in gap_cells:
        if start in visited:
            continue
        cluster: list[tuple[int, int]] = []
        queue = [start]
        visited.add(start)
        while queue:
            cell = queue.pop(0)
            cluster.append(cell)
            for dl, dg in DIRS:
                nb = (cell[0] + dl, cell[1] + dg)
                if nb in gap_cells and nb not in visited:
                    visited.add(nb)
                    queue.append(nb)
        regions.append(cluster)

    log.info("analyze-coverage: %d gap regions after BFS (%.2fs total)",
             len(regions), round(time.monotonic() - t0, 2))

    # Convert to GeoJSON Features with scoring
    center_lat_deg = center_lat_i * grid_deg
    cos_lat = _math.cos(_math.radians(center_lat_deg))
    deg_to_km_lat = 111.0
    deg_to_km_lng = 111.0 * cos_lat

    features: list[dict] = []
    for cluster in regions:
        if len(cluster) < min_cluster_cells:
            continue

        cen_lat_i = sum(c[0] for c in cluster) / len(cluster)
        cen_lng_i = sum(c[1] for c in cluster) / len(cluster)
        d_lat_km = (cen_lat_i - center_lat_i) * grid_deg * deg_to_km_lat
        d_lng_km = (cen_lng_i - center_lng_i) * grid_deg * deg_to_km_lng
        dist_km  = _math.sqrt(d_lat_km ** 2 + d_lng_km ** 2)
        area_km2 = len(cluster) * (grid_deg * 111.0) ** 2

        # Gaussian: peak at dist_peak_km from center-of-mass, width 8 km
        dist_factor = _math.exp(-((dist_km - dist_peak_km) ** 2) / (2 * 8.0 ** 2))
        score = area_km2 * (0.3 + 0.7 * dist_factor)

        blat = min(c[0] for c in cluster)
        tlat = max(c[0] for c in cluster)
        blng = min(c[1] for c in cluster)
        tlng = max(c[1] for c in cluster)
        g0 = (blat - 0.5) * grid_deg
        g1 = (tlat + 0.5) * grid_deg
        g2 = (blng - 0.5) * grid_deg
        g3 = (tlng + 0.5) * grid_deg

        features.append({
            "type": "Feature",
            "geometry": {"type": "Polygon", "coordinates": [[
                [g2, g0], [g3, g0], [g3, g1], [g2, g1], [g2, g0],
            ]]},
            "properties": {
                "cellCount":        len(cluster),
                "areaKm2":          round(area_km2, 3),
                "areaSqMi":         round(area_km2 * 0.386102, 3),
                "centroid":         [round(cen_lng_i * grid_deg, 6),
                                     round(cen_lat_i * grid_deg, 6)],
                "distFromCenterKm": round(dist_km, 2),
                "score":            round(score, 4),
                "bbox":             [round(g2, 6), round(g0, 6),
                                     round(g3, 6), round(g1, 6)],
            },
        })

    # --- Filter by zone size limits (sq mi) ---
    KM2_PER_SQ_MI = 2.58999
    features = [
        f for f in features
        if min_zone_sq_mi <= f["properties"]["areaSqMi"] <= max_zone_sq_mi
    ]

    features.sort(key=lambda f: f["properties"]["score"], reverse=True)
    features = features[:top_n]
    for i, f in enumerate(features):
        f["properties"]["rank"] = i + 1

    log.info("analyze-coverage: returning %d ranked zones (%.2fs total)",
             len(features), round(time.monotonic() - t0, 2))

    analysis_id = str(uuid.uuid4())
    run_at_ms   = int(time.time() * 1000)

    result = {
        "type": "FeatureCollection",
        "metadata": {
            "analysisId":    analysis_id,
            "runAt":         run_at_ms,
            "gridDeg":       grid_deg,
            "coveredCells":  len(covered_set),
            "totalGapCells": len(gap_cells),
            "gapRegions":    len(features),
            "aggregationSec": elapsed_agg,
            "totalSec":      round(time.monotonic() - t0, 2),
            "centerOfMass":  [round(center_lng_i * grid_deg, 6),
                              round(center_lat_i * grid_deg, 6)],
            "boundingBox":   [min_lng_i * grid_deg, min_lat_i * grid_deg,
                              max_lng_i * grid_deg, max_lat_i * grid_deg],
            "params": {
                "maxSpeedKph":   max_speed_kph,
                "maxHdop":       max_hdop,
                "maxAccuracyM":  max_accuracy_m,
                "gridDeg":       grid_deg,
                "topN":          top_n,
                "maxZoneSqMi":  max_zone_sq_mi,
                "minZoneSqMi":  min_zone_sq_mi,
                "distPeakKm":   dist_peak_km,
            },
        },
        "features": features,
    }

    # Persist for recall on page load (rolling 10)
    try:
        coll = app.state.db[ANALYSES_COLL]
        coll.insert_one({"analysisId": analysis_id, "runAt": run_at_ms,
                         **{k: v for k, v in result.items() if k != "_id"}})
        all_ids = list(coll.find({}, {"_id": 1}, sort=[("runAt", -1)]))
        if len(all_ids) > 10:
            coll.delete_many({"_id": {"$in": [d["_id"] for d in all_ids[10:]]}})
    except Exception as exc:
        log.warning("analyze-coverage: failed to persist result: %s", _failure(exc))

    return result


# ===========================================================================
# Explorer: Live Samples (real-time tracking feed)
# ===========================================================================

@app.get("/explorer/live-samples")
def live_samples(
    since_ms: int = Query(default=0),
    limit:    int = Query(default=20, le=200),
):
    """Return the most recent radiation samples, newest-first.

    Used by the live tracking panel to show new dose readings as the field
    device uploads via its hotspot. The caller should poll every ~10s and
    pass since_ms = previous latest timestampMs to get only new rows.
    """
    filt: dict = {
        "latitude":    {"$exists": True, "$nin": [None, 0.0]},
        "longitude":   {"$exists": True, "$nin": [None, 0.0]},
        "uSvPerHour":  {"$exists": True, "$ne": None},
    }
    if since_ms:
        filt["timestampMs"] = {"$gte": since_ms}

    cur = app.state.samples.find(
        filt,
        projection={"_id": 0, "timestampMs": 1, "uSvPerHour": 1, "cps": 1,
                    "latitude": 1, "longitude": 1, "speedKph": 1,
                    "sessionId": 1, "accuracyM": 1},
        sort=[("timestampMs", -1)],
        limit=limit,
    )
    return list(cur)
