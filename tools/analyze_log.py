#!/usr/bin/env python3
"""Turn the dashboard's message log into the numbers for the 72-hour reliability section.

The Node-RED flow appends one JSON line per MQTT message to messages.jsonl:

    {"rx": "<arrival time, ISO>", "rx_ms": <arrival time, ms>, "topic": "...", "payload": ...}

plus its own marker lines (local/start, local/heartbeat, local/mqtt) that show when the
receiver itself was running and connected. This script reads that file and reports:

    uptime                  run length, device restarts and why, time the broker saw it offline
    expected vs. received   by sequence number and by time, with the lost sequence numbers
    every gap and its cause each stretch with no message for more than 1.5 periods, including
                            silence at the start and at the end of the window

Usage:
    python3 tools/analyze_log.py ~/plant-monitor-logs/messages.jsonl
    python3 tools/analyze_log.py messages.jsonl --start 2026-11-20T16:00 --end 2026-11-23T16:00

Times given without a zone are local time. Only the Python standard library is needed.

A reading is identified by (boot, seq). If the board's boot counter was erased between two runs
that are in the same file, give --start/--end so the runs are not mixed up.
"""

import argparse
import json
import math
import sys
from collections import Counter
from datetime import datetime

LATE_S = 60            # a reading that waited longer than this was sent from the offline queue
GAP_FACTOR = 1.5       # "gap" = no message for more than this many publish periods
RECEIVER_HOLE_S = 180  # the flow writes a heartbeat line every 60 s; 3 missed = receiver was down
DEFAULT_PERIOD_S = 900


# --------------------------------------------------------------------------------------------
# Reading the log
# --------------------------------------------------------------------------------------------

def parse_time(text):
    """ISO time -> milliseconds since 1970. A time without a zone is taken as local time."""
    dt = datetime.fromisoformat(text.strip().replace("Z", "+00:00"))
    if dt.tzinfo is None:
        dt = dt.astimezone()
    return int(dt.timestamp() * 1000)


def _is_number(value):
    """A real, finite number (json.loads also accepts NaN and Infinity, and True is an int)."""
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def _number(value, default=0):
    return value if _is_number(value) else default


def load_lines(lines):
    """Parse log lines. Returns (records, unreadable_count). Bad lines are counted, not fatal:
    the last line can be half-written if the laptop lost power."""
    records, bad = [], 0
    for line in lines:
        line = line.strip()
        if not line:
            continue
        try:
            rec = json.loads(line)
            rx_ms = rec["rx_ms"]
            topic = rec["topic"]
        except (ValueError, KeyError, TypeError):
            bad += 1
            continue
        if not _is_number(rx_ms) or not isinstance(topic, str):
            bad += 1
            continue
        records.append({"rx_ms": int(rx_ms), "topic": topic, "payload": rec.get("payload")})
    records.sort(key=lambda r: r["rx_ms"])
    return records, bad


# --------------------------------------------------------------------------------------------
# Analysis
# --------------------------------------------------------------------------------------------

def _overlap_s(spans, a, b):
    """Seconds of [a, b] covered by the (start, end) spans."""
    return sum((min(hb, b) - max(ha, a)) / 1000.0 for ha, hb in spans if ha < b and hb > a)


