#!/usr/bin/env python3
"""Tests for analyze_log.py. Run from the repository root:

    python3 -m unittest discover -s tools -p "test_*.py"
"""

import io
import json
import os
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import analyze_log as al  # noqa: E402

T0 = 1_795_000_000_000   # arbitrary start, ms
PERIOD = 900             # seconds
TOPIC = "plant/plant-05/"


class Log:
    """Builds a synthetic messages.jsonl, one helper per kind of line."""

    def __init__(self):
        self.lines = []

    def _add(self, at_s, topic, payload):
        self.lines.append(json.dumps({"rx": "x", "rx_ms": T0 + int(at_s * 1000), "topic": topic, "payload": payload}))

    def tele(self, at_s, seq, boot=1, late_s=0, period_s=PERIOD, reset="poweron", conn=1, dropped=0, ts=True,
             uptime_s=None):
        taken_s = at_s - late_s
        if uptime_s is None:
            uptime_s = (seq - 1) * period_s + 5        # first reading 5 s after boot, then one per period
        self._add(at_s, TOPIC + "telemetry", {
            "device_id": "plant-05", "boot": boot, "seq": seq,
            "ts": (T0 // 1000 + int(taken_s)) if ts else 0,
            "soil_pct": 30.0, "uptime_s": uptime_s, "late_s": late_s, "period_s": period_s, "reset": reset,
            "conn": conn, "dropped": dropped, "alerts": []})

    def link(self, at_s, state):
        self._add(at_s, "local/mqtt", {"kind": "mqtt", "state": state})

    def status(self, at_s, value):
        self._add(at_s, TOPIC + "status", value)

    def alert(self, at_s, kind, active):
        self._add(at_s, TOPIC + "alert", {"device_id": "plant-05", "type": kind, "active": active,
                                           "value": 1.0, "threshold": 2.0, "ts": 0})

    def heartbeat(self, at_s):
        self._add(at_s, "local/heartbeat", "alive")

    def heartbeats(self, start_s, end_s, skip=()):
        """One heartbeat a minute, except inside the (from, to) ranges in skip."""
        t = start_s
        while t <= end_s:
            if not any(a <= t < b for a, b in skip):
                self.heartbeat(t)
            t += 60

    def start(self, at_s):
        self._add(at_s, "local/start", {"kind": "start", "text": "Node-RED started"})

    def analyze(self, **kw):
        records, bad = al.load_lines(self.lines)
        report = al.analyze(records, **kw)
        report["_bad"] = bad
        return report


class CleanRun(unittest.TestCase):
    def test_every_message_arrives(self):
        log = Log()
        for i in range(10):
            log.tele(i * PERIOD, seq=i + 1)
        r = log.analyze()
        self.assertEqual(r["unique"], 10)
        self.assertEqual(r["expected_by_seq"], 10)
        self.assertEqual(r["expected_by_time"], 10)      # 9 periods long -> 10 messages
        self.assertEqual(r["lost"], 0)
        self.assertEqual(r["late"], 0)
        self.assertEqual(r["gaps"], [])
        self.assertEqual(r["restarts"], [])
        self.assertAlmostEqual(r["coverage_pct"], 100.0)
        self.assertEqual(r["period_s"], PERIOD)

    def test_full_72_hours(self):
        log = Log()
        for i in range(289):                               # 72 h at 15 min, both ends included
            log.tele(i * PERIOD, seq=i + 1)
        r = log.analyze()
        self.assertAlmostEqual(r["duration_s"] / 3600.0, 72.0)
        self.assertEqual(r["unique"], 289)
        self.assertEqual(r["expected_by_time"], 289)
        self.assertEqual(r["gaps"], [])

    def test_logging_started_in_the_middle_of_a_boot(self):
        log = Log()
        for i in range(5):
            log.tele(i * PERIOD, seq=57 + i)               # first message we see is seq 57
        r = log.analyze()
        self.assertEqual(r["expected_by_seq"], 5)          # not 61
        self.assertEqual(r["lost"], 0)


class LostMessages(unittest.TestCase):
    def test_missing_sequence_numbers_are_counted_and_listed(self):
        log = Log()
        for seq in (1, 2, 5, 6):                           # 3 and 4 never arrive
            log.tele((seq - 1) * PERIOD, seq=seq)
        r = log.analyze()
        self.assertEqual(r["expected_by_seq"], 6)
        self.assertEqual(r["unique"], 4)
        self.assertEqual(r["lost"], 2)
        self.assertEqual(r["lost_detail"], [(1, [3, 4])])
        self.assertEqual(len(r["gaps"]), 1)
        gap = r["gaps"][0]
        self.assertEqual(gap["lost"], 2)
        self.assertAlmostEqual(gap["duration_s"], 3 * PERIOD)
        self.assertIn("lost in transit", gap["cause"])

    def test_duplicates_are_not_counted_twice(self):
        log = Log()
        log.tele(0, seq=1)
        log.tele(1, seq=1)
        log.tele(PERIOD, seq=2)
        r = log.analyze()
        self.assertEqual(r["unique"], 2)
        self.assertEqual(r["duplicates"], 1)
        self.assertEqual(r["lost"], 0)


class Reboot(unittest.TestCase):
    def test_restart_is_reported_with_its_reason(self):
        log = Log()
        log.tele(0, seq=1, boot=7)
        log.tele(PERIOD, seq=2, boot=7)
        log.tele(4 * PERIOD, seq=1, boot=8, reset="task_wdt")    # came back 3 periods later
        log.tele(5 * PERIOD, seq=2, boot=8, reset="task_wdt")
        r = log.analyze()
        self.assertEqual(len(r["restarts"]), 1)
        self.assertEqual(r["restarts"][0]["boot"], 8)
        self.assertEqual(r["restarts"][0]["reset"], "task_wdt")
        self.assertEqual(r["expected_by_seq"], 4)
        self.assertEqual(r["lost"], 0)
        self.assertEqual(len(r["gaps"]), 1)
        self.assertIn("restarted", r["gaps"][0]["cause"])
        self.assertIn("task_wdt", r["gaps"][0]["cause"])

    def test_first_messages_of_a_new_boot_lost(self):
        log = Log()
        log.tele(0, seq=1, boot=7)
        log.tele(3 * PERIOD, seq=3, boot=8, reset="brownout")     # seq 1 and 2 of boot 8 missing
        r = log.analyze()
        self.assertEqual(r["lost"], 2)
        self.assertEqual(r["lost_detail"], [(8, [1, 2])])
        self.assertEqual(r["gaps"][0]["lost"], 2)

    def test_outage_that_ends_in_a_restart_is_not_just_a_restart(self):
        # Wi-Fi goes down at 2 h. The board keeps queuing readings in RAM. Someone power-cycles it
        # at 12 h and it reconnects. The ~40 queued readings are gone and seq cannot show them.
        log = Log()
        for i in range(9):
            log.tele(i * PERIOD, seq=i + 1, boot=3)           # last message at 2 h
        back = 12 * 3600
        log.tele(back + 10, seq=1, boot=4, uptime_s=5)
        log.tele(back + 10 + PERIOD, seq=2, boot=4)
        r = log.analyze()
        self.assertEqual(r["lost"], 0)                        # nothing missing by sequence number
        gap = r["gaps"][0]
        self.assertIn("silent for", gap["cause"])
        self.assertIn("then restarted", gap["cause"])
        self.assertEqual(gap["unaccounted"], 40)              # 10 h of readings
        self.assertEqual(r["unaccounted"], 40)

    def test_restart_followed_by_a_long_reconnect(self):
        # Crash right after seq 2, reboot at once, but the broker is unreachable for 3 periods.
        log = Log()
        log.tele(0, seq=1, boot=7)
        log.tele(PERIOD, seq=2, boot=7)
        back = 4 * PERIOD
        log.tele(back, seq=1, boot=8, reset="panic", late_s=back - (PERIOD + 20), uptime_s=5)
        log.tele(back + 1, seq=2, boot=8, reset="panic", late_s=back + 1 - (2 * PERIOD + 20))
        log.tele(back + 2, seq=3, boot=8, reset="panic", late_s=back + 2 - (3 * PERIOD + 20))
        r = log.analyze()
        gap = r["gaps"][0]
        self.assertEqual(gap["cause"], "Device restarted (reset reason: panic)")
        self.assertEqual(gap["unaccounted"], 0)

    def test_boots_that_never_got_a_message_through_are_counted(self):
        log = Log()
        log.tele(0, seq=1, boot=7)
        log.tele(PERIOD, seq=1, boot=20, reset="brownout")    # 13 restarts, only one visible
        r = log.analyze()
        self.assertEqual(r["restarts_seen"], 1)
        self.assertEqual(r["restarts_total"], 13)
        self.assertIn("device restarts: 13", al.format_report(r))

    def test_dropped_counter_is_summed_over_boots(self):
        log = Log()
        log.tele(0, seq=1, boot=1, dropped=2)
        log.tele(PERIOD, seq=2, boot=1, dropped=5)
        log.tele(2 * PERIOD, seq=1, boot=2, dropped=3)        # the counter restarts with the boot
        r = log.analyze()
        self.assertEqual(r["dropped_by_device"], 8)

    def test_quick_restart_without_a_gap(self):
        log = Log()
        log.tele(0, seq=1, boot=1)
        log.tele(30, seq=1, boot=2)                               # reset button: back in 30 s
        log.tele(30 + PERIOD, seq=2, boot=2)
        r = log.analyze()
        self.assertEqual(len(r["restarts"]), 1)
        self.assertEqual(r["gaps"], [])                           # no gap longer than 1.5 periods


class SilenceAtTheEnds(unittest.TestCase):
    def test_device_dies_and_never_comes_back(self):
        log = Log()
        for i in range(40):                                  # 10 hours of data
            log.tele(i * PERIOD, seq=i + 1)
        log.heartbeats(0, 72 * 3600)                         # Node-RED keeps running for 72 h
        r = log.analyze()
        self.assertEqual(r["unique"], 40)
        self.assertEqual(len(r["gaps"]), 1)
        gap = r["gaps"][0]
        self.assertIn("stopped sending", gap["cause"])
        self.assertAlmostEqual(gap["duration_s"], 72 * 3600 - 39 * PERIOD)
        self.assertEqual(gap["unaccounted"], 288 - 39)
        self.assertEqual(r["expected_by_time"], 289)
        self.assertLess(r["coverage_by_time_pct"], 15.0)
        self.assertAlmostEqual(r["coverage_pct"], 100.0)     # seq numbers alone cannot see this

    def test_last_will_at_the_end_is_named(self):
        log = Log()
        log.status(0, "online")
        log.tele(0, seq=1)
        log.status(60, "offline")
        log.heartbeats(0, 4 * PERIOD)
        r = log.analyze()
        self.assertIn("went offline", r["gaps"][-1]["cause"])

    def test_silence_at_the_start_of_the_window(self):
        log = Log()
        log.heartbeats(0, 30 * 3600)
        for i in range(40):
            log.tele(20 * 3600 + i * PERIOD, seq=i + 1)      # nothing for the first 20 hours
        r = log.analyze(start_ms=T0, end_ms=T0 + 30 * 3600 * 1000)
        self.assertEqual(len(r["gaps"]), 1)
        self.assertEqual(r["gaps"][0]["start_ms"], T0)
        self.assertIn("start of the window", r["gaps"][0]["cause"])
        self.assertEqual(r["gaps"][0]["unaccounted"], 80)

    def test_receiver_started_late(self):
        log = Log()
        log.start(5 * 3600)                                   # Node-RED only started 5 h into the window
        log.heartbeats(5 * 3600, 6 * 3600)
        log.tele(5 * 3600 + 10, seq=21)
        r = log.analyze(start_ms=T0)
        self.assertEqual(len(r["receiver_holes"]), 1)
        self.assertIn("Receiver", r["gaps"][0]["cause"])


class Outage(unittest.TestCase):
    def make(self):
        """Wi-Fi drops after seq 2. Seq 3-5 are taken offline and delivered together later."""
        log = Log()
        log.status(0, "online")
        log.tele(0, seq=1)
        log.tele(PERIOD, seq=2)
        log.status(PERIOD + 40, "offline")                         # Last Will
        back = 5 * PERIOD - 100
        log.status(back, "online")
        log.tele(back + 1, seq=3, late_s=back + 1 - 2 * PERIOD, conn=2)
        log.tele(back + 2, seq=4, late_s=back + 2 - 3 * PERIOD, conn=2)
        log.tele(back + 3, seq=5, late_s=back + 3 - 4 * PERIOD, conn=2)
        log.tele(5 * PERIOD, seq=6, conn=2)
        return log, back

    def test_queued_readings_are_late_but_not_lost(self):
        log, back = self.make()
        r = log.analyze()
        self.assertEqual(r["unique"], 6)
        self.assertEqual(r["lost"], 0)
        self.assertEqual(r["late"], 3)
        self.assertAlmostEqual(r["coverage_pct"], 100.0)

    def test_gap_is_blamed_on_the_connection(self):
        log, back = self.make()
        r = log.analyze()
        self.assertEqual(len(r["gaps"]), 1)
        gap = r["gaps"][0]
        self.assertIn("lost its Wi-Fi or broker connection", gap["cause"])
        self.assertEqual(gap["queued"], 3)
        self.assertEqual(gap["lost"], 0)
        text = " ".join(gap["evidence"])
        self.assertIn("Last Will", text)
        self.assertIn("1 -> 2", text)

    def test_offline_time_comes_from_the_status_topic(self):
        log, back = self.make()
        r = log.analyze()
        self.assertEqual(len(r["offline_spans"]), 1)
        self.assertAlmostEqual(r["offline_s"], back - (PERIOD + 40))
        self.assertLess(r["connected_pct"], 100.0)

    def test_still_offline_at_the_end(self):
        log = Log()
        log.status(0, "online")
        log.tele(0, seq=1)
        log.status(100, "offline")
        log.heartbeat(1100)                                        # log keeps going for 1000 s
        r = log.analyze()
        self.assertEqual(len(r["offline_spans"]), 1)
        self.assertAlmostEqual(r["offline_s"], 1000)

    def test_reading_taken_before_the_clock_was_set(self):
        log = Log()
        log.tele(0, seq=1)
        log.tele(4 * PERIOD, seq=2, late_s=3 * PERIOD, ts=False, conn=2)   # no ts: use arrival - late_s
        log.tele(4 * PERIOD + 1, seq=3, conn=2)
        r = log.analyze()
        self.assertEqual(r["gaps"][0]["queued"], 1)


class Receiver(unittest.TestCase):
    def test_gap_while_node_red_was_down_is_blamed_on_the_receiver(self):
        log = Log()
        log.start(0)
        log.heartbeats(0, 6 * PERIOD, skip=[(PERIOD + 100, 4 * PERIOD)])   # laptop asleep
        log.tele(0, seq=1)
        log.tele(PERIOD, seq=2)
        log.tele(4 * PERIOD, seq=5)                                         # 3 and 4 were sent, nobody listened
        log.tele(5 * PERIOD, seq=6)
        r = log.analyze()
        self.assertTrue(r["has_heartbeat"])
        self.assertEqual(len(r["receiver_holes"]), 1)
        self.assertEqual(len(r["gaps"]), 1)
        self.assertIn("Receiver", r["gaps"][0]["cause"])
        self.assertEqual(r["gaps"][0]["lost"], 2)

    def test_without_heartbeat_lines_nothing_is_blamed_on_the_receiver(self):
        log = Log()
        log.tele(0, seq=1)
        log.tele(4 * PERIOD, seq=4)
        r = log.analyze()
        self.assertFalse(r["has_heartbeat"])
        self.assertEqual(r["receiver_holes"], [])
        self.assertNotIn("Receiver", r["gaps"][0]["cause"])

    def test_dashboard_lost_its_own_broker_link(self):
        # Node-RED keeps running (heartbeats continue) but its MQTT connection is down for 2 h.
        log = Log()
        log.heartbeats(0, 4 * 3600)
        for i in range(5):
            log.tele(i * PERIOD, seq=i + 1)                    # up to 1 h
        log.link(3600 + 30, "disconnected")
        log.link(3 * 3600 + 30, "connected")
        log.tele(3 * 3600 + PERIOD, seq=14)                    # seq 6..13 were sent, nobody heard them
        r = log.analyze()
        self.assertEqual(r["receiver_holes"], [])
        self.assertEqual(len(r["link_holes"]), 1)
        gap = r["gaps"][0]
        self.assertIn("Receiver", gap["cause"])
        self.assertEqual(gap["lost"], 8)
        self.assertEqual(r["lost_while_receiver_deaf"], 8)
        self.assertIn("receiver was not listening", al.format_report(r))

    def test_link_blip_at_start_up_is_ignored(self):
        log = Log()
        log.link(0, "disconnected")
        log.link(1, "connected")
        log.tele(2, seq=1)
        r = log.analyze()
        self.assertEqual(r["link_holes"], [])

    def test_receiver_restarts_are_counted(self):
        log = Log()
        log.start(0)
        log.tele(1, seq=1)
        log.start(500)
        r = log.analyze()
        self.assertEqual(len(r["receiver_starts"]), 2)


class Periods(unittest.TestCase):
    def test_fast_mode_uses_its_own_gap_limit(self):
        log = Log()
        for i in range(6):
            log.tele(i * 10, seq=i + 1, period_s=10)        # FAST: every 10 s
        log.tele(50 + 40, seq=10, period_s=10)              # 40 s of silence at a 10 s period
        r = log.analyze()
        self.assertEqual(r["period_s"], 10)
        self.assertEqual(len(r["gaps"]), 1)
        self.assertEqual(r["gaps"][0]["lost"], 3)

    def test_an_hour_of_fast_mode_does_not_change_the_usual_period(self):
        log = Log()
        seq = 0
        for i in range(8):                                     # 2 h at 15 min
            seq += 1
            log.tele(i * PERIOD, seq=seq)
        start_fast = 8 * PERIOD
        for i in range(360):                                   # 1 h at 10 s: far more messages
            seq += 1
            log.tele(start_fast + i * 10, seq=seq, period_s=10)
        for i in range(1, 100):                                # back to 15 min for a day
            seq += 1
            log.tele(start_fast + 3600 + i * PERIOD, seq=seq)
        r = log.analyze()
        self.assertEqual(r["period_s"], PERIOD)
        self.assertLess(r["expected_by_time"], 200)

    def test_switching_period_is_not_a_gap(self):
        log = Log()
        log.tele(0, seq=1, period_s=10)
        log.tele(10, seq=2, period_s=10)
        log.tele(10 + PERIOD, seq=3, period_s=PERIOD)       # switched back to 15 min
        r = log.analyze()
        self.assertEqual(r["gaps"], [])
        self.assertEqual(sorted(r["periods_seen"]), [10, PERIOD])


class Window(unittest.TestCase):
    def test_start_and_end_cut_the_log(self):
        log = Log()
        for i in range(10):
            log.tele(i * PERIOD, seq=i + 1)
        r = log.analyze(start_ms=T0 + 2 * PERIOD * 1000, end_ms=T0 + 6 * PERIOD * 1000)
        self.assertEqual(r["unique"], 5)                    # seq 3..7
        self.assertEqual(r["expected_by_seq"], 5)
        self.assertEqual(r["lost"], 0)
        self.assertAlmostEqual(r["duration_s"], 4 * PERIOD)

    def test_parse_time(self):
        self.assertEqual(al.parse_time("1970-01-01T00:00:01Z"), 1000)
        self.assertEqual(al.parse_time("1970-01-01T01:00:00+01:00"), 0)
        self.assertIsInstance(al.parse_time("2026-11-20T16:00"), int)       # local time, just must parse
        with self.assertRaises(ValueError):
            al.parse_time("yesterday")


class OddInput(unittest.TestCase):
    def test_empty_log(self):
        r = Log().analyze()
        self.assertEqual(r["lines"], 0)
        self.assertIn("no messages", al.format_report(r))

    def test_only_status_lines(self):
        log = Log()
        log.status(0, "online")
        log.status(10, "offline")
        r = log.analyze()
        self.assertEqual(r["telemetry_received"], 0)
        self.assertIn("No telemetry", al.format_report(r))

    def test_single_message(self):
        log = Log()
        log.tele(0, seq=1)
        r = log.analyze()
        self.assertEqual(r["unique"], 1)
        self.assertEqual(r["gaps"], [])
        self.assertIn("received (unique):", al.format_report(r))

    def test_bad_lines_are_skipped_and_counted(self):
        log = Log()
        log.tele(0, seq=1)
        log.lines.append("{ this is not json")
        log.lines.append(json.dumps({"rx_ms": "soon", "topic": "x"}))
        log.lines.append(json.dumps(["not", "an", "object"]))
        log.lines.append("")
        log.tele(PERIOD, seq=2)
        r = log.analyze()
        self.assertEqual(r["_bad"], 3)
        self.assertEqual(r["unique"], 2)

    def test_telemetry_that_is_not_ours(self):
        log = Log()
        log.tele(0, seq=1)
        log._add(5, TOPIC + "telemetry", "not json at all")
        log._add(6, TOPIC + "telemetry", {"hello": "world"})
        log._add(7, TOPIC + "telemetry", {"boot": "x", "seq": None, "late_s": "soon", "period_s": 0})
        log.tele(PERIOD, seq=2)
        r = log.analyze()
        self.assertEqual(r["not_json"], 3)
        self.assertEqual(r["unique"], 2)

    def test_nan_and_infinity_do_not_crash(self):
        log = Log()
        log.tele(0, seq=1)
        log.lines.append('{"rx_ms": NaN, "topic": "plant/plant-05/telemetry", "payload": {}}')
        log.lines.append('{"rx_ms": %d, "topic": "plant/plant-05/telemetry", '
                         '"payload": {"boot": NaN, "seq": 1e999, "late_s": Infinity}}' % (T0 + 5000))
        log.lines.append('{"rx_ms": %d, "topic": "plant/plant-05/telemetry", '
                         '"payload": {"boot": 1, "seq": 2, "ts": NaN, "late_s": Infinity, "period_s": NaN, '
                         '"uptime_s": -5, "reset": 7}}' % (T0 + PERIOD * 1000))
        r = log.analyze()
        self.assertEqual(r["_bad"], 1)
        self.assertEqual(r["not_json"], 1)
        self.assertEqual(r["unique"], 2)
        al.format_report(r)

    def test_alerts_are_summarised(self):
        log = Log()
        log.tele(0, seq=1)
        log.alert(10, "soil_dry", True)
        log.alert(20, "soil_dry", False)
        log.alert(30, "soil_dry", True)
        log.alert(40, "too_dark", True)
        r = log.analyze()
        self.assertEqual(r["alerts"], {"soil_dry": (2, 1), "too_dark": (1, 0)})


class Output(unittest.TestCase):
    def test_report_text_has_every_section(self):
        log, _ = Outage().make()
        text = al.format_report(log.analyze(), "messages.jsonl")
        for heading in ("UPTIME", "MESSAGES EXPECTED VS. RECEIVED", "GAPS", "TABLE FOR THE REPORT"):
            self.assertIn(heading, text)
        self.assertIn("| Start | Duration | Cause | Fix or lesson |", text)

    def test_seq_ranges(self):
        self.assertEqual(al._seq_ranges([3, 4, 5, 9]), "3-5, 9")
        self.assertEqual(al._seq_ranges([1]), "1")
        self.assertEqual(al._seq_ranges([]), "")

    def test_command_line(self):
        log, _ = Outage().make()
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "messages.jsonl")
            with open(path, "w") as f:
                f.write("\n".join(log.lines) + "\n")
            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(al.main([path]), 0)
            self.assertIn("received (unique):", out.getvalue())

            out = io.StringIO()
            with redirect_stdout(out):
                self.assertEqual(al.main([path, "--json"]), 0)
            self.assertEqual(json.loads(out.getvalue())["unique"], 6)

            with redirect_stderr(io.StringIO()):
                self.assertEqual(al.main([os.path.join(d, "missing.jsonl")]), 1)
                self.assertEqual(al.main([path, "--start", "yesterday"]), 1)


if __name__ == "__main__":
    unittest.main()
