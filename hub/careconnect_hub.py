#!/usr/bin/env python3
"""CareConnect hub: runs on the Raspberry Pi 5.

A Heltec V3 flashed as the HUB RADIO is plugged into the Pi over USB. It listens
on the floor LoRa channel and reports what it hears as "@CC {json}*CRC" lines on
its serial console. This service:

  * saves every call in SQLite first, and only then tells the hub radio to send
    FWD_ACK, so a relay only forgets a call once it is safely stored here;
  * answers relay heartbeats (HBACK), so each relay knows the hub is alive;
  * drops duplicate copies of a call (relay retries, a call heard both directly
    and through a relay) by (patient, message number);
  * serves the live dashboard on http://<pi-ip>:8080. "Mark handled" sends a
    CLEAR over LoRa so the call also leaves the relay's screen;
  * asks for a username and password before showing the dashboard (users are
    added with --add-user; passwords are stored only as salted PBKDF2 hashes);
  * keeps the status of every patient button its relays report (OK, NO SIGNAL,
    LOW BATTERY). Relays send these as forwards with a button status kind; they
    are stored and confirmed like calls but never shown as calls;
  * keeps what keys 1..6 mean on each floor (Update 11). Staff change keys 2..6 on
    the dashboard (key 1 is always EMERGENCY); every change is logged with the user.
    The set goes to the floor relay as six LABEL commands in its listen windows, like
    clears, and the relay passes it to each button at its next press or check-in.

Every line in both directions ends in "*" plus a CRC-16/CCITT-FALSE of the text
between "@CC " and "*". Lines with a bad CRC are ignored; LoRa retries cover them.

Dependencies: Python 3.9+ standard library + pyserial (preinstalled on
Raspberry Pi OS as python3-serial). Run with --demo to try the dashboard
without any hardware.
"""
from __future__ import annotations

import argparse
import getpass
import glob
import hashlib
import hmac
import json
import os
import secrets
import logging
import queue
import random
import re
import sqlite3
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs

HERE = Path(__file__).resolve().parent
KIND_NAMES = {1: "EMERGENCY", 2: "NURSE", 3: "FOOD", 4: "CLEANER", 5: "KEY 5", 6: "KEY 6"}
CALL_KINDS = frozenset(KIND_NAMES)          # keys 1..6 send call kinds 1..6
KEYS = 6
# Key labels (Update 11). Icon numbers match CC_ICON_* in careconnect_packet.h.
ICONS = ["none", "sos", "nurse", "food", "clean", "water", "toilet", "pain", "bed", "light", "phone", "pill",
         "help"]
LABEL_ENABLED, LABEL_URGENT = 0x01, 0x02
LABEL_TEXT_MAX = 12                         # bytes on the buttons' screens; ASCII only
LABEL_TEXT_OK = re.compile(r"[ -~]{1,12}")  # printable ASCII
DEFAULT_LABELS = [
    {"key": 1, "name": "EMERGENCY", "icon": 1, "enabled": True, "urgent": True},
    {"key": 2, "name": "NURSE", "icon": 2, "enabled": True, "urgent": False},
    {"key": 3, "name": "FOOD", "icon": 3, "enabled": True, "urgent": False},
    {"key": 4, "name": "CLEANER", "icon": 4, "enabled": True, "urgent": False},
    {"key": 5, "name": "KEY 5", "icon": 0, "enabled": False, "urgent": False},
    {"key": 6, "name": "KEY 6", "icon": 0, "enabled": False, "urgent": False},
]
LABEL_HISTORY_LIMIT = 30
# After handing a relay its labels, wait this long for the hub radio's reports before sending them
# again. The hub radio sends them one by one and reports each within seconds; without this pause
# every forward in the meantime queued the whole set again and used up the airtime.
LABEL_INFLIGHT_S = 30
# A relay that has not confirmed its labels after LABEL_FAST_ROUNDS rounds gets them at most every
# LABEL_RETRY_S. On 19 Dec a hub radio with old firmware made every round fail, and the Pi sent the
# same five labels 478 times in one night, keeping the relay at its airtime limit.
LABEL_FAST_ROUNDS = 3
LABEL_RETRY_S = 600
RELAY_ID_RANGE = (0xF000, 0xFFFE)
# Button status reports from relays (FWD frames with these kinds are not calls)
BTN_OK, BTN_MISSING, BTN_LOW_BATT, BTN_STUCK_KEY = 16, 17, 18, 19
BUTTON_STATES = {0: "NOT HEARD YET", BTN_OK: "OK", BTN_MISSING: "NO SIGNAL", BTN_LOW_BATT: "LOW BATTERY",
                 BTN_STUCK_KEY: "STUCK KEY"}
BUTTON_KINDS = frozenset((BTN_OK, BTN_MISSING, BTN_LOW_BATT, BTN_STUCK_KEY))
BUTTON_PROBLEMS = frozenset((BTN_MISSING, BTN_LOW_BATT, BTN_STUCK_KEY))
PATIENT_ID_RANGE = (0x0200, 0xEFFF)
PREFIX = "@CC "
HUB_ID = "0100"
PING_INTERVAL_S = 10       # Hub radio shows "Pi: OK" while pings keep arriving (30 s timeout)
RADIO_OFFLINE_S = 35       # Hub radio sends a status line every 10 s
# Hub radio console lines worth keeping in the journal: ESP-IDF warnings/errors (W (..) / E (..)),
# crashes, watchdog and reset messages. Info lines (I (..)) are left out.
ANSI_CODES = re.compile(r"\x1b\[[0-9;]*m")
RADIO_TROUBLE = re.compile(r"^\s*[EW] \(\d+\)|Guru Meditation|Backtrace|abort\(\)|task_wdt|rst:0x|Brownout|panic", re.I)
AIR_CLEAR_WARN_S = 600     # A clear held back for airtime is logged once per relay per 10 min
CLEAR_RETRY_WAIT_S = 300   # After a failed round of clears, wait for a heartbeat or this long
# Relays check in every 45 s, but at their routine airtime limit they hold heartbeats back (19 Dec
# test: 61 false OFFLINE alarms with the 110 s used before). Quiet from RELAY_QUIET_S, offline from
# RELAY_OFFLINE_S. A forwarded call also counts as a check-in.
RELAY_QUIET_S = 110
RELAY_OFFLINE_S = 300
DEDUPE_WINDOW_S = 600      # Same (patient, message number) within 10 minutes = same call
HISTORY_LIMIT = 25
SSE_KEEPALIVE_S = 15
SESSION_S = 12 * 3600      # One shift; log in again after that or after a hub restart
LOGIN_FAILS_MAX = 5        # Wrong passwords from one address ...
LOGIN_FAIL_WINDOW_S = 300  # ... within 5 minutes lock that address out for 5 minutes
PBKDF2_ITERATIONS = 200_000
COOKIE = "cc_session"

log = logging.getLogger("careconnect")


# --- Line framing -------------------------------------------------------------------

def crc16(data: str) -> int:
    """CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF). Matches cc_crc16() in the firmware."""
    crc = 0xFFFF
    for byte in data.encode("utf-8"):
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def frame(body: str) -> str:
    return f"{PREFIX}{body}*{crc16(body):04X}\n"


def unframe(line: str) -> tuple[str | None, bool]:
    """Return (body, has_crc). body is None for non-protocol lines and CRC failures."""
    idx = line.find(PREFIX)
    if idx < 0:
        return None, False                      # Ordinary ESP_LOG output
    body = line[idx + len(PREFIX):].rstrip()
    m = re.fullmatch(r"(.*)\*([0-9A-Fa-f]{4})", body, re.S)
    if not m:
        return body, False                      # Legacy relay firmware (no CRC)
    if crc16(m.group(1)) != int(m.group(2), 16):
        return None, True
    return m.group(1), True


# --- Key labels -------------------------------------------------------------------

def check_labels(keys) -> list[dict]:
    """Validate a dashboard key set. Key 1 is always EMERGENCY; keys 2..6 as given.
    Returns six clean dicts in key order. Raises ValueError with a message for staff."""
    if not isinstance(keys, list):
        raise ValueError("keys must be a list")
    by_key = {}
    for k in keys:
        if not isinstance(k, dict) or not isinstance(k.get("key"), int) or not 1 <= k["key"] <= KEYS:
            raise ValueError("each key needs a number 1-6")
        by_key[k["key"]] = k
    out = [dict(DEFAULT_LABELS[0])]
    for n in range(2, KEYS + 1):
        k = by_key.get(n)
        if k is None:
            raise ValueError(f"key {n} is missing")
        enabled = bool(k.get("enabled"))
        name = str(k.get("name") or "").strip()
        if not name:
            if enabled:
                raise ValueError(f"key {n} needs a name")
            name = f"KEY {n}"
        if not LABEL_TEXT_OK.fullmatch(name):
            raise ValueError(f"key {n}: name must be 1-{LABEL_TEXT_MAX} plain letters, digits or symbols "
                             "(the buttons' screens show no accents or emoji)")
        icon = k.get("icon", 0)
        if not isinstance(icon, int) or not 0 <= icon < len(ICONS):
            raise ValueError(f"key {n}: unknown icon")
        out.append({"key": n, "name": name, "icon": icon, "enabled": enabled, "urgent": enabled and bool(k.get("urgent"))})
    if by_key.get(1) and (by_key[1].get("name", "EMERGENCY") != "EMERGENCY" or not by_key[1].get("enabled", True)
                          or not by_key[1].get("urgent", True)):
        raise ValueError("key 1 is always EMERGENCY and cannot be changed")
    return out