def analyze(records, start_ms=None, end_ms=None):
    """Work out the reliability numbers. Returns a plain dict (see format_report for the keys)."""
    if start_ms is not None:
        records = [r for r in records if r["rx_ms"] >= start_ms]
    if end_ms is not None:
        records = [r for r in records if r["rx_ms"] <= end_ms]

    telemetry, statuses, alerts, link_events = [], [], [], []
    receiver_starts, not_json, heartbeats = [], 0, 0
    for r in records:
        topic, p = r["topic"], r["payload"]
        if topic.endswith("/telemetry"):
            if not isinstance(p, dict) or not _is_number(p.get("seq")) or not _is_number(p.get("boot")):
                not_json += 1          # arrived, but not a message from our firmware
                continue
            late_s = max(0, _number(p.get("late_s")))
            ts = _number(p.get("ts"))
            period_s = _number(p.get("period_s"))
            telemetry.append({
                "rx_ms": r["rx_ms"],
                "boot": int(p["boot"]),
                "seq": int(p["seq"]),
                # When the reading was TAKEN: the device's clock if it had one, else arrival - delay.
                "taken_ms": int(ts * 1000) if ts > 0 else r["rx_ms"] - int(late_s * 1000),
                "late_s": late_s,
                "uptime_s": max(0, _number(p.get("uptime_s"))),
                "period_s": period_s if period_s > 0 else DEFAULT_PERIOD_S,
                "reset": p.get("reset") if isinstance(p.get("reset"), str) and p.get("reset") else "unknown",
                "conn": int(_number(p.get("conn"))),
                "dropped": int(_number(p.get("dropped"))),
            })
        elif topic.endswith("/status"):
            statuses.append((r["rx_ms"], str(p).strip()))
        elif topic.endswith("/alert"):
            if isinstance(p, dict) and p.get("type"):
                alerts.append((r["rx_ms"], str(p["type"]), bool(p.get("active"))))
        elif topic == "local/start":
            receiver_starts.append(r["rx_ms"])
        elif topic == "local/heartbeat":
            heartbeats += 1
        elif topic == "local/mqtt":
            if isinstance(p, dict) and p.get("state") in ("connected", "disconnected"):
                link_events.append((r["rx_ms"], p["state"]))

    report = {
        "lines": len(records), "not_json": not_json,
        "start_ms": None, "end_ms": None, "duration_s": 0.0,
        "telemetry_received": len(telemetry),
    }
    if not records:
        return report

    win_a = start_ms if start_ms is not None else records[0]["rx_ms"]
    win_b = end_ms if end_ms is not None else records[-1]["rx_ms"]
    report["start_ms"], report["end_ms"] = win_a, win_b
    duration_s = max(0.0, (win_b - win_a) / 1000.0)
    report["duration_s"] = duration_s

    # ---- unique messages: (boot, seq) identifies one reading; keep the first arrival
    unique, duplicates = {}, 0
    for t in telemetry:
        key = (t["boot"], t["seq"])
        if key in unique:
            duplicates += 1
        else:
            unique[key] = t
    msgs = sorted(unique.values(), key=lambda t: t["rx_ms"])
    report["unique"] = len(msgs)
    report["duplicates"] = duplicates
    report["late"] = sum(1 for t in msgs if t["late_s"] > LATE_S)

    # The usual period is the one that covers the most TIME, not the most messages: an hour of
    # FAST mode (10 s) is more messages than three days at 15 minutes.
    time_per_period = Counter()
    for t in msgs:
        time_per_period[t["period_s"]] += t["period_s"]
    period_s = time_per_period.most_common(1)[0][0] if time_per_period else DEFAULT_PERIOD_S
    report["period_s"] = period_s
    report["periods_seen"] = sorted(time_per_period)
    report["expected_by_time"] = int(duration_s // period_s) + 1 if msgs else 0

    # ---- boots: seq restarts at 1 on every boot, the boot counter tells them apart
    by_boot = {}
    boots = []                           # in order of first arrival
    for t in msgs:
        b = by_boot.get(t["boot"])
        if b is None:
            b = {"boot": t["boot"], "first_rx_ms": t["rx_ms"], "reset": t["reset"], "seqs": set(), "dropped": 0}
            by_boot[t["boot"]] = b
            boots.append(b)
        b["seqs"].add(t["seq"])
        b["dropped"] = max(b["dropped"], t["dropped"])    # the counter restarts on every boot

    expected_by_seq, lost_total, lost_detail = 0, 0, []
    for i, b in enumerate(boots):
        # The first boot in the window may have started before we were logging, so count from the
        # first seq we saw. Every later boot starts at 1: anything missing before its first
        # message was lost.
        first = min(b["seqs"]) if i == 0 else 1
        last = max(b["seqs"])
        missing = [s for s in range(first, last + 1) if s not in b["seqs"]]
        b["first_seq"], b["last_seq"], b["expected"], b["missing"] = first, last, last - first + 1, missing
        expected_by_seq += b["expected"]
        lost_total += len(missing)
        if missing:
            lost_detail.append((b["boot"], missing))
    report["boots"] = boots
    report["dropped_by_device"] = sum(b["dropped"] for b in boots)
    report["restarts"] = [{"rx_ms": b["first_rx_ms"], "boot": b["boot"], "reset": b["reset"]} for b in boots[1:]]
    # The boot counter also counts boots that never got a message through (a crash loop, say).
    seen = max(0, len(boots) - 1)
    by_counter = (max(by_boot) - boots[0]["boot"]) if boots else 0
    report["restarts_seen"] = seen
    report["restarts_total"] = max(seen, by_counter)
    report["expected_by_seq"] = expected_by_seq
    report["lost"] = lost_total
    report["lost_detail"] = lost_detail
    report["coverage_pct"] = 100.0 * len(msgs) / expected_by_seq if expected_by_seq else 0.0

    # ---- broker's view of the device: "offline" on the status topic is the Last Will
    offline_spans, offline_since = [], None
    for rx_ms, value in statuses:
        if value == "offline" and offline_since is None:
            offline_since = rx_ms
        elif value == "online" and offline_since is not None:
            offline_spans.append((offline_since, rx_ms))
            offline_since = None
    if offline_since is not None:
        offline_spans.append((offline_since, win_b))
    offline_s = sum((b - a) / 1000.0 for a, b in offline_spans)
    report["offline_spans"] = offline_spans
    report["offline_s"] = offline_s
    report["connected_pct"] = 100.0 * (1 - offline_s / duration_s) if duration_s > 0 else 0.0

    # ---- receiver's view. Two ways the receiver can miss messages the device did send:
    #  1. Node-RED or the laptop was not running: every line in the file is written by Node-RED,
    #     so a long silence between ANY two lines (heartbeats come every minute) shows that.
    #  2. Node-RED was running but its own link to the broker was down (local/mqtt lines).
    receiver_holes = []
    if heartbeats:                       # only meaningful if the flow writes heartbeats
        edges = [win_a] + [r["rx_ms"] for r in records] + [win_b]
        for a, b in zip(edges, edges[1:]):
            if (b - a) / 1000.0 > RECEIVER_HOLE_S:
                receiver_holes.append((a, b))
    link_holes, down_since = [], None
    for rx_ms, state in link_events:
        if state == "disconnected" and down_since is None:
            down_since = rx_ms
        elif state == "connected" and down_since is not None:
            link_holes.append((down_since, rx_ms))
            down_since = None
    if down_since is not None:
        link_holes.append((down_since, win_b))
    link_holes = [(a, b) for a, b in link_holes if (b - a) / 1000.0 >= 5]    # ignore start-up blips
    report["has_heartbeat"] = heartbeats > 0
    report["receiver_holes"] = receiver_holes
    report["link_holes"] = link_holes
    report["receiver_starts"] = receiver_starts
    deaf_spans = receiver_holes + link_holes        # times the receiver could not hear the device

    # ---- gaps: no message for more than 1.5 periods, and what explains each one.
    #      The stretch before the first message and after the last one count too.
    def explain(a, b, prev, nxt):
        gap_s = (b - a) / 1000.0
        evidence = []
        ref_period = (nxt or prev)["period_s"]
        deaf_s = _overlap_s(deaf_spans, a, b)
        saw_offline = any(a - 60000 <= rx <= b and v == "offline" for rx, v in statuses)
        lost_here, queued, unaccounted = 0, 0, 0

        if prev is not None and nxt is not None:
            rebooted = nxt["boot"] != prev["boot"]
            # Readings taken inside the gap that turned up afterwards from the device's queue.
            queued = sum(1 for t in msgs if t["late_s"] > LATE_S and a < t["taken_ms"] < b and t["rx_ms"] >= b)
            if rebooted:
                # Readings of the new boot that should have come before this one (it starts at seq 1).
                lost_here = sum(1 for s in by_boot[nxt["boot"]]["missing"] if s < nxt["seq"])
                # uptime_s says when the new boot started. Silence BEFORE that is not explained by
                # the restart itself: the device was off, or offline with readings queued in RAM
                # that the restart then wiped. Sequence numbers cannot show those readings.
                boot_start_ms = nxt["taken_ms"] - int(nxt["uptime_s"] * 1000)
                silent_before_s = max(0.0, (boot_start_ms - prev["taken_ms"]) / 1000.0)
                unaccounted = int(silent_before_s // prev["period_s"])
            else:
                have = by_boot[nxt["boot"]]["seqs"]
                lost_here = sum(1 for s in range(prev["seq"] + 1, nxt["seq"]) if s not in have)
                silent_before_s = 0.0
            reconnected = (not rebooted) and nxt["conn"] > prev["conn"]
        else:
            rebooted, reconnected, silent_before_s = False, False, 0.0
            # Start or end of the window: nothing on the other side to compare sequence numbers with.
            unaccounted = int(gap_s // ref_period)

        if saw_offline:
            evidence.append("broker published the Last Will (offline)")
        if reconnected:
            evidence.append("broker connections %d -> %d" % (prev["conn"], nxt["conn"]))
        if queued:
            evidence.append("%d reading(s) delivered late from the device queue" % queued)
        if lost_here:
            evidence.append("%d reading(s) never arrived" % lost_here)
        if unaccounted:
            evidence.append("about %d expected reading(s) are missing with no sequence number to show for them"
                            % unaccounted)
        if deaf_s:
            evidence.append("receiver not listening for %s" % _duration(deaf_s))

        by_receiver = deaf_s >= 0.5 * gap_s
        if by_receiver:
            cause = "Receiver (Node-RED / laptop) was not running or had no broker connection"
        elif prev is None:
            cause = "No message yet at the start of the window"
        elif nxt is None:
            cause = ("Device went offline and had not come back by the end of the window" if saw_offline
                     else "Device stopped sending and had not resumed by the end of the window")
        elif rebooted and silent_before_s > GAP_FACTOR * prev["period_s"]:
            cause = ("Device was silent for %s (off, or offline with readings queued in RAM), then restarted "
                     "(reset reason: %s)" % (_duration(silent_before_s), nxt["reset"]))
        elif rebooted:
            cause = "Device restarted (reset reason: %s)" % nxt["reset"]
        elif saw_offline or reconnected or queued:
            cause = "Device lost its Wi-Fi or broker connection"
        elif lost_here:
            cause = "Message(s) lost in transit (QoS 0), connection stayed up"
        else:
            cause = "Unknown (no reboot, no reconnect, nothing missing)"
        return {"start_ms": a, "end_ms": b, "duration_s": gap_s, "cause": cause, "evidence": evidence,
                "lost": lost_here, "queued": queued, "unaccounted": unaccounted, "by_receiver": by_receiver}

    gaps = []
    if msgs:
        first, last = msgs[0], msgs[-1]
        if (first["rx_ms"] - win_a) / 1000.0 > GAP_FACTOR * first["period_s"]:
            gaps.append(explain(win_a, first["rx_ms"], None, first))
        for prev, nxt in zip(msgs, msgs[1:]):
            if (nxt["rx_ms"] - prev["rx_ms"]) / 1000.0 > GAP_FACTOR * max(prev["period_s"], nxt["period_s"]):
                gaps.append(explain(prev["rx_ms"], nxt["rx_ms"], prev, nxt))
        if (win_b - last["rx_ms"]) / 1000.0 > GAP_FACTOR * last["period_s"]:
            gaps.append(explain(last["rx_ms"], win_b, last, None))
    report["gaps"] = gaps
    report["lost_while_receiver_deaf"] = sum(g["lost"] for g in gaps if g["by_receiver"])
    report["unaccounted"] = sum(g["unaccounted"] for g in gaps)
    report["coverage_by_time_pct"] = (min(100.0, 100.0 * len(msgs) / report["expected_by_time"])
                                      if report["expected_by_time"] else 0.0)

    raised = Counter(name for _, name, active in alerts if active)
    cleared = Counter(name for _, name, active in alerts if not active)
    report["alerts"] = {name: (raised[name], cleared[name]) for name in sorted(set(raised) | set(cleared))}
    return report


# --------------------------------------------------------------------------------------------
# Output
# --------------------------------------------------------------------------------------------

def _when(ms):
    return datetime.fromtimestamp(ms / 1000.0).strftime("%Y-%m-%d %H:%M:%S")


def _duration(seconds):
    seconds = int(round(seconds))
    if seconds < 60:
        return "%d s" % seconds
    if seconds < 3600:
        return "%d min %02d s" % (seconds // 60, seconds % 60)
    return "%d h %02d min" % (seconds // 3600, (seconds % 3600) // 60)


def _seq_ranges(seqs):
    """[3, 4, 5, 9] -> '3-5, 9'"""
    parts, i = [], 0
    while i < len(seqs):
        j = i
        while j + 1 < len(seqs) and seqs[j + 1] == seqs[j] + 1:
            j += 1
        parts.append(str(seqs[i]) if i == j else "%d-%d" % (seqs[i], seqs[j]))
        i = j + 1
    return ", ".join(parts)


def format_report(report, path="(log)"):
    out = []
    add = out.append
    add("Plant monitor reliability report")
    add("log: %s  (%d lines)" % (path, report["lines"]))
    if not report["lines"] or report["start_ms"] is None:
        add("The log has no messages in this window.")
        return "\n".join(out)
    add("window: %s  ->  %s   (%.1f h)" % (_when(report["start_ms"]), _when(report["end_ms"]),
                                           report["duration_s"] / 3600.0))
    if not report.get("unique"):
        add("No telemetry messages in this window.")
        return "\n".join(out)

    add("")
    add("UPTIME")
    hidden = report["restarts_total"] - report["restarts_seen"]
    add("  device restarts: %d%s" % (report["restarts_total"],
        "  (%d of them never got a message through; counted from the boot counter)" % hidden if hidden else ""))
    for r in report["restarts"]:
        add("    %s  boot %d  reset reason: %s" % (_when(r["rx_ms"]), r["boot"], r["reset"]))
    add("  broker saw the device offline: %d time(s), %s in total  (%.2f %% connected)"
        % (len(report["offline_spans"]), _duration(report["offline_s"]), report["connected_pct"]))
    for a, b in report["offline_spans"]:
        add("    %s  for %s" % (_when(a), _duration((b - a) / 1000.0)))
    if report["has_heartbeat"]:
        add("  receiver (Node-RED) starts: %d, receiver not running: %d time(s)"
            % (len(report["receiver_starts"]), len(report["receiver_holes"])))
        for a, b in report["receiver_holes"]:
            add("    %s  for %s" % (_when(a), _duration((b - a) / 1000.0)))
    else:
        add("  receiver heartbeat: not in this log, so receiver downtime cannot be told apart")
    if report["link_holes"]:
        add("  receiver lost its own broker connection: %d time(s)" % len(report["link_holes"]))
        for a, b in report["link_holes"]:
            add("    %s  for %s" % (_when(a), _duration((b - a) / 1000.0)))

    add("")
    add("MESSAGES EXPECTED VS. RECEIVED")
    add("  publish period: %d s%s" % (report["period_s"],
        "  (also seen: %s)" % ", ".join("%d s" % p for p in report["periods_seen"] if p != report["period_s"])
        if len(report["periods_seen"]) > 1 else ""))
    add("  expected by time (window / period):      %d" % report["expected_by_time"])
    add("  expected by sequence numbers:            %d" % report["expected_by_seq"])
    add("  received (unique):                       %d" % report["unique"])
    add("  duplicates:                              %d" % report["duplicates"])
    add("  never arrived (missing seq):             %d" % report["lost"])
    for boot, missing in report["lost_detail"]:
        add("    boot %d: seq %s" % (boot, _seq_ranges(missing)))
    if report["lost_while_receiver_deaf"]:
        add("    of these, sent while the receiver was not listening: %d" % report["lost_while_receiver_deaf"])
    add("  missing with no seq to show for them:    about %d  (see the gaps below)" % report["unaccounted"])
    add("  delivered late from the offline queue:   %d" % report["late"])
    add("  dropped by the device (queue was full):  %d" % report["dropped_by_device"])
    add("  coverage (received / expected by seq):   %.2f %%" % report["coverage_pct"])
    add("  coverage (received / expected by time):  %.2f %%" % report["coverage_by_time_pct"])
    if report["not_json"]:
        add("  messages that were not valid telemetry:  %d" % report["not_json"])
    add("  note: sequence numbers only show losses BETWEEN messages that arrived. Readings that were")
    add("        still in the device's RAM queue when it restarted, or expected while it was off or")
    add("        silent at the ends of the window, only show up in 'expected by time'.")

    add("")
    add("GAPS (no message for more than %.1f periods)" % GAP_FACTOR)
    if not report["gaps"]:
        add("  none")
    for g in report["gaps"]:
        add("  %s  %-12s %s" % (_when(g["start_ms"]), _duration(g["duration_s"]), g["cause"]))
        for e in g["evidence"]:
            add("      - %s" % e)

    if report["alerts"]:
        add("")
        add("ALERTS (raised / cleared)")
        for name, (up, down) in report["alerts"].items():
            add("  %-12s %d / %d" % (name, up, down))

    add("")
    add("TABLE FOR THE REPORT (Markdown)")
    add("| Start | Duration | Cause | Fix or lesson |")
    add("|---|---|---|---|")
    for g in report["gaps"]:
        details = "; ".join(g["evidence"])
        add("| %s | %s | %s%s | |" % (_when(g["start_ms"]), _duration(g["duration_s"]), g["cause"],
                                      ". Evidence: " + details if details else ""))
    if not report["gaps"]:
        add("| (no gaps) | | | |")
    return "\n".join(out)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Reliability numbers from the dashboard's messages.jsonl")
    parser.add_argument("log", help="path to messages.jsonl")
    parser.add_argument("--start", help="start of the 72-hour window, e.g. 2026-11-20T16:00 (local time)")
    parser.add_argument("--end", help="end of the window")
    parser.add_argument("--json", action="store_true", help="print the raw numbers as JSON instead of text")
    args = parser.parse_args(argv)

    try:
        with open(args.log, encoding="utf-8", errors="replace") as f:
            records, bad = load_lines(f)
    except OSError as err:
        print("Cannot read %s: %s" % (args.log, err), file=sys.stderr)
        return 1
    try:
        start_ms = parse_time(args.start) if args.start else None
        end_ms = parse_time(args.end) if args.end else None
    except ValueError as err:
        print("Bad --start/--end time: %s" % err, file=sys.stderr)
        return 1

    report = analyze(records, start_ms, end_ms)
    if args.json:
        for b in report.get("boots", []):
            b["seqs"] = sorted(b["seqs"])
        print(json.dumps(report, indent=2))
    else:
        print(format_report(report, args.log))
        if bad:
            print("\n%d unreadable line(s) were skipped." % bad)
    return 0


if __name__ == "__main__":
    sys.exit(main())
