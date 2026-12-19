#!/usr/bin/env python3
"""CareConnect hub AI: system-health findings from the hub's own database.

Reads careconnect.db (read-only) and writes findings to health.db. It never touches the call
path: no call is hidden, delayed or changed. Run every 15 minutes (systemd timer) or by hand:

    python3 health_ai.py --db ~/careconnect-hub/careconnect.db --out ~/careconnect-hub/health.db
    python3 health_ai.py --db careconnect.db --json          # print the findings

Models: battery Kalman filter, stuck-key / fake-call classifier (models/call_judge.joblib),
per-link CUSUM on hourly signal medians, relay airtime projection.
"""
import argparse, json, math, os, sqlite3, sys, time
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import joblib
from careconnect_ai.battery import BatteryFilter
from careconnect_ai.calls import CallJudge
from careconnect_ai.link import LinkTracker, attribute, airtime_projection

LOOKBACK_DAYS = 30
CALL_WINDOW_S = 3600            # call-pattern findings look at the last hour
KEY_NAMES = {1: 'EMERGENCY', 2: 'NURSE', 3: 'FOOD', 4: 'CLEANER', 5: 'KEY 5', 6: 'KEY 6'}
BTN_KINDS = (16, 17, 18, 19)    # button status reports (OK / NO SIGNAL / LOW BATTERY / STUCK KEY)
BTN_STUCK_KEY = 19              # firmware 19 Dec: the button itself reports a key line stuck HIGH
AIR_MS = {'call': 62 + 62, 'fwd_sf9': 210}   # estimated airtime per call at the relay (ACK + SF9 forward)


def load(db_path, now):
    con = sqlite3.connect(f'file:{db_path}?mode=ro', uri=True)
    con.row_factory = sqlite3.Row
    since = now - LOOKBACK_DAYS * 86400
    alerts = con.execute('SELECT src, msg, kind, relay, path, rssi, batt, ts FROM alerts WHERE ts >= ? ORDER BY ts',
                         (since,)).fetchall()
    try:
        bev = con.execute('SELECT src, msg, kind, relay, batt, ts FROM button_events WHERE ts >= ? ORDER BY ts',
                          (since,)).fetchall()
    except sqlite3.OperationalError:
        bev = []
    cols = {r['name'] for r in con.execute('PRAGMA table_info(alerts)')}
    con.close()
    return alerts, bev, cols