def label_command(relay: str, version: int, k: dict) -> str:
    flags = (LABEL_ENABLED if k["enabled"] else 0) | (LABEL_URGENT if k["urgent"] else 0)
    name = k["name"].encode("ascii").hex().upper() or "-"
    return f"LABEL {relay} {k['key']} {version} {k['icon']} {flags} {name}"


# --- Storage ------------------------------------------------------------------------

class Store:
    """SQLite request log. One open row per (patient, kind); repeat presses bump its count.

    WAL with synchronous=FULL: a call is on disk before the hub radio is told to
    confirm it, and it survives a power cut right after the confirmation.
    """

    def __init__(self, path: Path):
        self._db = sqlite3.connect(path, check_same_thread=False)
        self._db.row_factory = sqlite3.Row
        self._lock = threading.Lock()
        with self._lock:
            self._db.execute("PRAGMA journal_mode=WAL")
            self._db.execute("PRAGMA synchronous=FULL")
            self._db.execute("PRAGMA busy_timeout=5000")
            with self._db:
                self._db.execute("""
                    CREATE TABLE IF NOT EXISTS requests (
                        id         INTEGER PRIMARY KEY AUTOINCREMENT,
                        relay      TEXT    NOT NULL,
                        src        TEXT    NOT NULL,
                        kind       INTEGER NOT NULL,
                        count      INTEGER NOT NULL DEFAULT 1,
                        first_seen REAL    NOT NULL,
                        last_seen  REAL    NOT NULL,
                        last_msg   INTEGER,
                        rssi       INTEGER,
                        handled_at REAL
                    )""")
                self._db.execute("CREATE INDEX IF NOT EXISTS idx_open ON requests (handled_at, src, kind)")
                cols = {r["name"] for r in self._db.execute("PRAGMA table_info(requests)")}
                if "path" not in cols:
                    self._db.execute("ALTER TABLE requests ADD COLUMN path TEXT")
                if "batt" not in cols:
                    self._db.execute("ALTER TABLE requests ADD COLUMN batt INTEGER")
                if "handled_by" not in cols:
                    self._db.execute("ALTER TABLE requests ADD COLUMN handled_by TEXT")
                # Every distinct call as received: the dedupe key and an audit trail
                self._db.execute("""
                    CREATE TABLE IF NOT EXISTS alerts (
                        id    INTEGER PRIMARY KEY AUTOINCREMENT,
                        src   TEXT    NOT NULL,
                        msg   INTEGER NOT NULL,
                        kind  INTEGER NOT NULL,
                        relay TEXT    NOT NULL,
                        path  TEXT    NOT NULL,
                        hops  INTEGER,
                        rssi  INTEGER,
                        batt  INTEGER,
                        ts    REAL    NOT NULL
                    )""")
                self._db.execute("CREATE INDEX IF NOT EXISTS idx_alert_key ON alerts (src, msg, ts)")
                # Patient buttons: latest status reported by a relay
                self._db.execute("""
                    CREATE TABLE IF NOT EXISTS buttons (
                        src         TEXT    PRIMARY KEY,
                        relay       TEXT    NOT NULL,
                        state       INTEGER NOT NULL,
                        batt        INTEGER,
                        since       REAL    NOT NULL,
                        last_report REAL    NOT NULL,
                        removed     INTEGER NOT NULL DEFAULT 0
                    )""")
                # Every button status report as received: the dedupe key and an audit trail
                self._db.execute("""
                    CREATE TABLE IF NOT EXISTS button_events (
                        id    INTEGER PRIMARY KEY AUTOINCREMENT,
                        src   TEXT    NOT NULL,
                        msg   INTEGER NOT NULL,
                        kind  INTEGER NOT NULL,
                        relay TEXT    NOT NULL,
                        batt  INTEGER,
                        ts    REAL    NOT NULL
                    )""")
                self._db.execute("CREATE INDEX IF NOT EXISTS idx_btn_event_key ON button_events (src, msg, relay, ts)")
                if "label" not in cols:
                    # What the key meant on that floor when it was pressed (keys are configurable)
                    self._db.execute("ALTER TABLE requests ADD COLUMN label TEXT")
                # Key labels per floor relay: version counts up with every change; in_use = the
                # version the relay confirmed it is using
                self._db.execute("""
                    CREATE TABLE IF NOT EXISTS label_sets (
                        relay      TEXT    PRIMARY KEY,
                        version    INTEGER NOT NULL,
                        keys       TEXT    NOT NULL,
                        updated    REAL    NOT NULL,
                        updated_by TEXT,
                        in_use     INTEGER NOT NULL DEFAULT 0,
                        in_use_keys TEXT
                    )""")
                # in_use_keys: the set the relay confirmed. Calls are named from it, so the
                # dashboard says what the relay's screen says until the relay has the new set.
                lcols = {r["name"] for r in self._db.execute("PRAGMA table_info(label_sets)")}
                if "in_use_keys" not in lcols:
                    self._db.execute("ALTER TABLE label_sets ADD COLUMN in_use_keys TEXT")
                # Audit trail: every key change, who made it and when
                self._db.execute("""
                    CREATE TABLE IF NOT EXISTS label_changes (
                        id      INTEGER PRIMARY KEY AUTOINCREMENT,
                        relay   TEXT    NOT NULL,
                        version INTEGER NOT NULL,
                        key     INTEGER NOT NULL,
                        before  TEXT,
                        after   TEXT    NOT NULL,
                        user    TEXT,
                        ts      REAL    NOT NULL
                    )""")

    def record_alert(self, ev: dict, relay: str, path: str, label: str | None = None) -> dict | None:
        """Store a call once. Returns the request row for a new call, None for a duplicate.

        Commits before returning, so the caller can confirm the call to the radio afterwards.
        """
        now = time.time()
        src, msg, kind = ev["src"].upper(), int(ev["msg"]), int(ev["kind"])
        with self._lock, self._db:
            dup = self._db.execute(
                "SELECT 1 FROM alerts WHERE src = ? AND msg = ? AND ts > ?",
                (src, msg, now - DEDUPE_WINDOW_S)).fetchone()
            if dup:
                return None
            self._db.execute(
                "INSERT INTO alerts (src, msg, kind, relay, path, hops, rssi, batt, ts) VALUES (?,?,?,?,?,?,?,?,?)",
                (src, msg, kind, relay, path, ev.get("hops"), ev.get("rssi"), ev.get("batt"), now))
            row = self._db.execute(
                "SELECT id FROM requests WHERE handled_at IS NULL AND src = ? AND kind = ?", (src, kind)).fetchone()
            if row:
                # A call heard directly by the hub has no floor relay; keep the relay once one reports it
                self._db.execute(
                    "UPDATE requests SET count = count + 1, last_seen = ?, last_msg = ?, rssi = ?, batt = ?,"
                    " relay = CASE WHEN ? = 'HUB' THEN relay ELSE ? END, path = ?,"
                    " label = CASE WHEN ? = 'HUB' THEN label ELSE ? END WHERE id = ?",
                    (now, msg, ev.get("rssi"), ev.get("batt"), relay, relay, path, relay, label, row["id"]))
                req_id = row["id"]
            else:
                cur = self._db.execute(
                    "INSERT INTO requests (relay, src, kind, first_seen, last_seen, last_msg, rssi, path, batt, label)"
                    " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                    (relay, src, kind, now, now, msg, ev.get("rssi"), path, ev.get("batt"), label))
                req_id = cur.lastrowid
            return self._get(req_id)

    def record_button_event(self, ev: dict, relay: str) -> tuple[dict, bool] | None:
        """Store a relay's button status report once. Returns (button row, state changed), None for a duplicate.

        A NO SIGNAL report only counts from the relay that last reported the button: if the
        button moved to another floor, its old relay going quiet about it is not a fault.
        """
        now = time.time()
        src, msg, kind = ev["src"].upper(), int(ev["msg"]), int(ev["kind"])
        batt = int(ev.get("batt") or 0) or None
        with self._lock, self._db:
            dup = self._db.execute(
                "SELECT 1 FROM button_events WHERE src = ? AND msg = ? AND relay = ? AND ts > ?",
                (src, msg, relay, now - DEDUPE_WINDOW_S)).fetchone()
            if dup:
                return None
            self._db.execute("INSERT INTO button_events (src, msg, kind, relay, batt, ts) VALUES (?,?,?,?,?,?)",
                             (src, msg, kind, relay, batt, now))
            row = self._db.execute("SELECT * FROM buttons WHERE src = ?", (src,)).fetchone()
            if row is None:
                self._db.execute(
                    "INSERT INTO buttons (src, relay, state, batt, since, last_report) VALUES (?,?,?,?,?,?)",
                    (src, relay, kind, batt, now, now))
                return self._button(src), True
            if kind == BTN_MISSING and row["relay"] != relay and row["state"] != BTN_MISSING and not row["removed"]:
                # Another relay still has it: only note the report
                self._db.execute("UPDATE buttons SET last_report = ? WHERE src = ?", (now, src))
                return self._button(src), False
            changed = row["state"] != kind or bool(row["removed"])
            self._db.execute(
                "UPDATE buttons SET relay = ?, state = ?, batt = COALESCE(?, batt), last_report = ?, removed = 0,"
                " since = CASE WHEN ? THEN ? ELSE since END WHERE src = ?",
                (relay, kind, batt, now, changed, now, src))
            return self._button(src), changed

    def remove_button(self, src: str) -> dict | None:
        """Take a button out of service (dashboard). It comes back by itself if it reports again."""
        with self._lock, self._db:
            cur = self._db.execute("UPDATE buttons SET removed = 1 WHERE src = ? AND removed = 0", (src.upper(),))
            return self._button(src.upper()) if cur.rowcount else None

    def buttons(self, include_removed: bool = False) -> list[dict]:
        with self._lock:
            rows = self._db.execute("SELECT * FROM buttons WHERE removed = 0 OR ? ORDER BY src",
                                    (include_removed,)).fetchall()
        return [dict(r) for r in rows]

    def _button(self, src: str) -> dict:
        return dict(self._db.execute("SELECT * FROM buttons WHERE src = ?", (src,)).fetchone())

    def note_relay(self, src: str, msg: int, relay: str, path: str, label: str | None = None) -> None:
        """A relay forwarded a call the hub had already heard directly: remember which relay has it."""
        with self._lock, self._db:
            self._db.execute(
                "UPDATE requests SET relay = ?, path = ?, label = COALESCE(?, label)"
                " WHERE handled_at IS NULL AND src = ? AND last_msg = ? AND relay = 'HUB'",
                (relay, path, label, src.upper(), msg))

    # --- key labels (Update 11) ---

    def label_sets(self) -> dict[str, dict]:
        with self._lock:
            rows = self._db.execute("SELECT * FROM label_sets").fetchall()
        return {r["relay"]: {**dict(r), "keys": json.loads(r["keys"]),
                             "in_use_keys": json.loads(r["in_use_keys"]) if r["in_use_keys"] else None}
                for r in rows}

    def save_label_set(self, relay: str, keys: list[dict], user: str | None) -> tuple[dict, list[dict]]:
        """Store a new version of a floor's keys and log what changed. Returns (set, changes).
        Nothing changed: the set is returned as it is, with no new version."""
        now = time.time()
        with self._lock, self._db:
            row = self._db.execute("SELECT * FROM label_sets WHERE relay = ?", (relay,)).fetchone()
            old = json.loads(row["keys"]) if row else DEFAULT_LABELS
            changes = [{"key": n["key"], "before": o, "after": n} for o, n in zip(old, keys) if o != n]
            if row and not changes:
                return {**dict(row), "keys": old,
                        "in_use_keys": json.loads(row["in_use_keys"]) if row["in_use_keys"] else None}, []
            # One counter for all floors, so a button moved to another floor never mistakes that floor's
            # set for the one it has (it reports only the number). 1..65535, never 0 (factory names).
            top = self._db.execute("SELECT MAX(version) FROM label_sets").fetchone()[0] or 0
            version = (int(top) % 0xFFFF) + 1
            self._db.execute(
                "INSERT INTO label_sets (relay, version, keys, updated, updated_by, in_use) VALUES (?,?,?,?,?,0)"
                " ON CONFLICT(relay) DO UPDATE SET version = excluded.version, keys = excluded.keys,"
                " updated = excluded.updated, updated_by = excluded.updated_by",
                (relay, version, json.dumps(keys), now, user))
            for c in changes:
                self._db.execute(
                    "INSERT INTO label_changes (relay, version, key, before, after, user, ts) VALUES (?,?,?,?,?,?,?)",
                    (relay, version, c["key"], json.dumps(c["before"]), json.dumps(c["after"]), user, now))
            new = self._db.execute("SELECT * FROM label_sets WHERE relay = ?", (relay,)).fetchone()
            return {**dict(new), "keys": keys,
                    "in_use_keys": json.loads(new["in_use_keys"]) if new["in_use_keys"] else None}, changes

    def set_labels_in_use(self, relay: str, version: int) -> None:
        """The relay confirmed `version`: remember it and the keys it means (the current set)."""
        with self._lock, self._db:
            self._db.execute("UPDATE label_sets SET in_use = ?, in_use_keys = keys WHERE relay = ? AND version = ?",
                             (version, relay, version))

    def label_changes(self) -> list[dict]:
        with self._lock:
            rows = self._db.execute("SELECT * FROM label_changes ORDER BY id DESC LIMIT ?",
                                    (LABEL_HISTORY_LIMIT,)).fetchall()
        return [{**dict(r), "before": json.loads(r["before"]) if r["before"] else None,
                 "after": json.loads(r["after"])} for r in rows]

    def open_count_for_relay(self, relay: str) -> int:
        with self._lock:
            return self._db.execute(
                "SELECT COUNT(*) FROM requests WHERE handled_at IS NULL AND relay = ?", (relay,)).fetchone()[0]

    def handle(self, req_id: int, user: str | None = None) -> dict | None:
        with self._lock, self._db:
            cur = self._db.execute(
                "UPDATE requests SET handled_at = ?, handled_by = ? WHERE id = ? AND handled_at IS NULL",
                (time.time(), user, req_id))
            return self._get(req_id) if cur.rowcount else None

    def open_requests(self) -> list[dict]:
        with self._lock:
            rows = self._db.execute("SELECT * FROM requests WHERE handled_at IS NULL ORDER BY first_seen").fetchall()
        return [dict(r) for r in rows]

    def history(self) -> list[dict]:
        with self._lock:
            rows = self._db.execute(
                "SELECT * FROM requests WHERE handled_at IS NOT NULL ORDER BY handled_at DESC LIMIT ?",
                (HISTORY_LIMIT,)).fetchall()
        return [dict(r) for r in rows]

    def close(self) -> None:
        with self._lock:
            self._db.close()

    def _get(self, req_id: int) -> dict:
        return dict(self._db.execute("SELECT * FROM requests WHERE id = ?", (req_id,)).fetchone())


# --- Hub state ------------------------------------------------------------------------

class Hub:
    """Shared state between the serial link, the HTTP server and dashboard subscribers."""

    def __init__(self, store: Store, devices: dict[str, str], relay_timeout_s: float = RELAY_OFFLINE_S):
        self.store = store
        self.devices = devices
        self.relay_timeout_s = relay_timeout_s
        self._subs: list[queue.Queue] = []
        self._subs_lock = threading.Lock()
        self._writer = None
        # The hub radio on USB. Kept under the "relay" key so older dashboards still work.
        self._radio = {"id": None, "serial": False, "port": None, "last_seen": 0.0, "status": {}}
        self._relays: dict[str, dict] = {}
        self._online_state: dict[str, bool] = {}
        # Clears the relay has not confirmed yet: relay -> {(patient, kind)}. Resent at each check-in.
        self._pending_clears: dict[str, set[tuple[str, int]]] = {}
        self._air_clear_warned: dict[str, float] = {}   # relay -> when a held-back clear was last logged
        # relay -> time before which its clears wait for a heartbeat (a round of clears just failed)
        self._clear_wait_until: dict[str, float] = {}
        # Key labels: relay -> {keys of the current version it has not confirmed yet}. Labels share
        # the clears' listen windows and wait rules; clears go first.
        self._pending_labels: dict[str, set[int]] = {}
        self._labels_sent: dict[str, float] = {}        # relay -> when its labels were last handed out
        self._label_rounds: dict[str, int] = {}         # relay -> rounds sent without any key confirmed
        for relay, ls in self.store.label_sets().items():
            if ls["in_use"] != ls["version"]:
                self._pending_labels[relay] = set(range(1, KEYS + 1))

    # --- Radio -> hub ---------------------------------------------------------

    def on_line(self, line: str) -> None:
        body, has_crc = unframe(line)
        if body is None:
            if has_crc:
                log.warning("Line with bad CRC ignored: %r", line)
            else:
                # The hub radio's own warnings, errors, crashes and resets, so a fault shows in the journal
                plain = ANSI_CODES.sub("", line).strip()
                if RADIO_TROUBLE.search(plain):
                    log.warning("Hub radio says: %s", plain[:240])
            return
        try:
            ev = json.loads(body)
        except json.JSONDecodeError:
            log.warning("Bad hub line: %r", line)
            return

        self._radio["last_seen"] = time.time()
        kind = ev.get("ev")
        if not has_crc and kind != "alert":
            log.debug("Line without CRC ignored (old firmware?): %r", line)
            return

        if kind == "fwd":
            self._on_forward(ev)
        elif kind == "direct":
            self._on_direct(ev)
        elif kind == "hb":
            self._on_heartbeat(ev)
        elif kind == "status":
            self._radio["id"] = ev.get("radio", self._radio["id"])
            old = self._radio.get("status") or {}
            for key, what in (("bad_sig", "with a wrong signature"), ("replayed", "played back (replayed)")):
                if int(ev.get(key) or 0) > int(old.get(key) or 0):
                    log.warning("SECURITY: hub radio dropped %d LoRa frame(s) %s (%d since it started). "
                                "A board with the wrong network key, or someone sending fake frames.",
                                int(ev[key]) - int(old.get(key) or 0), what, int(ev[key]))
            self._check_airtime(ev, old)
            up, was_up = ev.get("uptime"), old.get("uptime")
            if isinstance(up, (int, float)) and isinstance(was_up, (int, float)) and up < was_up:
                log.warning("Hub radio RESTARTED: up %d s, was up %d s (power, a crash or a watchdog reset)",
                            up, was_up)
            self._radio["status"] = ev
            self.broadcast(None)
        elif kind == "boot":
            self._radio["id"] = ev.get("radio")
            log.info("Hub radio %s started (%.4f MHz, SF%s)", ev.get("radio"), ev.get("freq", 0) / 1e6, ev.get("sf"))
            self.send("PING")
        elif kind == "cleared":
            relay, src, k = ev.get("relay", "").upper(), ev.get("src", "").upper(), int(ev.get("kind", 0))
            if ev.get("ok"):
                pending = self._pending_clears.get(relay, set())
                if k == 0:
                    # Clear-all empties the call list only; a pending "remove button" still has to go
                    pending.difference_update({p for p in pending if p[1] in CALL_KINDS})
                else:
                    pending.discard((src, k))
                self._clear_wait_until.pop(relay, None)     # it is answering again
                log.info("Relay %s confirmed clear of %s kind %s", relay, src, k)
            elif ev.get("why") == "no_answer":
                # The hub radio gave up on the whole round: the relay stopped listening or could not reply
                if self._start_clear_wait(relay):
                    log.warning("Relay %s did not answer clears; %d kept for its next heartbeat or %d min",
                                relay, len(self._pending_clears.get(relay, ())), CLEAR_RETRY_WAIT_S // 60)
            elif ev.get("why") == "airtime":
                self._start_clear_wait(relay)
                # Repeats at every check-in until airtime frees up: warn once per relay every 10 min
                now = time.time()
                if now - self._air_clear_warned.get(relay, 0) >= AIR_CLEAR_WARN_S:
                    self._air_clear_warned[relay] = now
                    log.warning("Hub radio held back the clear of %s kind %s for relay %s (hourly airtime limit); "
                                "will resend at its next heartbeat or in %d min (repeats not logged for %d min)",
                                src, k, relay, CLEAR_RETRY_WAIT_S // 60, AIR_CLEAR_WARN_S // 60)
                else:
                    log.debug("Clear of %s kind %s for relay %s still held back for airtime", src, k, relay)
            else:
                self._start_clear_wait(relay)
                log.warning("Relay %s did not confirm clear of %s kind %s; will resend at its next heartbeat "
                            "or in %d min", relay, src, k, CLEAR_RETRY_WAIT_S // 60)
        elif kind == "labeled":
            self._on_labeled(ev)
        elif kind == "alert":
            # Legacy floor relay plugged into the Pi over USB (old firmware): store, nothing to confirm
            self._record(ev, relay=ev.get("relay", "?"), path="usb")
        elif kind == "error":
            log.error("Hub radio error: %s", ev.get("what"))

    def _check_airtime(self, ev: dict, old: dict) -> None:
        """Warn when the hub radio gets near its hourly airtime limit or holds replies back."""
        limit = int(ev.get("air_limit_ms") or 0)
        if not limit:
            return
        used, was = int(ev.get("air_ms") or 0), int(old.get("air_ms") or 0)
        if used >= 0.7 * limit > was:
            log.warning("AIRTIME: hub radio has used %.2f%% of the hour (limit %.1f%%). Check-in replies and clears "
                        "stop at 70%% to keep room for calls.", used / 36000, limit / 36000)
        held, was_held = int(ev.get("air_held") or 0), int(old.get("air_held") or 0)
        if held > was_held:
            log.warning("AIRTIME: hub radio held back %d reply(ies) to stay within the hourly limit (%d since it "
                        "started). Relays retry; nothing is lost, but calls may arrive later.",
                        held - was_held, held)

    def _record(self, ev: dict, relay: str, path: str) -> dict | None:
        req = self.store.record_alert(ev, relay, path, self.key_label(relay, int(ev.get("kind", 0))))
        if req:
            log.info("CALL %s from %s via %s (%s, count %d, %s dBm)", self.request_name(req),
                     self.location(req["src"]), relay, path, req["count"], req["rssi"])
            self.broadcast({"type": "alert", "request": req})
        return req

    def _on_forward(self, ev: dict) -> None:
        src, msg, via = ev["src"].upper(), int(ev["msg"]), ev["via"].upper()
        hops = int(ev.get("hops", 1))
        if int(ev.get("kind", 0)) in BUTTON_KINDS:
            self._on_button_report(ev, src, msg, via, hops)
            return
        backup = bool(ev.get("backup"))
        path = "relay" if hops <= 1 else f"{hops} hops"
        if backup:
            path += " (backup)"
        try:
            req = self._record(ev, relay=via, path=path)
        except sqlite3.Error as exc:
            # Not stored, so not confirmed: the relay keeps the call and retries
            log.error("Could not store call %s #%s: %s. Not confirming it.", src, msg, exc)
            return
        if backup and req is not None:
            log.warning("%s reached the hub through %s on the BACKUP channel: its own floor relay did not answer. "
                        "Check that floor's relay.", self.location(src), via)
        if req is None:
            self.store.note_relay(src, msg, via, path, self.key_label(via, int(ev.get("kind", 0))))
            log.debug("Duplicate forward %s #%s via %s, confirming again", src, msg, via)
        self.send(f"ACK {src} {msg} {via}")
        r = self._touch_relay(via, ev.get("rssi") if hops <= 1 else None)
        if ev.get("listen") and hops <= 1:
            # Only a relay in poll mode asks us to talk after our ACK. Learn it here too: with
            # calls confirmed often it skips heartbeats, so after a hub restart one may not come
            # for a long time, and a clear sent straight away would only waste airtime.
            r["poll"] = True
        self._clears_after_forward(ev, via, hops)

    def _start_clear_wait(self, relay: str) -> bool:
        """A round of clears failed: hold the rest until the relay's next heartbeat, or a few minutes.
        Without this they would go out again after every call, each round using the hub's airtime
        while the relay still cannot answer. Returns True if the wait has just started."""
        now = time.time()
        started = self._clear_wait_until.get(relay, 0) <= now
        if started:
            self._clear_wait_until[relay] = now + CLEAR_RETRY_WAIT_S
        return started

    def _clears_after_forward(self, ev: dict, via: str, hops: int) -> None:
        """A relay in poll mode that sends a forward with "listen" hears us right after our ACK
        (it counts the forward as a check-in), so its pending clears go out now, unless a round
        failed a moment ago (then they wait for a heartbeat or CLEAR_RETRY_WAIT_S)."""
        if time.time() < self._clear_wait_until.get(via, 0):
            return
        if ev.get("listen") and hops <= 1:
            for cmd in self._downlink(via, {}, clear_limit=3):
                self.send(cmd)

    def _on_button_report(self, ev: dict, src: str, msg: int, via: str, hops: int) -> None:
        """A relay's button status report: store it, then confirm it like a call."""
        try:
            res = self.store.record_button_event(ev, via)
        except sqlite3.Error as exc:
            log.error("Could not store button report %s #%s: %s. Not confirming it.", src, msg, exc)
            return
        self.send(f"ACK {src} {msg} {via}")
        self._touch_relay(via, ev.get("rssi") if hops <= 1 else None)
        self._clears_after_forward(ev, via, hops)
        if res is None:
            log.debug("Duplicate button report %s #%s via %s, confirming again", src, msg, via)
            return
        button, changed = res
        state = BUTTON_STATES.get(button["state"], button["state"])
        batt = f", {button['batt']} mV" if button["batt"] else ""
        if changed and button["state"] in BUTTON_PROBLEMS:
            log.warning("BUTTON %s: %s (relay %s%s)", self.location(src), state, via, batt)
        else:
            log.info("Button %s: %s (relay %s%s)", self.location(src), state, via, batt)
        self.broadcast({"type": "button", "button": self._button_view(button), "changed": changed})

    def _on_direct(self, ev: dict) -> None:
        try:
            self._record(ev, relay="HUB", path="direct")
        except sqlite3.Error as exc:
            log.error("Could not store directly heard call: %s", exc)

    def _on_heartbeat(self, ev: dict) -> None:
        relay = ev["relay"].upper()
        r = self._touch_relay(relay, ev.get("rssi"))
        poll = bool(ev.get("poll"))
        r.update({"seq": ev.get("seq"), "queue": ev.get("queue"), "open": ev.get("open"), "up_min": ev.get("up_min"),
                  "poll": poll})
        # A heartbeat is the relay's own check-in: a good moment to try waiting clears again
        self._clear_wait_until.pop(relay, None)
        if ev.get("queue"):
            log.info("Relay %s is holding %s call(s) for the hub", relay, ev["queue"])
        # Older firmware has no "ack"/"listen" fields and always wants a reply.
        ack = ev.get("ack", True)
        if poll:
            # The relay hears us only now, at the hub-link SF, and only if it says it is listening.
            # Clears also prove the hub is alive, so they replace the HB_ACK and save airtime.
            if ev.get("listen", ack):
                cmds = self._downlink(relay, ev, clear_limit=3)
                for cmd in cmds:
                    self.send(cmd)
                if ack and not cmds:
                    self.send(f"HBACK {relay} {ev.get('seq')}")
        elif ack:
            self.send(f"HBACK {relay} {ev.get('seq')}")
            # Only while the relay is waiting for our reply is it sure to be listening for clears
            for cmd in self._downlink(relay, ev, clear_limit=4):
                self.send(cmd)
        self.broadcast(None)

    def _downlink(self, relay: str, ev: dict, clear_limit: int) -> list[str]:
        """What to send in one listen window of a relay: its clears, or when it has none, the keys
        of its label set it has not confirmed (all six fit: the relay keeps listening after each)."""
        clears = self._screen_fixes(relay, ev, limit=clear_limit)
        if clears:
            return clears
        if time.time() < self._clear_wait_until.get(relay, 0):
            return []
        return self._label_commands(relay)

    def _label_commands(self, relay: str) -> list[str]:
        keys = sorted(self._pending_labels.get(relay, ()))
        if not keys:
            return []
        ls = self.store.label_sets().get(relay)
        if not ls:
            self._pending_labels.pop(relay, None)
            return []
        now = time.time()
        rounds = self._label_rounds.get(relay, 0)
        wait = LABEL_INFLIGHT_S if rounds < LABEL_FAST_ROUNDS else LABEL_RETRY_S
        if now - self._labels_sent.get(relay, 0) < wait:
            return []       # still with the hub radio, or slowed down after rounds that went unconfirmed
        self._labels_sent[relay] = now
        self._label_rounds[relay] = rounds + 1
        if rounds == LABEL_FAST_ROUNDS:
            log.warning("Relay %s has not confirmed key labels v%d after %d rounds; trying every %d min from now. "
                        "Check that the hub radio runs the current firmware.", relay, ls["version"], rounds,
                        LABEL_RETRY_S // 60)
        log.info("Sending %d key label(s) of set v%d to relay %s", len(keys), ls["version"], relay)
        return [label_command(relay, ls["version"], ls["keys"][k - 1]) for k in keys]

    def _on_labeled(self, ev: dict) -> None:
        """The hub radio's report on one LABEL: confirmed (with the version the relay now uses) or not."""
        relay, key, ver = ev.get("relay", "").upper(), int(ev.get("key", 0)), int(ev.get("ver", 0))
        ls = self.store.label_sets().get(relay)
        if not ls or ver != ls["version"]:
            log.debug("Report on an old label (relay %s key %s v%s) ignored", relay, key, ver)
            return
        if not ev.get("ok"):
            if ev.get("why") == "replaced":
                return
            if self._label_rounds.get(relay, 0) < LABEL_FAST_ROUNDS:
                self._labels_sent.pop(relay, None)  # the next window after the wait may send again
            self._start_clear_wait(relay)
            log.warning("Relay %s did not confirm key %s label (%s); will resend at its next check-in", relay, key,
                        ev.get("why") or "no answer")
            return
        self._clear_wait_until.pop(relay, None)
        self._label_rounds.pop(relay, None)         # progress: back to the fast rounds
        pending = self._pending_labels.setdefault(relay, set())
        pending.discard(key)
        have = ev.get("have")
        if have is not None and int(have) == ver:
            if ls["in_use"] != ver:
                self.store.set_labels_in_use(relay, ver)
                log.info("Relay %s is using key labels v%d; buttons update at their next press or check-in",
                         relay, ver)
            self._pending_labels.pop(relay, None)
            self._labels_sent.pop(relay, None)
        elif not pending:
            # Every key confirmed but the relay is not using the set: it restarted half way. Again.
            log.warning("Relay %s confirmed all keys but still uses v%s; sending set v%d again", relay, have, ver)
            self._pending_labels[relay] = set(range(1, KEYS + 1))
            self._labels_sent.pop(relay, None)
        self.broadcast({"type": "labels", "relay": relay})

    def _screen_fixes(self, relay: str, ev: dict, limit: int) -> list[str]:
        """CLEAR commands that make the relay's screen match the dashboard (clears not yet confirmed)."""
        pending = self._pending_clears.get(relay)
        # Nothing open here for that relay, and nothing on its way to be stored: one clear-all does it
        if int(ev.get("open") or 0) > 0 and int(ev.get("queue") or 0) == 0 \
                and self.store.open_count_for_relay(relay) == 0:
            log.info("Relay %s shows %s call(s) the hub has already handled; clearing its list", relay, ev["open"])
            return [f"CLEAR {relay} 0 0"]
        if pending:
            log.info("Sending %d of %d pending clear(s) to relay %s", min(limit, len(pending)), len(pending), relay)
            return [f"CLEAR {relay} {src} {kind}" for src, kind in sorted(pending)[:limit]]
        return []

    def _touch_relay(self, relay: str, rssi) -> dict:
        r = self._relays.setdefault(relay, {"id": relay, "first_seen": time.time()})
        r["last_seen"] = time.time()
        if rssi is not None:
            r["rssi"] = rssi
        return r

    def set_serial(self, connected: bool, port: str | None = None, writer=None) -> None:
        self._radio["serial"] = connected
        self._radio["port"] = port
        self._writer = writer if connected else None
        self.broadcast(None)

    # --- Hub -> radio ---------------------------------------------------------

    def send(self, cmd: str) -> bool:
        writer = self._writer
        if writer is None:
            return False
        try:
            writer(frame(cmd))
            return True
        except Exception as exc:  # Serial errors surface in the reader thread too
            log.warning("Failed to send %r to hub radio: %s", cmd, exc)
            return False

    def handle_request(self, req_id: int, user: str | None = None) -> dict | None:
        req = self.store.handle(req_id, user)
        if req:
            log.info("Handled %s from %s after %.0f s%s", self.request_name(req),
                     self.location(req["src"]), req["handled_at"] - req["first_seen"], f" by {user}" if user else "")
            if re.fullmatch(r"[0-9A-F]{4}", req["relay"] or "") and req["relay"] != HUB_ID:
                # Remember it until the relay confirms, so a clear made while the radio is away is not lost
                self._pending_clears.setdefault(req["relay"], set()).add((req["src"], req["kind"]))
                if self._relays.get(req["relay"], {}).get("poll"):
                    # Hub link on another SF: the relay hears us only right after its next check-in
                    log.info("Clear for %s will go to relay %s at its next check-in", req["src"], req["relay"])
                elif not self.send(f"CLEAR {req['relay']} {req['src']} {req['kind']}"):
                    log.warning("Hub radio not connected; clear for %s kept until relay %s checks in",
                                req["src"], req["relay"])
            self.broadcast({"type": "handled", "request": req})
        return req

    def remove_button(self, src: str, user: str | None = None) -> dict | None:
        """Dashboard: a button taken out of service. Its relay is told to stop expecting it."""
        button = self.store.remove_button(src)
        if button:
            relay = button["relay"]
            log.info("Button %s removed from service%s; telling relay %s", self.location(button["src"]),
                     f" by {user}" if user else "", relay)
            self._pending_clears.setdefault(relay, set()).add((button["src"], BTN_MISSING))
            if not self._relays.get(relay, {}).get("poll"):
                self.send(f"CLEAR {relay} {button['src']} {BTN_MISSING}")
            self.broadcast({"type": "button_removed", "button": self._button_view(button)})
        return button

    # --- Key labels -------------------------------------------------------------

    def labels_for(self, relay: str) -> list[dict]:
        """The floor's keys as staff last saved them (what the settings page edits)."""
        ls = self.store.label_sets().get(relay)
        return ls["keys"] if ls else DEFAULT_LABELS

    def labels_in_use(self, relay: str) -> list[dict]:
        """The floor's keys as the relay is using them now: the last set it confirmed, or factory."""
        ls = self.store.label_sets().get(relay)
        return (ls or {}).get("in_use_keys") or DEFAULT_LABELS

    def key_label(self, relay: str, kind: int) -> str | None:
        """What key `kind` means on that relay's floor now; None for non-call kinds or the hub itself."""
        if kind not in CALL_KINDS or relay == "HUB":
            return None
        return self.labels_in_use(relay)[kind - 1]["name"]

    def request_name(self, req: dict) -> str:
        return req.get("label") or KIND_NAMES.get(req["kind"], str(req["kind"]))

    def set_labels(self, relay: str, keys: list[dict], user: str | None = None) -> dict:
        """Dashboard: new meaning for keys 2..6 of one floor. Raises ValueError with a message for staff."""
        relay = relay.upper()
        clean = check_labels(keys)
        ls, changes = self.store.save_label_set(relay, clean, user)
        if not changes:
            return self._label_view(relay, ls)
        for c in changes:
            b, a = c["before"], c["after"]
            log.info("KEYS relay %s v%d: key %d %r -> %r%s%s by %s", relay, ls["version"], c["key"], b["name"],
                     a["name"], "" if a["enabled"] else " (off)", " URGENT" if a["urgent"] else "", user or "?")
        self._pending_labels[relay] = set(range(1, KEYS + 1))
        self._labels_sent.pop(relay, None)
        self._label_rounds.pop(relay, None)         # a new set starts with fast rounds again
        if not self._relays.get(relay, {}).get("poll") and self._writer is not None:
            # Same SF as the hub: the relay hears us at any time
            for cmd in self._label_commands(relay):
                self.send(cmd)
        else:
            log.info("Key labels v%d for relay %s go out at its next check-in", ls["version"], relay)
        view = self._label_view(relay, ls)
        self.broadcast({"type": "labels", "relay": relay})
        return view

    def _label_view(self, relay: str, ls: dict | None) -> dict:
        pending = self._pending_labels.get(relay, set())
        return {
            "relay": relay,
            "name": self.devices.get(relay, f"Relay {relay}"),
            "keys": ls["keys"] if ls else DEFAULT_LABELS,
            "version": ls["version"] if ls else 0,
            "in_use": ls["in_use"] if ls else 0,
            "updated": ls["updated"] if ls else None,
            "updated_by": ls["updated_by"] if ls else None,
            "keys_waiting": len(pending),
        }

    def label_views(self) -> list[dict]:
        """One entry per floor relay: seen on the radio, named in devices.json, or with a label set."""
        sets = self.store.label_sets()
        relays = set(self._relays) | set(sets)
        for dev_id in self.devices:
            try:
                if RELAY_ID_RANGE[0] <= int(dev_id, 16) <= RELAY_ID_RANGE[1]:
                    relays.add(dev_id)
            except ValueError:
                pass
        return [self._label_view(r, sets.get(r)) for r in sorted(relays)]

    # --- Dashboard ------------------------------------------------------------

    def location(self, src: str) -> str:
        return self.devices.get(src, f"Patient {src}")

    def _button_view(self, b: dict) -> dict:
        return {**b, "name": self.location(b["src"]), "state_name": BUTTON_STATES.get(b["state"], str(b["state"]))}

    def buttons(self) -> list[dict]:
        """Every button a relay has reported, plus buttons named in devices.json that none has reported yet."""
        reported = [self._button_view(b) for b in self.store.buttons()]
        known = {b["src"] for b in self.store.buttons(include_removed=True)}   # removed ones stay hidden
        relay_ids = {r for r in self._relays}
        for dev_id in sorted(self.devices):
            try:
                n = int(dev_id, 16)
            except ValueError:
                continue
            if PATIENT_ID_RANGE[0] <= n <= PATIENT_ID_RANGE[1] and dev_id not in known and dev_id not in relay_ids:
                reported.append({"src": dev_id, "name": self.devices[dev_id], "state": 0,
                                 "state_name": BUTTON_STATES[0], "relay": None, "batt": None,
                                 "since": None, "last_report": None})
        return reported

    def radio_online(self) -> bool:
        return self._radio["serial"] and (time.time() - self._radio["last_seen"]) < RADIO_OFFLINE_S

    def relays(self) -> list[dict]:
        now = time.time()
        return [{**r, "online": (now - r["last_seen"]) < self.relay_timeout_s,
                 "quiet": RELAY_QUIET_S <= (now - r["last_seen"]) < self.relay_timeout_s,
                 "name": self.devices.get(r["id"], f"Relay {r['id']}")}
                for r in sorted(self._relays.values(), key=lambda r: r["id"])]

    def snapshot(self) -> dict:
        return {
            "now": time.time(),
            "relay": {**self._radio, "online": self.radio_online()},
            "relays": self.relays(),
            "requests": [self._request_view(r) for r in self.store.open_requests()],
            "history": self.store.history(),
            "devices": self.devices,
            "kinds": KIND_NAMES,
            "buttons": self.buttons(),
            "labels": self.label_views(),
            "label_changes": self.store.label_changes(),
            "icons": ICONS,
        }

    def _request_view(self, r: dict) -> dict:
        """An open call plus what its key looks like on that floor now (icon, urgent)."""
        if r["kind"] not in CALL_KINDS or r["relay"] == "HUB":
            return {**r, "icon": DEFAULT_LABELS[r["kind"] - 1]["icon"] if r["kind"] in CALL_KINDS else 0,
                    "urgent": r["kind"] == 1}
        k = self.labels_in_use(r["relay"])[r["kind"] - 1]
        return {**r, "icon": k["icon"], "urgent": r["kind"] == 1 or k["urgent"]}

    def subscribe(self) -> queue.Queue:
        q: queue.Queue = queue.Queue(maxsize=50)
        with self._subs_lock:
            self._subs.append(q)
        return q

    def unsubscribe(self, q: queue.Queue) -> None:
        with self._subs_lock:
            self._subs.remove(q)

    def broadcast(self, event: dict | None) -> None:
        msg = json.dumps({"event": event, "state": self.snapshot()})
        with self._subs_lock:
            for q in self._subs:
                try:
                    q.put_nowait(msg)
                except queue.Full:
                    pass  # Stalled browser; it gets a fresh snapshot on reconnect

    def check_online_change(self) -> None:
        current = {"hub radio": self.radio_online()}
        current.update({f"relay {r['id']}": r["online"] for r in self.relays()})
        changed = False
        for name, online in current.items():
            if self._online_state.get(name) != online:
                if name in self._online_state or not online:
                    (log.info if online else log.warning)("%s %s", name.capitalize(), "ONLINE" if online else "OFFLINE")
                self._online_state[name] = online
                changed = True
        if changed:
            self.broadcast(None)


# --- Serial link -----------------------------------------------------------------

def find_port() -> str | None:
    for pattern in ("/dev/serial/by-id/*CP210*", "/dev/serial/by-id/*Silicon_Labs*",
                    "/dev/ttyUSB*", "/dev/ttyACM*"):
        matches = sorted(glob.glob(pattern))
        if matches:
            return matches[0]
    return None


def serial_loop(hub: Hub, port_arg: str | None, baud: int) -> None:
    import serial  # pyserial; imported here so --demo works without it

    while True:
        port = port_arg or find_port()
        if not port:
            hub.set_serial(False)
            time.sleep(3)
            continue

        ser = serial.Serial()
        ser.port = port
        ser.baudrate = baud
        ser.timeout = 1
        # Keep DTR/RTS released: on the Heltec they drive EN/IO0, and asserting them resets the board
        ser.dtr = False
        ser.rts = False
        try:
            ser.open()
        except (serial.SerialException, OSError) as exc:
            log.warning("Cannot open %s: %s (retrying)", port, exc)
            hub.set_serial(False)
            time.sleep(3)
            continue

        write_lock = threading.Lock()

        def write(data: str, ser=ser) -> None:
            with write_lock:
                ser.write(data.encode())

        log.info("Connected to hub radio on %s", port)
        hub.set_serial(True, port, write)
        hub.send("PING")
        try:
            while True:
                raw = ser.readline()
                if raw:
                    hub.on_line(raw.decode("utf-8", "replace").strip())
        except (serial.SerialException, OSError) as exc:
            log.warning("Serial link to hub radio lost: %s", exc)
        finally:
            hub.set_serial(False)
            try:
                ser.close()
            except Exception:
                pass
        time.sleep(2)


def ping_loop(hub: Hub) -> None:
    while True:
        hub.send("PING")
        for _ in range(PING_INTERVAL_S):
            hub.check_online_change()
            time.sleep(1)


def demo_loop(hub: Hub) -> None:
    """Fake hub radio and two relays, for trying the dashboard without hardware."""
    def radio_says(body: dict) -> None:
        hub.on_line(frame(json.dumps(body, separators=(",", ":"))).strip())

    to_radio: queue.Queue = queue.Queue()

    def demo_write(data: str) -> None:
        log.info("demo radio <- %s", data.strip())
        body, _ = unframe(data.strip())
        if body:
            to_radio.put(body)

    hub.set_serial(True, "demo", demo_write)
    staged: dict[str, tuple[int, set[int]]] = {}    # relay -> (label version being received, keys)
    in_use: dict[str, int] = {}
    srcs = {"0201": "F201", "0202": "F201", "0203": "F201", "0301": "F301"}
    started = time.time()
    msgs = {s: random.randint(0, 60000) for s in srcs}
    next_alert = time.time() + 3
    next_hb = 0.0
    seq = 0
    evt = random.randint(0, 60000)
    for src, relay in srcs.items():
        evt += 1
        state = {"0202": BTN_LOW_BATT, "0203": BTN_MISSING}.get(src, BTN_OK)
        radio_says({"ev": "fwd", "src": src, "msg": evt, "kind": state, "hops": 1, "via": relay,
                    "batt": 3420 if state == BTN_LOW_BATT else random.randint(3800, 4100), "rssi": -70})
    while True:
        now = time.time()
        # Demo relays answer LABEL commands the way the firmware does (the set is used once all six arrived)
        while not to_radio.empty():
            parts = to_radio.get().split()
            if parts[0] == "LABEL" and len(parts) == 7:
                relay, key, ver = parts[1], int(parts[2]), int(parts[3])
                v, got = staged.get(relay, (0, set()))
                if v != ver:
                    v, got = ver, set()
                got.add(key)
                staged[relay] = (v, got)
                if len(got) == KEYS:
                    in_use[relay] = ver
                radio_says({"ev": "labeled", "relay": relay, "key": key, "ver": ver, "ok": True,
                            "have": in_use.get(relay, 0)})
        radio_says({"ev": "status", "radio": HUB_ID, "uptime": int(now - started)})
        if now >= next_hb:
            seq += 1
            for relay in sorted(set(srcs.values())):
                radio_says({"ev": "hb", "relay": relay, "seq": seq, "queue": 0, "open": 0, "ack": seq % 7 == 1,
                            "listen": True, "poll": True,
                            "up_min": int((now - started) / 60), "rssi": random.randint(-95, -60)})
            next_hb = now + 20
        if now >= next_alert:
            src = random.choice(list(srcs))
            msgs[src] += 1
            backup = random.random() < 0.15
            via = ("F301" if srcs[src] == "F201" else "F201") if backup else srcs[src]
            radio_says({"ev": "fwd", "src": src, "msg": msgs[src], "kind": random.choice([1, 2, 2, 3, 3, 4, 5, 6]),
                        "hops": 1, "via": via, "backup": backup, "batt": 3910, "rssi": random.randint(-95, -55)})
            next_alert = now + random.uniform(8, 25)
        time.sleep(1)


# --- Dashboard users and sessions ----------------------------------------------------

def hash_password(password: str, salt: bytes | None = None, iterations: int = PBKDF2_ITERATIONS) -> dict:
    salt = salt or secrets.token_bytes(16)
    digest = hashlib.pbkdf2_hmac("sha256", password.encode("utf-8"), salt, iterations)
    return {"salt": salt.hex(), "hash": digest.hex(), "iterations": iterations}


class Auth:
    """Dashboard login. Users live in a JSON file of salted PBKDF2-SHA256 hashes; sessions in memory.

    The file is re-read at every login, so --add-user works while the hub is running.
    """

    def __init__(self, users_path: Path, enabled: bool = True):
        self.users_path = users_path
        self.enabled = enabled
        self._sessions: dict[str, tuple[str, float]] = {}
        self._fails: dict[str, list[float]] = {}
        self._lock = threading.Lock()
        self._dummy = hash_password("not-a-real-password")

    # --- users file ---

    def users(self) -> dict[str, dict]:
        try:
            return json.loads(self.users_path.read_text(encoding="utf-8")).get("users", {})
        except FileNotFoundError:
            return {}
        except (OSError, ValueError) as exc:
            log.error("Cannot read %s: %s", self.users_path, exc)
            return {}

    def has_users(self) -> bool:
        return bool(self.users())

    def set_user(self, name: str, password: str) -> None:
        users = self.users()
        users[name] = hash_password(password)
        self._write(users)

    def remove_user(self, name: str) -> bool:
        users = self.users()
        if users.pop(name, None) is None:
            return False
        self._write(users)
        with self._lock:
            self._sessions = {t: s for t, s in self._sessions.items() if s[0] != name}
        return True

    def _write(self, users: dict) -> None:
        tmp = self.users_path.with_suffix(".tmp")
        tmp.write_text(json.dumps({"users": users}, indent=2), encoding="utf-8")
        try:
            os.chmod(tmp, 0o600)
        except OSError:
            pass
        os.replace(tmp, self.users_path)

    # --- login ---

    def locked_out(self, addr: str) -> bool:
        now = time.time()
        with self._lock:
            fails = [t for t in self._fails.get(addr, []) if now - t < LOGIN_FAIL_WINDOW_S]
            self._fails[addr] = fails
            return len(fails) >= LOGIN_FAILS_MAX

    def login(self, name: str, password: str, addr: str) -> str | None:
        """Returns a session token, or None for a wrong name/password or a locked-out address."""
        if self.locked_out(addr):
            return None
        rec = self.users().get(name)
        # Same work whether or not the user exists
        ref = rec or self._dummy
        try:
            got = hash_password(password, bytes.fromhex(ref["salt"]), int(ref["iterations"]))["hash"]
            ok = rec is not None and hmac.compare_digest(got, ref["hash"])
        except (KeyError, ValueError):
            ok = False
        if not ok:
            with self._lock:
                self._fails.setdefault(addr, []).append(time.time())
            log.warning("Failed dashboard login for %r from %s", name, addr)
            return None
        token = secrets.token_urlsafe(32)
        with self._lock:
            self._fails.pop(addr, None)
            self._sessions[token] = (name, time.time() + SESSION_S)
        log.info("Dashboard login: %s from %s", name, addr)
        return token

    def user_for(self, token: str | None) -> str | None:
        if not token:
            return None
        with self._lock:
            s = self._sessions.get(token)
            if not s:
                return None
            if s[1] < time.time():
                del self._sessions[token]
                return None
            return s[0]

    def logout(self, token: str | None) -> None:
        with self._lock:
            self._sessions.pop(token or "", None)


# --- HTTP ------------------------------------------------------------------------

class Handler(BaseHTTPRequestHandler):
    hub: Hub
    auth: Auth
    server_version = "CareConnectHub/2.0"

    def log_message(self, fmt: str, *args) -> None:
        log.debug("%s %s", self.address_string(), fmt % args)

    # --- auth helpers ---

    def _token(self) -> str | None:
        for part in (self.headers.get("Cookie") or "").split(";"):
            k, _, v = part.strip().partition("=")
            if k == COOKIE:
                return v
        return None

    def _user(self) -> str | None:
        """Logged-in user, "" when login is switched off, None when not logged in."""
        if not self.auth.enabled:
            return ""
        return self.auth.user_for(self._token())

    def _require_user(self, page: bool) -> str | None:
        user = self._user()
        if user is not None:
            return user
        if not self.auth.has_users():
            body = (b"<!doctype html><meta charset=utf-8><title>CareConnect setup</title>"
                    b"<p style='font:18px system-ui;margin:40px'>No dashboard users yet. On the Pi run:<br><br>"
                    b"<code>cd ~/careconnect-hub &amp;&amp; python3 careconnect_hub.py --add-user nurse</code><br><br>"
                    b"then reload this page. Calls are still being stored meanwhile.</p>")
            if page:
                self._send(HTTPStatus.SERVICE_UNAVAILABLE, body, "text/html; charset=utf-8")
            else:
                self._json(HTTPStatus.SERVICE_UNAVAILABLE, {"error": "No dashboard users configured"})
        elif page:
            self._redirect("/login")
        else:
            self._json(HTTPStatus.UNAUTHORIZED, {"error": "Login required"})
        return None

    def _redirect(self, where: str, cookie: str | None = None) -> None:
        self.send_response(HTTPStatus.SEE_OTHER)
        self.send_header("Location", where)
        if cookie is not None:
            self.send_header("Set-Cookie", cookie)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def _client(self) -> str:
        return self.client_address[0]

    # --- routes ---

    def do_GET(self) -> None:
        path = self.path.split("?", 1)[0]
        if path == "/login":
            self._send(HTTPStatus.OK, (HERE / "static" / "login.html").read_bytes(), "text/html; charset=utf-8")
            return
        page = path in ("/", "/index.html")
        user = self._require_user(page)
        if user is None:
            return
        if page:
            self._send(HTTPStatus.OK, (HERE / "static" / "index.html").read_bytes(), "text/html; charset=utf-8")
        elif path == "/api/state":
            self._json(HTTPStatus.OK, self.hub.snapshot())
        elif path == "/api/me":
            self._json(HTTPStatus.OK, {"user": user, "login": self.auth.enabled})
        elif path == "/events":
            self._sse()
        else:
            self.send_error(HTTPStatus.NOT_FOUND)

    def do_POST(self) -> None:
        if self.path == "/login":
            self._login()
            return
        if self.path == "/logout":
            self.auth.logout(self._token())
            self._redirect("/login", f"{COOKIE}=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict")
            return
        user = self._require_user(page=False)
        if user is None:
            return
        lab = re.fullmatch(r"/api/labels/([0-9A-Fa-f]{4})", self.path)
        if lab:
            self._set_labels(lab.group(1), user or None)
            return
        b = re.fullmatch(r"/api/buttons/([0-9A-Fa-f]{4})/remove", self.path)
        if b:
            button = self.hub.remove_button(b.group(1), user or None)
            if button:
                self._json(HTTPStatus.OK, button)
            else:
                self._json(HTTPStatus.CONFLICT, {"error": "Button not found or already removed"})
            return
        m = re.fullmatch(r"/api/requests/(\d+)/handle", self.path)
        if not m:
            self.send_error(HTTPStatus.NOT_FOUND)
            return
        req = self.hub.handle_request(int(m.group(1)), user or None)
        if req:
            self._json(HTTPStatus.OK, req)
        else:
            self._json(HTTPStatus.CONFLICT, {"error": "Request not found or already handled"})

    def _set_labels(self, relay: str, user: str | None) -> None:
        if not (self.headers.get("Content-Type") or "").startswith("application/json"):
            self._json(HTTPStatus.UNSUPPORTED_MEDIA_TYPE, {"error": "Send JSON"})
            return
        length = int(self.headers.get("Content-Length") or 0)
        if length > 8192:
            self._json(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, {"error": "Too large"})
            return
        try:
            body = json.loads(self.rfile.read(length).decode("utf-8"))
            view = self.hub.set_labels(relay, body.get("keys") if isinstance(body, dict) else None, user)
        except (ValueError, UnicodeDecodeError) as exc:     # json.JSONDecodeError is a ValueError
            self._json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
            return
        self._json(HTTPStatus.OK, view)

    def _login(self) -> None:
        length = min(int(self.headers.get("Content-Length") or 0), 4096)
        form = parse_qs(self.rfile.read(length).decode("utf-8", "replace"))
        name = (form.get("username") or [""])[0].strip()
        password = (form.get("password") or [""])[0]
        if self.auth.locked_out(self._client()):
            self._redirect("/login?e=locked")
            return
        token = self.auth.login(name, password, self._client())
        if not token:
            self._redirect("/login?e=locked" if self.auth.locked_out(self._client()) else "/login?e=bad")
            return
        self._redirect("/", f"{COOKIE}={token}; Path=/; Max-Age={SESSION_S}; HttpOnly; SameSite=Strict")

    def _send(self, status: HTTPStatus, body: bytes, content_type: str) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def _json(self, status: HTTPStatus, obj) -> None:
        self._send(status, json.dumps(obj).encode(), "application/json")

    def _sse(self) -> None:
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Cache-Control", "no-cache")
        self.end_headers()
        q = self.hub.subscribe()
        try:
            self._sse_write(json.dumps({"event": None, "state": self.hub.snapshot()}))
            while True:
                try:
                    self._sse_write(q.get(timeout=SSE_KEEPALIVE_S))
                except queue.Empty:
                    self.wfile.write(b": keepalive\n\n")
                    self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            pass
        finally:
            self.hub.unsubscribe(q)

    def _sse_write(self, data: str) -> None:
        self.wfile.write(f"data: {data}\n\n".encode())
        self.wfile.flush()


def load_devices(path: Path) -> dict[str, str]:
    if not path.exists():
        return {}
    devices = json.loads(path.read_text(encoding="utf-8"))
    return {k.upper(): v for k, v in devices.items() if not k.startswith("_")}


def main() -> None:
    parser = argparse.ArgumentParser(description="CareConnect nurse call hub (Raspberry Pi)")
    parser.add_argument("--port", help="Hub radio serial port (default: auto-detect CP210x / ttyUSB)")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--http-port", type=int, default=8080)
    parser.add_argument("--db", type=Path, default=HERE / "careconnect.db")
    parser.add_argument("--devices", type=Path, default=HERE / "devices.json",
                        help="JSON map of device ID to room/bed (patients) or floor (relays)")
    parser.add_argument("--relay-timeout", type=float, default=RELAY_OFFLINE_S,
                        help="Seconds without a check-in before a relay is shown offline")
    parser.add_argument("--demo", action="store_true", help="Simulate the hub radio (no hardware needed)")
    parser.add_argument("--users", type=Path, default=HERE / "users.json",
                        help="Dashboard users file (salted password hashes)")
    parser.add_argument("--add-user", metavar="NAME", help="Add a dashboard user or change their password, then exit")
    parser.add_argument("--remove-user", metavar="NAME", help="Remove a dashboard user, then exit")
    parser.add_argument("--no-login", action="store_true",
                        help="Dashboard without a login (bench tests only; anyone on the network can use it)")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args()

    logging.basicConfig(level=logging.DEBUG if args.verbose else logging.INFO,
                        format="%(asctime)s %(levelname)-7s %(message)s")

    auth = Auth(args.users, enabled=not (args.no_login or args.demo))
    if args.add_user:
        name = args.add_user.strip()
        if not re.fullmatch(r"[A-Za-z0-9._-]{1,32}", name):
            raise SystemExit("User name: 1-32 letters, digits, dot, dash or underscore")
        pw = getpass.getpass(f"New password for {name}: ")
        if len(pw) < 8:
            raise SystemExit("Use at least 8 characters")
        if pw != getpass.getpass("Repeat it: "):
            raise SystemExit("The two passwords differ; nothing changed")
        auth.set_user(name, pw)
        print(f"Saved {name} in {args.users}. Running hubs pick it up at the next login.")
        return
    if args.remove_user:
        print("Removed" if auth.remove_user(args.remove_user) else "No such user", args.remove_user)
        return
    if not auth.enabled:
        log.warning("Dashboard login is OFF%s: anyone on the network can see and handle calls",
                    " (demo mode)" if args.demo else "")
    elif not auth.has_users():
        log.error("No dashboard users yet: the dashboard shows a setup page. Calls are still stored. "
                  "Add one with: python3 careconnect_hub.py --add-user nurse")

    hub = Hub(Store(args.db), load_devices(args.devices), args.relay_timeout)
    if args.demo:
        threading.Thread(target=demo_loop, args=(hub,), daemon=True).start()
    else:
        threading.Thread(target=serial_loop, args=(hub, args.port, args.baud), daemon=True).start()
    threading.Thread(target=ping_loop, args=(hub,), daemon=True).start()

    Handler.hub = hub
    Handler.auth = auth
    server = ThreadingHTTPServer(("0.0.0.0", args.http_port), Handler)
    server.daemon_threads = True
    log.info("Dashboard on http://0.0.0.0:%d%s", args.http_port, "  (DEMO MODE)" if args.demo else "")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
