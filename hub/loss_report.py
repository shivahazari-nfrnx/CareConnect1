#!/usr/bin/env python3
"""
CareConnect data-loss report for the automatic test calls (patient firmware built with
cc_build.ps1 ... -AutoTest <seconds>).

Every call a patient button makes has a message number that counts up by one. The Pi stores
each call once (table `alerts` in careconnect.db). So for each button, a gap in the stored
numbers is a call the hub never got. This report lists those gaps, per button:

    python3 loss_report.py                       # last 24 hours, all buttons
    python3 loss_report.py --hours 3 --src 1001 1002 1003
    python3 loss_report.py --since "2026-11-11 15:00" --csv calls.csv

Read it together with the button's own counts (OLED bottom line, or the AUTOTEST lines in
its serial log):
  * a gap where the button says FAILED  -> the button knew: no relay confirmed it (radio range
    or interference). Not silent loss, but the call did not get through.
  * a gap where the button says OK      -> SILENT LOSS: a relay confirmed it, but it never
    reached the Pi. This is the number that must stay at 0.
A check-in also uses a message number, but the relay keeps check-ins to itself (it reports a
button's status, not each check-in), so the Pi never stores them. A gap is therefore counted as
check-ins, not as lost calls, as far as the time between the two calls around it allows: one
check-in per --checkin-min minutes (default 10; buttons check in every 15 min, auto-test buttons
only after long quiet spells). On 19 Dec this made two check-ins of board 1003 look like lost
calls. After a power-on (or the keys 2+3 label gesture) one gap of 1 is normal too; the report
marks the first number as the start and does not count anything before it.
"""
import argparse
import csv
import sqlite3
import statistics
import sys
import time
from datetime import datetime
from pathlib import Path

HERE = Path(__file__).resolve().parent
CALL_KINDS = range(1, 7)
WRAP = 1 << 16
# A jump this big between two calls is a restart (the button picks a random number at power-on)
RESTART_JUMP = 1000