def analyse(db_path, now=None, model_path=None):
    now = now or time.time()
    alerts, bev, cols = load(db_path, now)
    import sklearn
    M = joblib.load(model_path or os.path.join(HERE, 'models', 'call_judge.joblib'))
    if M.get('sklearn') and M['sklearn'].split('.')[:2] != sklearn.__version__.split('.')[:2]:
        print(f"Note: model saved with scikit-learn {M['sklearn']}, this Pi has {sklearn.__version__}. "
              f"If results look wrong, retrain here: python3 train.py --model-only", file=sys.stderr)
    judge = CallJudge(M['model'], M['thr_likely'], M['thr_watch'])
    findings = []

    def add(device, kind, level, title, detail, data):
        findings.append({'ts': now, 'device': device, 'kind': kind, 'level': level, 'title': title,
                         'detail': detail, 'data': data})

    calls = defaultdict(list)
    batt = defaultdict(list)
    rssi = defaultdict(list)
    relay_frames = defaultdict(list)
    relay_buttons = defaultdict(set)
    for a in alerts:
        src = a['src'].upper()
        if a['kind'] in range(1, 7):
            calls[src].append({'t': a['ts'], 'key': a['kind'], 'msg': a['msg'], 'delivered': True,
                               'pin_high': a['pin_high'] if 'pin_high' in cols else None,
                               'test': a['test'] if 'test' in cols else None})
            relay_frames[a['relay'].upper()].append((a['ts'], AIR_MS['call'] + AIR_MS['fwd_sf9']))
        if a['batt']:
            batt[src].append((a['ts'], a['batt']))
        if a['rssi'] is not None and a['rssi'] < 0:
            rssi[(src, a['relay'].upper())].append((a['ts'], a['rssi']))
            relay_buttons[a['relay'].upper()].add(src)
    for b in bev:
        if b['batt']:
            batt[b['src'].upper()].append((b['ts'], b['batt']))

    # ---------------------------------------------------------- battery
    for src, rows in batt.items():
        rows.sort()
        bf = BatteryFilter()
        for t, mv in rows:
            bf.update(t, mv)
        s = bf.summary()
        mvs = [mv for t, mv in rows if now - t < 3600]
        if s['state'] == 'no_battery':
            add(src, 'battery', 'warning', 'Battery not connected or loose',
                f"Readings in the last hour jump between {min(mvs) / 1000:.2f} V and {max(mvs) / 1000:.2f} V: the board is "
                f"measuring the USB charger, not a cell. Check the battery plug, the switch and the solder joints.", s)
        elif s['state'] == 'external_power':
            add(src, 'battery', 'info', 'On USB power', 'Battery level will be estimated again once USB is unplugged.', s)
        elif s['state'] == 'no_cell':
            add(src, 'battery', 'info', 'No battery reading',
                f"Last reading {rows[-1][1] / 1000:.2f} V, too low for a cell that runs the board: it runs on USB with "
                f"no battery, or the battery switch is off. Not an empty battery.", s)
        elif s['state'] == 'battery':
            dl = bf.days_left()
            if s['soc'] is not None and s['soc'] <= 10:
                add(src, 'battery', 'urgent', 'Charge now', f"About {max(s['soc'], 0):.0f} % left.", s)
            elif dl and dl[0] <= 7:
                add(src, 'battery', 'warning', f"Charge within {max(1, math.floor(dl[0]))} days",
                    f"About {s['soc']:.0f} % left, using {s['drain_pct_per_day']:.1f} % a day "
                    f"(estimate {dl[1]:.0f}-{dl[2] if math.isfinite(dl[2]) else 99:.0f} days).", s)
            if bf.n > 4 and s['drain_pct_per_day'] > 3.0 and (rows[-1][0] - rows[0][0]) > 6 * 3600:
                add(src, 'battery', 'warning', 'Battery draining unusually fast',
                    f"{s['drain_pct_per_day']:.1f} % a day (normal is about 1 %). A stuck key or a short keeps the board awake.", s)

    # ---------------------------------------------------------- stuck key reported by the button itself
    last_state = {}
    for b in bev:
        last_state[b['src'].upper()] = (b['kind'], b['ts'])
    for src, (kind, ts) in sorted(last_state.items()):
        if kind == BTN_STUCK_KEY:
            add(src, 'calls', 'urgent', 'Stuck key (reported by the button)',
                f"Since {time.strftime('%H:%M', time.localtime(ts))} one key reads pressed with nothing pressed. The "
                f"button ignores that key until it is released; its other keys still work. Maintenance should check "
                f"the switch and solder joints (beep test J3, clean flux).", {'since': ts})

    # ---------------------------------------------------------- stuck key / fake calls
    for src, ev in calls.items():
        ev.sort(key=lambda e: e['t'])
        v = judge.judge(ev)
        recent = [(i, x) for i, x in enumerate(v) if now - ev[i]['t'] <= CALL_WINDOW_S]
        bad = [(i, x) for i, x in recent if x['level'] in ('fault_confirmed', 'likely_fault')]
        watch = [(i, x) for i, x in recent if x['level'] == 'watch']
        if bad:
            i, x = bad[-1]
            first = ev[bad[0][0]]['t']
            confirmed = any(y['level'] == 'fault_confirmed' for _, y in bad)
            add(src, 'calls', 'urgent' if confirmed else 'warning',
                'Stuck key (confirmed by the button)' if confirmed else 'Likely stuck key or short',
                f"{CallJudge.reason(ev, i)}. Key {ev[i]['key']} ({KEY_NAMES.get(ev[i]['key'], '?')}). "
                f"{len(bad)} suspicious calls since {time.strftime('%H:%M', time.localtime(first))}. "
                f"Calls still reach the nurses; maintenance should check the board (beep test J3, clean flux).",
                {'p_fault': x['p_fault'], 'calls': len(bad), 'since': first})
        elif len(watch) >= 3:
            i, x = watch[-1]
            add(src, 'calls', 'info', 'Unusual call pattern (watching)', CallJudge.reason(ev, i), {'p_fault': x['p_fault']})

    # ---------------------------------------------------------- radio links
    alarms = defaultdict(set)
    link_state = {}
    for (src, relay), rows in rssi.items():
        lt = LinkTracker()
        for t, r in rows:
            lt.update(t, r)
        link_state[(src, relay)] = lt
        if lt.alarm:
            alarms[relay].add(src)
    who = attribute(alarms, relay_buttons)
    for relay, scope in who.items():
        if scope == 'relay':
            add(relay, 'link', 'warning', 'Signal down for most buttons on this relay',
                f"{len(alarms[relay])} of {len(relay_buttons[relay])} buttons dropped together: check the relay's antenna, "
                f"position and power, not the buttons.", {'buttons': sorted(alarms[relay])})
        else:
            for src in sorted(alarms[relay]):
                lt = link_state[(src, relay)]
                add(src, 'link', 'warning', f"Signal down about {lt.drop_db:.0f} dB",
                    f"Weaker than its usual {lt.mu:.0f} dBm at relay {relay} since "
                    f"{time.strftime('%d %b %H:%M', time.localtime(lt.alarm_t))}: bed moved, something metal in the way, "
                    f"or a loose antenna.", {'usual_dbm': round(lt.mu, 1), 'drop_db': round(lt.drop_db, 1)})

    # ---------------------------------------------------------- relay airtime (estimated from calls)
    for relay, fr in relay_frames.items():
        p = airtime_projection(fr, now)
        if p['minutes_to_70pct'] is not None and p['minutes_to_70pct'] <= 30:
            add(relay, 'airtime', 'warning' if p['minutes_to_70pct'] > 0 else 'urgent',
                'Relay near its hourly airtime limit' if p['minutes_to_70pct'] > 0 else 'Relay at its routine airtime limit',
                f"Estimated {p['pct_of_limit']:.0f} % of the hourly allowance used; at the current call rate it reaches 70 % "
                f"in {p['minutes_to_70pct']:.0f} min. Check-ins and clears will pause (calls still go through). "
                f"Look for a button sending many calls.", p)

    order = {'urgent': 0, 'warning': 1, 'info': 2}
    findings.sort(key=lambda f: (order[f['level']], f['device']))
    return findings


