"""Tests for the hub's serial protocol and store-then-confirm behaviour.

Run on the Pi or a PC:  python3 -m unittest test_careconnect_hub -v
"""
import http.client
import json
import sqlite3
import tempfile
import threading
import time
import unittest
from unittest import mock
from http.server import ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlencode

import careconnect_hub as cc


def radio_line(body: dict) -> str:
    return cc.frame(json.dumps(body, separators=(",", ":"))).strip()


class FakeRadio:
    """Collects commands the hub sends, and checks the call is already stored when ACK goes out."""

    def __init__(self, db_path: Path):
        self.sent: list[str] = []
        self.db_path = db_path
        self.stored_at_ack: list[bool] = []

    def __call__(self, data: str) -> None:
        body, has_crc = cc.unframe(data.strip())
        assert has_crc and body is not None, f"hub sent a bad frame: {data!r}"
        self.sent.append(body)
        if body.startswith("ACK "):
            _, src, msg, _via = body.split()
            # Separate connection: proves the row is committed, not just inside an open transaction
            con = sqlite3.connect(self.db_path)
            row = con.execute("SELECT 1 FROM alerts WHERE src = ? AND msg = ?"
                              " UNION SELECT 1 FROM button_events WHERE src = ? AND msg = ?",
                              (src, int(msg), src, int(msg))).fetchone()
            con.close()
            self.stored_at_ack.append(row is not None)


class HubTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.db = Path(self.tmp.name) / "t.db"
        self.hub = cc.Hub(cc.Store(self.db), {"0201": "Room 201 Bed A"})
        self.radio = FakeRadio(self.db)
        self.hub.set_serial(True, "test", self.radio)

    def tearDown(self):
        self.hub.store.close()
        self.tmp.cleanup()

    def fwd(self, src="0201", msg=100, kind=2, via="F201", hops=1, **extra):
        self.hub.on_line(radio_line({"ev": "fwd", "src": src, "msg": msg, "kind": kind, "hops": hops,
                                     "via": via, "batt": 3910, "rssi": -60, **extra}))

    def test_crc_reference_vector(self):
        # CRC-16/CCITT-FALSE check value
        self.assertEqual(cc.crc16("123456789"), 0x29B1)

    def test_forward_is_stored_then_acked(self):
        self.fwd()
        self.assertEqual(self.radio.sent, ["ACK 0201 100 F201"])
        self.assertEqual(self.radio.stored_at_ack, [True])
        reqs = self.hub.store.open_requests()
        self.assertEqual(len(reqs), 1)
        self.assertEqual((reqs[0]["src"], reqs[0]["kind"], reqs[0]["relay"], reqs[0]["count"]), ("0201", 2, "F201", 1))

    def test_duplicate_forward_is_acked_again_but_counted_once(self):
        self.fwd()
        self.fwd()
        self.assertEqual(self.radio.sent, ["ACK 0201 100 F201", "ACK 0201 100 F201"])
        self.assertEqual(self.hub.store.open_requests()[0]["count"], 1)

    def test_new_press_of_same_kind_bumps_count(self):
        self.fwd(msg=100)
        self.fwd(msg=101)
        reqs = self.hub.store.open_requests()
        self.assertEqual(len(reqs), 1)
        self.assertEqual(reqs[0]["count"], 2)

    def test_direct_then_relay_copy_is_one_call(self):
        self.hub.on_line(radio_line({"ev": "direct", "src": "0201", "msg": 7, "kind": 1, "batt": 3900, "rssi": -90}))
        self.assertEqual(self.radio.sent, [])          # the hub never ACKs patients
        self.fwd(msg=7, kind=1)
        self.assertEqual(self.radio.sent, ["ACK 0201 7 F201"])
        reqs = self.hub.store.open_requests()
        self.assertEqual(len(reqs), 1)
        self.assertEqual(reqs[0]["relay"], "F201")      # relay learned, so "handled" can clear its screen

    def test_bad_crc_is_ignored(self):
        line = radio_line({"ev": "fwd", "src": "0201", "msg": 1, "kind": 2, "hops": 1, "via": "F201"})
        broken = line[:-4] + ("0000" if not line.endswith("0000") else "FFFF")
        self.hub.on_line(broken)
        self.assertEqual(self.radio.sent, [])
        self.assertEqual(self.hub.store.open_requests(), [])

    def test_line_without_crc_is_ignored_except_legacy_alert(self):
        self.hub.on_line('@CC {"ev":"fwd","src":"0201","msg":1,"kind":2,"hops":1,"via":"F201"}')
        self.assertEqual(self.radio.sent, [])
        self.hub.on_line('@CC {"ev":"alert","relay":"F201","src":"0201","kind":3,"msg":5,"rssi":-50,"hops":0}')
        self.assertEqual(len(self.hub.store.open_requests()), 1)

    def test_log_lines_are_ignored(self):
        self.hub.on_line("I (1234) role_hub_radio: something")
        self.assertEqual(self.radio.sent, [])

    def test_heartbeat_is_answered_and_relay_online(self):
        self.hub.on_line(radio_line({"ev": "hb", "relay": "F201", "seq": 17, "queue": 2, "open": 1,
                                     "up_min": 5, "rssi": -70}))
        self.assertEqual(self.radio.sent, ["HBACK F201 17"])
        relays = self.hub.snapshot()["relays"]
        self.assertEqual(len(relays), 1)
        self.assertTrue(relays[0]["online"])
        self.assertEqual(relays[0]["queue"], 2)

    def test_relay_goes_offline_after_timeout(self):
        self.hub.relay_timeout_s = 0.05
        self.hub.on_line(radio_line({"ev": "hb", "relay": "F201", "seq": 1, "queue": 0, "open": 0}))
        time.sleep(0.1)
        self.assertFalse(self.hub.snapshot()["relays"][0]["online"])

    def test_handled_sends_clear_to_the_relay(self):
        self.fwd(kind=3)
        req = self.hub.store.open_requests()[0]
        self.hub.handle_request(req["id"])
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 3")
        self.assertEqual(self.hub.store.open_requests(), [])

    def test_direct_only_call_handled_without_clear(self):
        self.hub.on_line(radio_line({"ev": "direct", "src": "0202", "msg": 9, "kind": 2}))
        req = self.hub.store.open_requests()[0]
        self.hub.handle_request(req["id"])
        self.assertEqual(self.radio.sent, [])

    def test_store_failure_means_no_ack(self):
        def broken(*_a, **_k):
            raise sqlite3.OperationalError("disk I/O error")
        self.hub.store.record_alert = broken
        self.fwd()
        self.assertEqual(self.radio.sent, [])

    def test_two_hop_forward(self):
        self.fwd(src="0601", msg=12, kind=1, via="F206", hops=2)
        self.assertEqual(self.radio.sent, ["ACK 0601 12 F206"])
        self.assertEqual(self.hub.store.open_requests()[0]["path"], "2 hops")

    def hb(self, relay="F201", seq=1, queue=0, open_=0, **extra):
        self.hub.on_line(radio_line({"ev": "hb", "relay": relay, "seq": seq, "queue": queue, "open": open_, **extra}))

    def test_clear_made_while_radio_unplugged_is_sent_at_next_checkin(self):
        self.fwd(kind=2)
        self.fwd(msg=101, kind=3)                       # still open, so the relay can't simply clear all
        req = self.hub.store.open_requests()[0]
        self.hub.set_serial(False)                      # hub radio unplugged
        self.hub.handle_request(req["id"])
        self.hub.set_serial(True, "test", self.radio)   # plugged back in
        self.assertNotIn("CLEAR F201 0201 2", self.radio.sent)
        self.hb(seq=5, open_=2)
        self.assertEqual(self.radio.sent[-2:], ["HBACK F201 5", "CLEAR F201 0201 2"])

    def test_clear_all_replaces_pending_clears_when_nothing_is_open(self):
        self.fwd(kind=2)
        self.hub.set_serial(False)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.hub.set_serial(True, "test", self.radio)
        self.hb(seq=5, open_=1)
        self.assertEqual(self.radio.sent[-2:], ["HBACK F201 5", "CLEAR F201 0 0"])
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "0000", "kind": 0, "ok": True}))
        self.hb(seq=6, open_=0)
        self.assertEqual(self.radio.sent[-1], "HBACK F201 6")      # nothing left to resend

    def test_confirmed_clear_is_not_resent(self):
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "0201", "kind": 2, "ok": True}))
        self.hb(seq=6, open_=0)
        self.assertEqual(self.radio.sent[-1], "HBACK F201 6")

    def test_unconfirmed_clear_is_resent(self):
        self.fwd(kind=2)
        self.fwd(msg=101, kind=3)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "0201", "kind": 2, "ok": False}))
        self.hb(seq=7, open_=2)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 2")

    def test_relay_showing_handled_calls_gets_clear_all(self):
        self.hb(seq=8, queue=0, open_=3)                # hub has nothing open for F201
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0 0")

    def test_no_clear_all_while_hub_has_open_calls_or_relay_is_holding_calls(self):
        self.fwd(kind=2)
        self.hb(seq=9, queue=0, open_=1)
        self.assertEqual(self.radio.sent[-1], "HBACK F201 9")
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "0201", "kind": 2, "ok": True}))
        self.hb(seq=10, queue=2, open_=2)               # calls still on their way to the hub
        self.assertEqual(self.radio.sent[-1], "HBACK F201 10")

    def test_backup_call_is_stored_acked_and_marked(self):
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0401", "msg": 30, "kind": 3, "hops": 1,
                                     "via": "F301", "backup": True, "rssi": -80}))
        self.assertEqual(self.radio.sent, ["ACK 0401 30 F301"])
        self.assertEqual(self.radio.stored_at_ack, [True])
        req = self.hub.store.open_requests()[0]
        self.assertEqual((req["relay"], req["path"]), ("F301", "relay (backup)"))
        self.hub.handle_request(req["id"])
        self.assertEqual(self.radio.sent[-1], "CLEAR F301 0401 3")   # clears the relay that is showing it

    def test_backup_copy_after_direct_copy_learns_relay_and_path(self):
        self.hub.on_line(radio_line({"ev": "direct", "src": "0401", "msg": 31, "kind": 2}))
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0401", "msg": 31, "kind": 2, "hops": 1,
                                     "via": "F301", "backup": True}))
        req = self.hub.store.open_requests()[0]
        self.assertEqual((req["relay"], req["path"], req["count"]), ("F301", "relay (backup)", 1))

    def test_heartbeat_without_ack_request_gets_no_reply(self):
        self.hb(seq=11)                                  # old firmware: no "ack" field, always answered
        self.assertEqual(self.radio.sent, ["HBACK F201 11"])
        self.hub.on_line(radio_line({"ev": "hb", "relay": "F201", "seq": 12, "queue": 0, "open": 3, "ack": False}))
        self.assertEqual(self.radio.sent, ["HBACK F201 11"])            # no reply, no clear-all
        self.assertTrue(self.hub.snapshot()["relays"][0]["online"])     # still counts as a check-in
        self.hub.on_line(radio_line({"ev": "hb", "relay": "F201", "seq": 13, "queue": 0, "open": 3, "ack": True}))
        self.assertEqual(self.radio.sent[-2:], ["HBACK F201 13", "CLEAR F201 0 0"])

    # --- Relays on the SF9 hub link ("poll": they hear the hub only right after a check-in) ---

    def poll_hb(self, seq, ack=False, listen=False, open_=0, queue=0):
        self.hb(seq=seq, open_=open_, queue=queue, ack=ack, listen=listen, poll=True)

    def test_poll_relay_clear_waits_for_its_check_in(self):
        self.poll_hb(1, ack=True, listen=True)
        self.assertEqual(self.radio.sent, ["HBACK F201 1"])
        self.fwd(kind=2)
        self.fwd(msg=101, kind=3)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.assertEqual(self.radio.sent[-1], "ACK 0201 101 F201")     # no CLEAR yet: the relay can't hear it
        self.poll_hb(2, listen=True, open_=2)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 2")

    def test_poll_relay_clears_replace_the_reply(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        before = len(self.radio.sent)
        self.poll_hb(2, ack=True, listen=True, open_=1)
        self.assertEqual(self.radio.sent[before:], ["CLEAR F201 0 0"])   # no HBACK: the clear proves the hub is up

    def test_poll_relay_not_listening_gets_nothing(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        before = len(self.radio.sent)
        self.poll_hb(2, open_=1)
        self.assertEqual(self.radio.sent[before:], [])
        self.assertTrue(self.hub.snapshot()["relays"][0]["online"])

    def test_poll_relay_forward_with_listen_gets_its_clears_after_the_ack(self):
        # A busy relay counts a confirmed call as its check-in and listens after the FWD_ACK
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        before = len(self.radio.sent)
        self.fwd(src="0202", msg=7, kind=3, listen=True)
        self.assertEqual(self.radio.sent[before:], ["ACK 0202 7 F201", "CLEAR F201 0201 2"])

    def test_poll_relay_forward_without_listen_gets_only_the_ack(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        before = len(self.radio.sent)
        self.fwd(src="0202", msg=7, kind=3)
        self.assertEqual(self.radio.sent[before:], ["ACK 0202 7 F201"])

    def test_forward_counts_as_relay_check_in(self):
        self.fwd(kind=2, listen=True)
        relays = {r["id"]: r for r in self.hub.snapshot()["relays"]}
        self.assertTrue(relays["F201"]["online"])

    def test_forward_with_listen_and_nothing_pending_sends_only_the_ack(self):
        self.poll_hb(1, ack=True, listen=True)
        before = len(self.radio.sent)
        self.fwd(src="0202", msg=8, kind=1, listen=True)
        self.assertEqual(self.radio.sent[before:], ["ACK 0202 8 F201"])

    def test_forward_with_listen_marks_relay_as_poll_without_a_heartbeat(self):
        # After a hub restart a busy relay may send no heartbeat for a long time (confirmed calls
        # count as check-ins). Its "listen" forward shows it is in poll mode, so a clear made on
        # the dashboard waits for its next check-in instead of going out where it can't be heard.
        self.fwd(kind=2, listen=True)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.assertEqual(self.radio.sent, ["ACK 0201 100 F201"])
        self.fwd(src="0202", msg=7, kind=3, listen=True)
        self.assertEqual(self.radio.sent[-2:], ["ACK 0202 7 F201", "CLEAR F201 0201 2"])

    def cleared(self, ok, why=None, src="0201", kind=2, relay="F201"):
        ev = {"ev": "cleared", "relay": relay, "src": src, "kind": kind, "ok": ok}
        if why:
            ev["why"] = why
        self.hub.on_line(radio_line(ev))

    def test_failed_round_of_clears_waits_for_a_heartbeat(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.fwd(src="0202", msg=7, kind=3, listen=True)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 2")
        with self.assertLogs("careconnect", "WARNING") as logs:
            self.cleared(False, "no_answer")
        self.assertTrue(any("did not answer clears" in m for m in logs.output))
        # Calls in the next minutes: only their ACKs, no clears into a relay that can't answer
        before = len(self.radio.sent)
        self.fwd(src="0202", msg=8, kind=3, listen=True)
        self.fwd(src="0202", msg=9, kind=3, listen=True)
        self.assertEqual(self.radio.sent[before:], ["ACK 0202 8 F201", "ACK 0202 9 F201"])
        # Its next heartbeat: try again
        self.poll_hb(2, listen=True, open_=2)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 2")

    def test_failed_round_of_clears_is_tried_again_after_the_wait(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.cleared(False, "no_answer")
        self.hub._clear_wait_until["F201"] -= cc.CLEAR_RETRY_WAIT_S     # 5 minutes later
        self.fwd(src="0202", msg=7, kind=3, listen=True)
        self.assertEqual(self.radio.sent[-2:], ["ACK 0202 7 F201", "CLEAR F201 0201 2"])

    def test_clear_held_for_airtime_also_waits(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.cleared(False, "airtime")
        before = len(self.radio.sent)
        self.fwd(src="0202", msg=7, kind=3, listen=True)
        self.assertEqual(self.radio.sent[before:], ["ACK 0202 7 F201"])

    def test_confirmed_clear_ends_the_wait(self):
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.fwd(msg=101, kind=3)
        for r in self.hub.store.open_requests():
            self.hub.handle_request(r["id"])
        self.cleared(False, "no_answer", kind=3)
        self.cleared(True, kind=3)      # a late answer: the relay is listening after all
        self.fwd(src="0202", msg=7, kind=1, listen=True)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 2")

    def test_carried_forward_from_a_child_relay_gets_no_clears(self):
        # hops 2: the call came through another relay; that relay is not the one listening
        self.poll_hb(1, ack=True, listen=True)
        self.fwd(kind=2)
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        before = len(self.radio.sent)
        self.fwd(src="0601", msg=9, kind=3, via="F201", hops=2, listen=True)
        self.assertEqual(self.radio.sent[before:], ["ACK 0601 9 F201"])

    def test_poll_relay_gets_at_most_three_clears_per_check_in(self):
        self.poll_hb(1, ack=True, listen=True)
        for i, kind in enumerate((1, 2, 3, 4)):
            self.fwd(src=f"020{i + 1}", msg=200 + i, kind=kind)
        self.fwd(src="0209", msg=300, kind=2)          # stays open
        for req in self.hub.store.open_requests():
            if req["src"] != "0209":
                self.hub.handle_request(req["id"])
        before = len(self.radio.sent)
        self.poll_hb(2, listen=True, open_=5)
        sent = self.radio.sent[before:]
        self.assertEqual(len(sent), 3)
        self.assertTrue(all(c.startswith("CLEAR F201 02") for c in sent))

    def test_relay_is_quiet_before_it_is_offline(self):
        """19 Dec: relays at their airtime limit held heartbeats back; 110 s gave 61 false OFFLINE alarms."""
        self.assertGreater(cc.RELAY_QUIET_S, 2 * 45)
        self.assertGreaterEqual(cc.RELAY_OFFLINE_S, 300)
        self.hub.on_line(radio_line({"ev": "hb", "relay": "F201", "seq": 1, "queue": 0, "open": 0, "up_min": 1,
                                     "rssi": -70, "ack": False, "listen": False}))
        t0 = time.time()
        for dt, online, quiet in ((10, True, False), (cc.RELAY_QUIET_S + 5, True, True),
                                  (cc.RELAY_OFFLINE_S + 5, False, False)):
            with mock.patch.object(cc.time, "time", return_value=t0 + dt):
                r = next(x for x in self.hub.relays() if x["id"] == "F201")
            self.assertEqual((r["online"], r["quiet"]), (online, quiet), dt)

    def test_stuck_key_report_is_a_button_problem_not_a_call(self):
        self.btn(cc.BTN_OK, msg=600)
        self.radio.sent.clear()
        self.btn(cc.BTN_STUCK_KEY, msg=601)
        self.assertEqual(self.radio.sent, ["ACK 0201 601 F201"])
        self.assertEqual(self.hub.store.open_requests(), [], "a stuck key is not a call")
        b = next(x for x in self.hub.snapshot()["buttons"] if x["src"] == "0201")
        self.assertEqual((b["state"], b["state_name"]), (cc.BTN_STUCK_KEY, "STUCK KEY"))
        self.btn(cc.BTN_OK, msg=602)                    # released: back to OK
        b = next(x for x in self.hub.snapshot()["buttons"] if x["src"] == "0201")
        self.assertEqual(b["state"], cc.BTN_OK)

    # --- Button check-ins: status reports from relays ---

    def btn(self, kind, src="0201", msg=500, via="F201", batt=3900):
        self.hub.on_line(radio_line({"ev": "fwd", "src": src, "msg": msg, "kind": kind, "hops": 1,
                                     "via": via, "batt": batt, "rssi": -70}))

    def test_button_report_is_stored_then_acked_and_is_not_a_call(self):
        self.btn(cc.BTN_OK)
        self.assertEqual(self.radio.sent[-1], "ACK 0201 500 F201")
        self.assertEqual(self.radio.stored_at_ack, [True])
        self.assertEqual(self.hub.store.open_requests(), [])
        b = self.hub.snapshot()["buttons"][0]
        self.assertEqual((b["src"], b["state_name"], b["batt"], b["relay"], b["name"]),
                         ("0201", "OK", 3900, "F201", "Room 201 Bed A"))

    def test_button_missing_then_back(self):
        self.btn(cc.BTN_OK, msg=1)
        self.btn(cc.BTN_MISSING, msg=2, batt=0)
        b = self.hub.snapshot()["buttons"][0]
        self.assertEqual(b["state_name"], "NO SIGNAL")
        self.assertEqual(b["batt"], 3900)                 # last known battery kept
        self.btn(cc.BTN_OK, msg=3, batt=3850)
        self.assertEqual(self.hub.snapshot()["buttons"][0]["state_name"], "OK")

    def test_duplicate_button_report_acked_again_but_stored_once(self):
        self.btn(cc.BTN_LOW_BATT, batt=3400)
        self.btn(cc.BTN_LOW_BATT, batt=3400)
        self.assertEqual(self.radio.sent.count("ACK 0201 500 F201"), 2)
        con = sqlite3.connect(self.db)
        self.assertEqual(con.execute("SELECT COUNT(*) FROM button_events").fetchone()[0], 1)
        con.close()
        self.assertEqual(self.hub.snapshot()["buttons"][0]["state_name"], "LOW BATTERY")

    def test_missing_from_old_relay_ignored_after_button_moved(self):
        self.btn(cc.BTN_OK, msg=1, via="F201")
        self.btn(cc.BTN_OK, msg=7, via="F301")             # now heard on another floor
        self.btn(cc.BTN_MISSING, msg=2, via="F201")        # old floor stops hearing it
        b = self.hub.snapshot()["buttons"][0]
        self.assertEqual((b["state_name"], b["relay"]), ("OK", "F301"))

    def test_store_failure_means_no_ack_for_button_report(self):
        self.hub.store._db.execute("DROP TABLE button_events")
        self.btn(cc.BTN_OK)
        self.assertNotIn("ACK 0201 500 F201", self.radio.sent)

    def test_remove_button_tells_poll_relay_at_its_check_in(self):
        self.poll_hb(1, ack=True, listen=True)
        self.btn(cc.BTN_MISSING, batt=0)
        self.assertIsNotNone(self.hub.remove_button("0201"))
        self.assertEqual(self.hub.snapshot()["buttons"], [])
        self.assertNotIn("CLEAR F201 0201 17", self.radio.sent)     # relay can't hear us yet
        self.poll_hb(2, ack=True, listen=True)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 17")
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "0201", "kind": 17, "ok": True}))
        before = len(self.radio.sent)
        self.poll_hb(3, ack=True, listen=True)
        self.assertEqual(self.radio.sent[before:], ["HBACK F201 3"])

    def test_clear_all_confirmation_keeps_pending_button_removal(self):
        self.poll_hb(1, ack=True, listen=True)
        self.btn(cc.BTN_MISSING, batt=0)
        self.hub.remove_button("0201")
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "0000", "kind": 0, "ok": True}))
        self.poll_hb(2, listen=True)
        self.assertEqual(self.radio.sent[-1], "CLEAR F201 0201 17")

    def test_removed_button_comes_back_when_reported_again(self):
        self.btn(cc.BTN_MISSING, batt=0)
        self.hub.remove_button("0201")
        self.btn(cc.BTN_OK, msg=501)
        self.assertEqual(self.hub.snapshot()["buttons"][0]["state_name"], "OK")

    def test_buttons_in_devices_file_not_yet_heard_are_listed(self):
        self.hub.devices.update({"0202": "Room 202", "F201": "Floor 2 relay"})
        self.btn(cc.BTN_OK)
        states = {b["src"]: b["state_name"] for b in self.hub.snapshot()["buttons"]}
        self.assertEqual(states, {"0201": "OK", "0202": "NOT HEARD YET"})

    def test_hub_radio_heartbeat_line_from_firmware_marks_relay_poll(self):
        # Exactly what role_hub_radio.cpp emits for an SF9 relay listening after its check-in
        self.hub.on_line(radio_line({"ev": "hb", "relay": "F201", "seq": 5, "queue": 0, "open": 1, "up_min": 3,
                                     "rssi": -80, "ack": False, "listen": True, "poll": True}))
        self.assertTrue(self.hub.snapshot()["relays"][0]["poll"])

    def test_snapshot_shape_for_dashboard(self):
        self.hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 5}))
        snap = self.hub.snapshot()
        for key in ("now", "relay", "relays", "requests", "history", "devices", "kinds", "buttons"):
            self.assertIn(key, snap)
        self.assertTrue(snap["relay"]["online"])
        json.dumps(snap)