def parse_args(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    p.add_argument("--db", type=Path, default=HERE / "careconnect.db")
    p.add_argument("--hours", type=float, default=24.0, help="look back this many hours (default 24)")
    p.add_argument("--since", help='start time instead of --hours, e.g. "2026-11-11 15:00"')
    p.add_argument("--src", nargs="*", help="button IDs to check (default: all), e.g. 1001 1002")
    p.add_argument("--csv", type=Path, help="also write every stored call to this CSV file")
    p.add_argument("--checkin-min", type=float, default=10.0,
                   help="shortest time between two check-ins, in minutes (default 10)")
    return p.parse_args(argv)


def sessions(msgs):
    """Split one button's message numbers (in arrival order) into runs between restarts."""
    runs, cur = [], []
    for m in msgs:
        if cur:
            step = (m - cur[-1]) % WRAP
            if step == 0:
                continue                    # same message stored twice: cannot happen, ignore
            if step > RESTART_JUMP:
                runs.append(cur)
                cur = []
        cur.append(m)
    if cur:
        runs.append(cur)
    return runs


def gaps(run):
    """Missing numbers inside one run (wrap-safe). Returns (expected, missing list)."""
    missing = []
    for a, b in zip(run, run[1:]):
        step = (b - a) % WRAP
        missing.extend((a + k) % WRAP for k in range(1, step))
    expected = (run[-1] - run[0]) % WRAP + 1 if run else 0
    return expected, missing


def checkins_possible(dt_s: float, checkin_min: float) -> int:
    """How many check-ins fit between two calls dt_s apart."""
    return int(dt_s // (checkin_min * 60)) if checkin_min > 0 else 0


def report(db: Path, since: float, srcs=None, csv_path: Path | None = None, out=sys.stdout,
           checkin_min: float = 10.0) -> dict:
    con = sqlite3.connect(f"file:{db}?mode=ro", uri=True)
    con.row_factory = sqlite3.Row
    q = "SELECT src, msg, kind, relay, path, rssi, batt, ts FROM alerts WHERE ts >= ?"
    args = [since]
    if srcs:
        q += " AND src IN (%s)" % ",".join("?" * len(srcs))
        args += [s.upper() for s in srcs]
    rows = [dict(r) for r in con.execute(q + " ORDER BY src, ts", args) if r["kind"] in CALL_KINDS]
    con.close()

    if csv_path:
        with open(csv_path, "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=["time", "src", "msg", "kind", "relay", "path", "rssi", "batt"])
            w.writeheader()
            for r in rows:
                w.writerow({"time": datetime.fromtimestamp(r["ts"]).isoformat(timespec="seconds"),
                            **{k: r[k] for k in ("src", "msg", "kind", "relay", "path", "rssi", "batt")}})

    by_src: dict[str, list[dict]] = {}
    for r in rows:
        by_src.setdefault(r["src"], []).append(r)
    for s in srcs or []:
        by_src.setdefault(s.upper(), [])

    print(f"CareConnect loss report  {datetime.fromtimestamp(since):%Y-%m-%d %H:%M} -> now   ({db.name})", file=out)
    print("", file=out)
    hdr = f"{'Button':<7}{'Stored':>7}{'Expected':>9}{'Missing':>8}{'Loss':>7}{'Check-ins':>10}  {'Msg range':<14}" \
          f"{'Restarts':>8}{'RSSI avg/min':>14}  Gap times"
    print(hdr, file=out)
    print("-" * len(hdr), file=out)
    summary = {}
    for src in sorted(by_src):
        calls = by_src[src]
        runs = sessions([c["msg"] for c in calls])
        expected = 0
        for run in runs:
            expected += gaps(run)[0]
        # Each gap between two stored calls: check-ins first (as many as the time allows), the rest lost
        missing_all, checkins = [], 0
        for prev, nxt in zip(calls, calls[1:]):
            step = (nxt["msg"] - prev["msg"]) % WRAP
            if not 1 < step <= RESTART_JUMP:
                continue
            ci = min(step - 1, checkins_possible(nxt["ts"] - prev["ts"], checkin_min))
            checkins += ci
            missing_all += [(prev["msg"] + k) % WRAP for k in range(1 + ci, step)]
        missing_n = len(missing_all)
        expected -= checkins
        stored = len(calls)
        loss = (missing_n / expected * 100) if expected else 0.0
        rssi = [c["rssi"] for c in calls if c["rssi"] is not None]
        rng = f"{runs[0][0]}..{runs[-1][-1]}" if runs else "-"
        rs = f"{statistics.mean(rssi):.0f}/{min(rssi)}" if rssi else "-"
        # when the gaps happened: time of the call stored just after each gap
        gap_times = []
        for prev, nxt in zip(calls, calls[1:]):
            step = (nxt["msg"] - prev["msg"]) % WRAP
            if 1 < step <= RESTART_JUMP and step - 1 > checkins_possible(nxt["ts"] - prev["ts"], checkin_min):
                gap_times.append(f"{datetime.fromtimestamp(nxt['ts']):%H:%M}(-{step - 1})")
        print(f"{src:<7}{stored:>7}{expected:>9}{missing_n:>8}{loss:>6.1f}%{checkins:>10}  {rng:<14}"
              f"{len(runs) - 1 if runs else 0:>8}"
              f"{rs:>14}  {' '.join(gap_times[:8])}{' ...' if len(gap_times) > 8 else ''}", file=out)
        if missing_all:
            shown = ", ".join(map(str, missing_all[:20]))
            print(f"{'':7}missing msg: {shown}{' ...' if len(missing_all) > 20 else ''}", file=out)
        summary[src] = {"stored": stored, "expected": expected, "missing": missing_all, "checkins": checkins,
                        "restarts": max(len(runs) - 1, 0)}
    if not by_src:
        print("(no calls stored in this period)", file=out)
    print("", file=out)
    print("Compare 'Missing' with each button's FAILED count (OLED: 'fail'). Missing calls the button", file=out)
    print("counted as OK or BACKUP are silent losses: a relay confirmed them but the Pi never stored them.", file=out)
    print("'Check-ins': gaps explained by check-ins (the relay does not pass them on), not counted as lost.", file=out)
    print("The OLED 'fail' count means the button heard no ACK; the call may still have arrived (late ACK).", file=out)
    return summary


def main(argv=None):
    a = parse_args(argv)
    if a.since:
        since = datetime.strptime(a.since, "%Y-%m-%d %H:%M").timestamp()
    else:
        since = time.time() - a.hours * 3600
    if not a.db.exists():
        sys.exit(f"No database at {a.db}")
    report(a.db, since, a.src, a.csv, checkin_min=a.checkin_min)


if __name__ == "__main__":
    main()