def save(findings, out_path):
    con = sqlite3.connect(out_path)
    con.execute("""CREATE TABLE IF NOT EXISTS findings (id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL NOT NULL,
                   device TEXT NOT NULL, kind TEXT NOT NULL, level TEXT NOT NULL, title TEXT NOT NULL,
                   detail TEXT, data TEXT, active INTEGER NOT NULL DEFAULT 1)""")
    with con:
        con.execute('UPDATE findings SET active = 0 WHERE active = 1')
        con.executemany('INSERT INTO findings (ts, device, kind, level, title, detail, data) VALUES (?,?,?,?,?,?,?)',
                        [(f['ts'], f['device'], f['kind'], f['level'], f['title'], f['detail'],
                          json.dumps(f['data'], default=str)) for f in findings])
    con.close()


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--db', default=os.path.expanduser('~/careconnect-hub/careconnect.db'))
    ap.add_argument('--out', default=None, help='health.db to write (default: next to --db)')
    ap.add_argument('--json', action='store_true', help='print findings as JSON instead of text')
    ap.add_argument('--now', type=float, default=None, help='analyse as of this unix time (replays)')
    a = ap.parse_args()
    f = analyse(a.db, a.now)
    save(f, a.out or os.path.join(os.path.dirname(os.path.abspath(a.db)), 'health.db'))
    if a.json:
        print(json.dumps(f, indent=1, default=str))
    else:
        if not f:
            print('All buttons and relays look healthy.')
        for x in f:
            print(f"[{x['level'].upper():7}] {x['device']:5} {x['title']}\n          {x['detail']}")