class AuthHttpTest(unittest.TestCase):
    """The dashboard over real HTTP: nothing without a login, sessions, logout, lock-out."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = Path(self.tmp.name)
        self.hub = cc.Hub(cc.Store(d / "t.db"), {"0201": "Room 201 Bed A"})
        self.radio = FakeRadio(d / "t.db")
        self.hub.set_serial(True, "test", self.radio)
        self.auth = cc.Auth(d / "users.json")
        self.auth.set_user("nurse", "correct horse")
        handler = type("H", (cc.Handler,), {"hub": self.hub, "auth": self.auth})
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
        self.server.daemon_threads = True
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.port = self.server.server_address[1]

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.hub.store.close()
        self.tmp.cleanup()

    def req(self, method, path, body=None, cookie=None):
        con = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        headers = {}
        if cookie:
            headers["Cookie"] = cookie
        if body is not None:
            body = urlencode(body)
            headers["Content-Type"] = "application/x-www-form-urlencoded"
        con.request(method, path, body=body, headers=headers)
        res = con.getresponse()
        data = res.read()
        con.close()
        return res, data

    def login(self, user="nurse", pw="correct horse"):
        res, _ = self.req("POST", "/login", {"username": user, "password": pw})
        cookie = res.getheader("Set-Cookie")
        return res, (cookie.split(";")[0] if cookie else None)

    def test_nothing_without_login(self):
        res, _ = self.req("GET", "/")
        self.assertEqual((res.status, res.getheader("Location")), (303, "/login"))
        for path in ("/api/state", "/events", "/api/me"):
            self.assertEqual(self.req("GET", path)[0].status, 401, path)
        self.assertEqual(self.req("POST", "/api/requests/1/handle")[0].status, 401)
        self.assertEqual(self.req("POST", "/api/buttons/0201/remove")[0].status, 401)
        self.assertEqual(self.req("GET", "/login")[0].status, 200)

    def test_login_then_use_then_logout(self):
        res, cookie = self.login()
        self.assertEqual((res.status, res.getheader("Location")), (303, "/"))
        self.assertIn("HttpOnly", res.getheader("Set-Cookie"))
        self.assertIn("SameSite=Strict", res.getheader("Set-Cookie"))
        self.assertEqual(self.req("GET", "/", cookie=cookie)[0].status, 200)
        res, data = self.req("GET", "/api/me", cookie=cookie)
        self.assertEqual(json.loads(data), {"user": "nurse", "login": True})
        # Handling a call records who did it
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0201", "msg": 9, "kind": 2, "hops": 1, "via": "F201",
                                     "batt": 3900, "rssi": -60}))
        rid = self.hub.store.open_requests()[0]["id"]
        res, data = self.req("POST", f"/api/requests/{rid}/handle", cookie=cookie)
        self.assertEqual((res.status, json.loads(data)["handled_by"]), (200, "nurse"))
        self.assertEqual(self.hub.store.history()[0]["handled_by"], "nurse")
        # Logout ends the session
        self.assertEqual(self.req("POST", "/logout", cookie=cookie)[0].status, 303)
        self.assertEqual(self.req("GET", "/api/state", cookie=cookie)[0].status, 401)

    def test_wrong_password_and_unknown_user(self):
        res, cookie = self.login(pw="wrong")
        self.assertEqual((res.getheader("Location"), cookie), ("/login?e=bad", None))
        res, cookie = self.login(user="nobody")
        self.assertEqual((res.getheader("Location"), cookie), ("/login?e=bad", None))
        self.assertEqual(self.req("GET", "/api/state", cookie="cc_session=made-up")[0].status, 401)

    def test_lock_out_after_five_wrong_passwords(self):
        for _ in range(cc.LOGIN_FAILS_MAX):
            self.login(pw="wrong")
        res, cookie = self.login()          # even the right password is refused now
        self.assertEqual((res.getheader("Location"), cookie), ("/login?e=locked", None))

    def test_password_is_not_stored(self):
        text = (Path(self.tmp.name) / "users.json").read_text()
        self.assertNotIn("correct horse", text)
        rec = json.loads(text)["users"]["nurse"]
        self.assertGreaterEqual(rec["iterations"], 100_000)

    def test_removed_user_is_logged_out(self):
        _, cookie = self.login()
        self.assertTrue(self.auth.remove_user("nurse"))
        self.assertEqual(self.req("GET", "/api/state", cookie=cookie)[0].status, 503)   # no users left

    def test_no_users_shows_setup_page(self):
        self.auth.remove_user("nurse")
        res, data = self.req("GET", "/")
        self.assertEqual(res.status, 503)
        self.assertIn(b"--add-user", data)

    def test_expired_session(self):
        _, cookie = self.login()
        token = cookie.split("=", 1)[1]
        name, _ = self.auth._sessions[token]
        self.auth._sessions[token] = (name, time.time() - 1)
        self.assertEqual(self.req("GET", "/api/state", cookie=cookie)[0].status, 401)


class SecurityStatusTest(unittest.TestCase):
    def test_rejected_frames_are_logged_as_security_warnings(self):
        tmp = tempfile.TemporaryDirectory()
        hub = cc.Hub(cc.Store(Path(tmp.name) / "t.db"), {})
        with self.assertLogs("careconnect", "WARNING") as logs:
            hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 5, "bad_sig": 0, "replayed": 0}))
            hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 15, "bad_sig": 3, "replayed": 1}))
        self.assertTrue(any("wrong signature" in m for m in logs.output))
        self.assertTrue(any("replayed" in m for m in logs.output))
        hub.store.close()
        tmp.cleanup()


class AirtimeStatusTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.hub = cc.Hub(cc.Store(Path(self.tmp.name) / "t.db"), {})

    def tearDown(self):
        self.hub.store.close()
        self.tmp.cleanup()

    def status(self, air_ms, held=0, limit=36000):
        self.hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 5, "air_ms": air_ms,
                                     "air_limit_ms": limit, "air_held": held}))

    def test_warns_once_when_airtime_passes_70_percent(self):
        self.status(10000)
        with self.assertLogs("careconnect", "WARNING") as logs:
            self.status(26000)
        self.assertTrue(any("AIRTIME" in m and "of the hour" in m for m in logs.output))
        # Staying above 70 % does not warn again
        with self.assertNoLogs("careconnect", "WARNING"):
            self.status(27000)
        self.assertEqual(self.hub.snapshot()["relay"]["status"]["air_ms"], 27000)

    def test_held_replies_are_logged(self):
        self.status(1000)
        with self.assertLogs("careconnect", "WARNING") as logs:
            self.status(1000, held=3)
        self.assertTrue(any("held back 3" in m for m in logs.output))

    def test_old_firmware_without_airtime_fields_is_quiet(self):
        with self.assertNoLogs("careconnect", "WARNING"):
            self.hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 5}))

    def test_clear_held_for_airtime_is_resent_later(self):
        self.hub._pending_clears["F201"] = {("02FE", 2)}
        with self.assertLogs("careconnect", "WARNING") as logs:
            self.hub.on_line(radio_line({"ev": "cleared", "relay": "F201", "src": "02FE", "kind": 2, "ok": False,
                                         "why": "airtime"}))
        self.assertTrue(any("airtime limit" in m for m in logs.output))
        self.assertIn(("02FE", 2), self.hub._pending_clears["F201"])


    def test_clear_held_for_airtime_is_logged_once_per_relay_per_10_min(self):
        held = {"ev": "cleared", "relay": "F201", "src": "02FE", "kind": 2, "ok": False, "why": "airtime"}
        with self.assertLogs("careconnect", "WARNING"):
            self.hub.on_line(radio_line(held))
        with self.assertNoLogs("careconnect", "WARNING"):
            self.hub.on_line(radio_line(held))
            self.hub.on_line(radio_line({**held, "kind": 3}))
        self.hub._air_clear_warned["F201"] -= cc.AIR_CLEAR_WARN_S
        with self.assertLogs("careconnect", "WARNING"):
            self.hub.on_line(radio_line(held))


class HubRadioConsoleTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.hub = cc.Hub(cc.Store(Path(self.tmp.name) / "t.db"), {})

    def tearDown(self):
        self.hub.store.close()
        self.tmp.cleanup()

    def test_radio_warnings_and_crashes_are_logged(self):
        with self.assertLogs("careconnect", "WARNING") as logs:
            self.hub.on_line("\x1b[0;33mW (5123) radio_hal: readData error: -7, resuming RX\x1b[0m")
            self.hub.on_line("E (9001) task_wdt: Task watchdog got triggered.")
            self.hub.on_line("Guru Meditation Error: Core  0 panic'ed (LoadProhibited).")
            self.hub.on_line("rst:0xc (RTC_SW_CPU_RST),boot:0x8 (SPI_FAST_FLASH_BOOT)")
        text = "\n".join(logs.output)
        self.assertIn("readData error", text)
        self.assertNotIn("\x1b", text)
        self.assertIn("Task watchdog", text)
        self.assertIn("Guru Meditation", text)
        self.assertIn("rst:0xc", text)

    def test_radio_info_lines_stay_quiet(self):
        with self.assertNoLogs("careconnect", "WARNING"):
            self.hub.on_line("\x1b[0;32mI (557) radio_hal: SX1262 initialized\x1b[0m")
            self.hub.on_line("load:0x3fce2820,len:0x13ec")

    def test_restart_is_detected_from_uptime(self):
        self.hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 19000}))
        with self.assertLogs("careconnect", "WARNING") as logs:
            self.hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 12}))
        self.assertTrue(any("RESTARTED" in m for m in logs.output))
        with self.assertNoLogs("careconnect", "WARNING"):
            self.hub.on_line(radio_line({"ev": "status", "radio": "0100", "uptime": 22}))


def water_keys(**k5):
    """The factory keys with key 5 set up as WATER (icon 5)."""
    keys = [dict(k) for k in cc.DEFAULT_LABELS]
    keys[4] = {"key": 5, "name": "WATER", "icon": 5, "enabled": True, "urgent": False, **k5}
    return keys


class LabelTest(unittest.TestCase):
    """Update 11: staff key configuration, delivered to the floor relay over LoRa."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.db = Path(self.tmp.name) / "t.db"
        self.hub = cc.Hub(cc.Store(self.db), {"0201": "Room 201 Bed A", "F501": "Floor 5 relay"})
        self.radio = FakeRadio(self.db)
        self.hub.set_serial(True, "test", self.radio)

    def tearDown(self):
        self.hub.store.close()
        self.tmp.cleanup()

    def hb(self, relay="F501", seq=1, listen=True, ack=False, poll=True, **extra):
        self.hub.on_line(radio_line({"ev": "hb", "relay": relay, "seq": seq, "queue": 0, "open": 0, "up_min": 1,
                                     "rssi": -70, "ack": ack, "listen": listen, "poll": poll, **extra}))

    def labeled(self, key, ver, have, relay="F501", ok=True, why=None):
        ev = {"ev": "labeled", "relay": relay, "key": key, "ver": ver, "ok": ok}
        ev.update({"why": why} if why else {"have": have})
        self.hub.on_line(radio_line(ev))

    def label_cmds(self):
        return [c for c in self.radio.sent if c.startswith("LABEL ")]

    def relay_takes(self, ver, relay="F501"):
        """The relay confirms all six keys of `ver` and switches to it."""
        for k in range(1, 7):
            self.labeled(k, ver, have=ver if k == 6 else ver - 1, relay=relay)

    def test_label_command_format(self):
        self.assertEqual(cc.label_command("F501", 7, water_keys()[4]), "LABEL F501 5 7 5 1 5741544552")
        off = {"key": 6, "name": "KEY 6", "icon": 0, "enabled": False, "urgent": False}
        self.assertEqual(cc.label_command("F501", 7, off), "LABEL F501 6 7 0 0 4B45592036")
        urgent = {"key": 3, "name": "PAIN", "icon": 7, "enabled": True, "urgent": True}
        self.assertEqual(cc.label_command("F501", 1, urgent), "LABEL F501 3 1 7 3 5041494E")

    def test_validation(self):
        bad = [
            ("not a list", "list"),
            ([{"key": 2}], "missing"),
            ([*water_keys()[:4], {**water_keys()[4], "name": "Wässer"}, water_keys()[5]], "plain"),
            ([*water_keys()[:4], {**water_keys()[4], "name": "THIRTEEN CHAR"}, water_keys()[5]], "plain"),
            ([*water_keys()[:4], {**water_keys()[4], "name": ""}, water_keys()[5]], "needs a name"),
            ([*water_keys()[:4], {**water_keys()[4], "icon": 99}, water_keys()[5]], "icon"),
            ([{**water_keys()[0], "name": "HELLO"}, *water_keys()[1:]], "key 1"),
        ]
        for keys, msg in bad:
            with self.assertRaises(ValueError) as cm:
                cc.check_labels(keys)
            self.assertIn(msg, str(cm.exception), keys)
        # A switched-off key keeps a placeholder name and can never be urgent
        keys = water_keys()
        keys[5] = {"key": 6, "name": "", "icon": 0, "enabled": False, "urgent": True}
        self.assertEqual(cc.check_labels(keys)[5], {"key": 6, "name": "KEY 6", "icon": 0, "enabled": False,
                                                    "urgent": False})

    def test_change_is_logged_and_sent_at_next_check_in(self):
        self.hb(listen=False)                       # relay known, in poll mode
        view = self.hub.set_labels("F501", water_keys(), "sister.anu")
        self.assertEqual((view["version"], view["in_use"], view["keys_waiting"]), (1, 0, 6))
        self.assertEqual(self.label_cmds(), [], "a poll-mode relay is not listening now")
        changes = self.hub.store.label_changes()
        self.assertEqual(len(changes), 1)
        self.assertEqual((changes[0]["key"], changes[0]["before"]["name"], changes[0]["after"]["name"],
                          changes[0]["user"]), (5, "KEY 5", "WATER", "sister.anu"))
        self.hb(seq=2)                              # listening: all six keys go out
        self.assertEqual(len(self.label_cmds()), 6)
        self.assertIn("LABEL F501 5 1 5 1 5741544552", self.label_cmds())
        for k in range(1, 6):
            self.labeled(k, 1, have=0)
        self.assertEqual(self.hub.store.label_sets()["F501"]["in_use"], 0)
        self.labeled(6, 1, have=1)                  # relay switched to v1 after the sixth
        self.assertEqual(self.hub.store.label_sets()["F501"]["in_use"], 1)
        self.radio.sent.clear()
        self.hb(seq=3)
        self.assertEqual(self.label_cmds(), [], "nothing left to send")

    def test_same_sf_relay_gets_labels_at_once(self):
        self.hb(relay="F101", listen=False, poll=False)
        self.hub.set_labels("F101", water_keys(), "nurse")
        self.assertEqual(len(self.label_cmds()), 6)

    def test_saving_without_changes_makes_no_new_version(self):
        self.hub.set_labels("F501", water_keys(), "a")
        self.hub.set_labels("F501", water_keys(), "b")
        self.assertEqual(self.hub.store.label_sets()["F501"]["version"], 1)
        self.assertEqual(len(self.hub.store.label_changes()), 1)

    def test_clears_go_before_labels(self):
        self.hb(listen=False)
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0501", "msg": 1, "kind": 2, "hops": 1, "via": "F501",
                                     "batt": 3900, "rssi": -60}))
        self.hub.handle_request(self.hub.store.open_requests()[0]["id"])
        self.hub.set_labels("F501", water_keys(), "nurse")
        self.radio.sent.clear()
        self.hb(seq=2)
        self.assertEqual(self.radio.sent, ["CLEAR F501 0501 2"])
        self.hub.on_line(radio_line({"ev": "cleared", "relay": "F501", "src": "0501", "kind": 2, "ok": True}))
        self.hb(seq=3)
        self.assertEqual(len(self.label_cmds()), 6)

    def test_unanswered_labels_wait_for_next_check_in(self):
        self.hub.set_labels("F501", water_keys(), "nurse")
        self.hb()
        self.labeled(1, 1, None, ok=False, why="no_answer")
        self.radio.sent.clear()
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0501", "msg": 2, "kind": 3, "hops": 1, "via": "F501",
                                     "batt": 3900, "rssi": -60, "listen": True}))
        self.assertEqual(self.label_cmds(), [], "a failed round waits for a heartbeat")
        self.hb(seq=2)
        self.assertEqual(len(self.label_cmds()), 6, "the heartbeat ends the wait")

    def test_relay_restart_mid_set_resends_everything(self):
        self.hub.set_labels("F501", water_keys(), "nurse")
        self.hb()
        for k in range(1, 7):
            self.labeled(k, 1, have=0)              # all confirmed, but the relay never switched
        self.assertEqual(self.hub._pending_labels["F501"], set(range(1, 7)))

    def test_reports_on_old_versions_are_ignored(self):
        self.hub.set_labels("F501", water_keys(), "nurse")
        keys = water_keys()
        keys[5] = {"key": 6, "name": "TOILET", "icon": 6, "enabled": True, "urgent": False}
        self.hub.set_labels("F501", keys, "nurse")
        self.labeled(6, 1, have=1)
        self.assertEqual(self.hub.store.label_sets()["F501"]["in_use"], 0)
        self.assertEqual(len(self.hub._pending_labels["F501"]), 6)

    def test_calls_named_as_the_relay_shows_them_until_it_has_the_new_set(self):
        self.hub.set_labels("F501", water_keys(), "nurse")          # saved, not yet on the relay
        fwd = {"ev": "fwd", "src": "0501", "kind": 5, "hops": 1, "via": "F501", "batt": 3900, "rssi": -60}
        self.hub.on_line(radio_line({**fwd, "msg": 10}))
        self.assertEqual(self.hub.snapshot()["requests"][0]["label"], "KEY 5")
        self.relay_takes(1)
        self.hub.on_line(radio_line({**fwd, "msg": 11}))
        req = self.hub.snapshot()["requests"][0]
        self.assertEqual((req["label"], req["icon"]), ("WATER", 5))

    def test_labels_are_not_queued_again_while_the_hub_radio_has_them(self):
        """Field bug 11 Nov: every forward re-queued all labels and used up the hub radio's airtime."""
        self.hub.set_labels("F501", water_keys(), "nurse")
        fwd = {"ev": "fwd", "src": "0501", "kind": 2, "hops": 1, "via": "F501", "batt": 3900, "rssi": -60,
               "listen": True}
        for m in range(20, 26):                                       # six forwards within seconds
            self.hub.on_line(radio_line({**fwd, "msg": m}))
        self.assertEqual(len(self.label_cmds()), 6, "the set goes out once")
        self.labeled(1, 1, have=0)
        self.labeled(2, 1, None, ok=False, why="no_answer")           # window closed: wait for a heartbeat
        self.radio.sent.clear()
        self.hb(seq=5)
        self.assertEqual(len(self.label_cmds()), 5, "the rest goes out at the next check-in")
        self.radio.sent.clear()
        with mock.patch.object(cc.time, "time", return_value=time.time() + cc.LABEL_INFLIGHT_S + 1):
            self.hub.on_line(radio_line({**fwd, "msg": 30}))         # reports lost: resend after the pause
        self.assertEqual(len(self.label_cmds()), 5)

    def test_unconfirmed_labels_slow_down_after_a_few_rounds(self):
        """19 Dec: a hub radio with old firmware never confirmed; the Pi sent the labels 478 times in a night."""
        self.hub.set_labels("F501", water_keys(), "nurse")        # first round goes out at once
        t0 = time.time()
        rounds = 1 if self.label_cmds() else 0
        for i in range(12):                     # a check-in every 60 s for 12 minutes, nothing confirmed
            self.radio.sent.clear()
            with mock.patch.object(cc.time, "time", return_value=t0 + 60 * i):
                self.hb(seq=10 + i)
            rounds += 1 if self.label_cmds() else 0
        self.assertEqual(rounds, cc.LABEL_FAST_ROUNDS, "fast rounds, then at most every LABEL_RETRY_S")
        self.radio.sent.clear()
        with mock.patch.object(cc.time, "time", return_value=t0 + 120 + cc.LABEL_RETRY_S + 1):
            self.hb(seq=30)
        self.assertEqual(len(self.label_cmds()), 6, "and again after LABEL_RETRY_S")
        # One key confirmed: progress, so fast rounds again
        with mock.patch.object(cc.time, "time", return_value=t0 + 120 + cc.LABEL_RETRY_S + 2):
            self.labeled(1, 1, have=0)
        self.assertNotIn("F501", self.hub._label_rounds)

    def test_versions_are_unique_across_floors(self):
        self.hub.set_labels("F501", water_keys(), "nurse")
        self.hub.set_labels("F201", water_keys(), "nurse")
        sets = self.hub.store.label_sets()
        self.assertEqual((sets["F501"]["version"], sets["F201"]["version"]), (1, 2))

    def test_pending_labels_survive_a_hub_restart(self):
        self.hub.set_labels("F501", water_keys(), "nurse")
        hub2 = cc.Hub(self.hub.store, {})
        self.assertEqual(hub2._pending_labels["F501"], set(range(1, 7)))

    def test_call_keeps_the_name_it_had_when_pressed(self):
        self.hub.set_labels("F501", water_keys(), "nurse")
        self.relay_takes(1)
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0501", "msg": 3, "kind": 5, "hops": 1, "via": "F501",
                                     "batt": 3900, "rssi": -60}))
        keys = water_keys()
        keys[4]["name"] = "TEA"
        self.hub.set_labels("F501", keys, "nurse")
        self.relay_takes(2)
        req = self.hub.snapshot()["requests"][0]
        self.assertEqual((req["kind"], req["label"], req["icon"], req["urgent"]), (5, "WATER", 5, False))

    def test_urgent_key_is_flagged_for_the_dashboard(self):
        self.hub.set_labels("F501", water_keys(urgent=True), "nurse")
        self.relay_takes(1)
        self.hub.on_line(radio_line({"ev": "fwd", "src": "0501", "msg": 4, "kind": 5, "hops": 1, "via": "F501",
                                     "batt": 3900, "rssi": -60}))
        self.assertTrue(self.hub.snapshot()["requests"][0]["urgent"])

    def test_floors_listed_for_settings(self):
        self.hb(relay="F201", listen=False)
        views = {v["relay"]: v for v in self.hub.snapshot()["labels"]}
        self.assertEqual(set(views), {"F201", "F501"})      # heard, and named in devices.json
        self.assertEqual(views["F501"]["name"], "Floor 5 relay")
        self.assertEqual(views["F201"]["keys"][0]["name"], "EMERGENCY")


class LabelHttpTest(AuthHttpTest):
    """The key settings API: login, JSON only, validation, audit user."""

    def post_json(self, path, obj, cookie, ctype="application/json"):
        con = http.client.HTTPConnection("127.0.0.1", self.port, timeout=5)
        con.request("POST", path, body=json.dumps(obj), headers={"Cookie": cookie or "", "Content-Type": ctype})
        res = con.getresponse()
        data = res.read()
        con.close()
        return res, data

    def test_labels_api(self):
        self.assertEqual(self.post_json("/api/labels/F501", {"keys": water_keys()}, None)[0].status, 401)
        _, cookie = self.login()
        res, data = self.post_json("/api/labels/F501", {"keys": water_keys()}, cookie)
        self.assertEqual((res.status, json.loads(data)["version"]), (200, 1))
        self.assertEqual(self.hub.store.label_changes()[0]["user"], "nurse")
        res, data = self.post_json("/api/labels/F501", {"keys": "x"}, cookie)
        self.assertEqual(res.status, 400)
        self.assertEqual(self.post_json("/api/labels/F501", {"keys": water_keys()}, cookie,
                                        ctype="application/x-www-form-urlencoded")[0].status, 415)
        res, data = self.req("GET", "/api/state", cookie=cookie)
        st = json.loads(data)
        self.assertEqual(st["labels"][0]["keys"][4]["name"], "WATER")
        self.assertEqual(st["icons"][5], "water")

    # The parent class's tests are not repeated here
    test_nothing_without_login = test_login_then_use_then_logout = None
    test_wrong_password_and_unknown_user = test_lock_out_after_five_wrong_passwords = None
    test_password_is_not_stored = test_removed_user_is_logged_out = None
    test_no_users_shows_setup_page = test_expired_session = None


class LossReportTest(unittest.TestCase):
    """hub/loss_report.py: gaps in the stored message numbers of automatic test calls."""

    def test_gaps_restarts_and_wrap(self):
        import io
        import loss_report as lr
        with tempfile.TemporaryDirectory() as tmp:
            db = Path(tmp) / "t.db"
            hub = cc.Hub(cc.Store(db), {})
            hub.set_serial(True, "test", FakeRadio(db))
            def call(src, msg, kind=2):
                hub.on_line(radio_line({"ev": "fwd", "src": src, "msg": msg, "kind": kind, "hops": 1, "via": "F101",
                                        "batt": 3900, "rssi": -70}))
            for m in (100, 101, 103, 104, 107):          # 102, 105, 106 lost
                call("1001", m)
            for m in (65534, 65535, 0, 1):               # counter wraps: nothing lost
                call("1002", m)
            for m in (10, 11, 40000, 40001, 40003):      # power-on (random restart), then 40002 lost
                call("1003", m)
            hub.on_line(radio_line({"ev": "fwd", "src": "1001", "msg": 108, "kind": 16, "hops": 1, "via": "F101",
                                    "batt": 3900, "rssi": -70}))   # button status: not a call
            hub.store.close()
            out = io.StringIO()
            r = lr.report(db, 0, csv_path=Path(tmp) / "c.csv", out=out)
            self.assertEqual(r["1001"]["missing"], [102, 105, 106])
            self.assertEqual(r["1001"]["expected"], 8)
            self.assertEqual(r["1002"]["missing"], [])
            self.assertEqual((r["1003"]["missing"], r["1003"]["restarts"]), ([40002], 1))
            self.assertIn("37.5%", out.getvalue())
            self.assertEqual(len((Path(tmp) / "c.csv").read_text().splitlines()), 15)

    def test_check_in_gaps_are_not_lost_calls(self):
        """19 Dec: two check-ins of board 1003 (#2819 after a 46-min quiet spell) showed up as lost calls."""
        import io
        import loss_report as lr
        with tempfile.TemporaryDirectory() as tmp:
            db = Path(tmp) / "t.db"
            hub = cc.Hub(cc.Store(db), {})
            hub.set_serial(True, "test", FakeRadio(db))
            t0 = time.time() - 7200
            for dt, m in ((0, 2818), (46 * 60, 2820), (47 * 60, 2822)):   # 2819: check-in. 2821: 1 min, lost
                with mock.patch.object(cc.time, "time", return_value=t0 + dt):
                    hub.on_line(radio_line({"ev": "fwd", "src": "1003", "msg": m, "kind": 2, "hops": 1,
                                            "via": "F101", "batt": 3900, "rssi": -30}))
            hub.store.close()
            r = lr.report(db, 0, out=io.StringIO())
            self.assertEqual((r["1003"]["missing"], r["1003"]["checkins"], r["1003"]["expected"]), ([2821], 1, 4))
            r = lr.report(db, 0, out=io.StringIO(), checkin_min=0)        # check-in rule off: both missing
            self.assertEqual(r["1003"]["missing"], [2819, 2821])


if __name__ == "__main__":
    unittest.main()
