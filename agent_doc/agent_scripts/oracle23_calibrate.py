#!/usr/bin/env python3
"""Replay detector settings against per-operation samples from oracle23_monitor."""
import argparse
import csv
from collections import deque
import sys
from itertools import product
from pathlib import Path

CASES = ("fixed", "minor", "sudden", "repeated", "pulse")
SELECTED = (1000, 100, .30, 3)
BASELINE_GATES = (1000, 128, 5)


def load(directory, case):
    directory = directory / (case + "-on")
    with (directory / "phases.csv").open() as stream:
        phases = {int(row["phase"]): row for row in csv.DictReader(stream)}
    bounds = [(int(row["phase_begin_ops"]), int(row["operations"]),
               case == "sudden" and phase == 1 or case == "repeated" and phase > 0)
              for phase, row in phases.items()]
    totals = [(0,) * 12]
    counters = [(0, 0)]
    with (directory / "mount.log").open() as stream:
        for line in stream:
            if not line.startswith("allocation_agent_sample "):
                continue
            op, seconds, decisions, *sample = map(int, line.split()[1].split(","))
            if op != len(totals) or len(sample) != len(totals[0]):
                raise ValueError(f"invalid sample at operation {op}")
            totals.append(tuple(a + b for a, b in zip(totals[-1], sample)))
            counters.append((seconds, decisions))
    if len(totals) <= bounds[-1][1]:
        raise ValueError(f"incomplete trace in {directory}")
    return bounds, totals, counters


def features(sample):
    (writes, blocks, small, large, sequential, extend, interleaved,
     allocations, creates, deletes, lifetimes, lifetime_ops) = sample
    return tuple(a / b if b else 0 for a, b in (
        (blocks, writes), (lifetime_ops, lifetimes), (sequential, writes),
        (extend, writes), (interleaved, allocations), (deletes, creates + deletes),
        (small, writes), (large, writes)))


def detect(totals, reference, current, threshold, periods):
    windows = deque()
    reference_sum = [0] * len(totals[0])
    consecutive = 0
    for end in range(current, len(totals), current):
        sample = tuple(b - a for a, b in zip(totals[end - current], totals[end]))
        if len(windows) * current == reference:
            baseline = features(reference_sum)
            observed = features(sample)
            delta = [min(1, abs(a - b) / (max(a, 1) if i < 2 else 1))
                     for i, (a, b) in enumerate(zip(baseline, observed))]
            if sum(delta) / len(delta) >= threshold and sum(d >= .25 for d in delta) >= 2:
                consecutive += 1
                if consecutive < periods:
                    continue
                yield end
                windows.clear()
                reference_sum = [0] * len(sample)
            else:
                expired = windows.popleft()
                reference_sum = [a - b for a, b in zip(reference_sum, expired)]
            consecutive = 0
        windows.append(sample)
        reference_sum = [a + b for a, b in zip(reference_sum, sample)]


def requests(detections, counters, gates, busy):
    min_ops, min_allocations, cooldown = gates
    last_op = last_seconds = last_decisions = 0
    result = []
    for op in detections:
        seconds, decisions = counters[op]
        if (op - last_op >= min_ops and decisions - last_decisions >= min_allocations
                and seconds - last_seconds >= max(cooldown, busy if last_op else 0)):
            result.append(op)
            last_op, last_seconds, last_decisions = op, seconds, decisions
    return result


def evaluate(traces, settings, gates=BASELINE_GATES, busy=30):
    delays, missed, false, extra = [], 0, 0, 0
    calls = []
    for bounds, totals, counters in traces:
        detections = list(detect(totals, *settings))
        calls.append(len(requests(detections, counters, gates, busy)))
        for begin, end, expected in bounds:
            hits = [op for op in detections if begin < op <= end]
            if expected and hits:
                delays.append(hits[0] - begin)
                extra += len(hits) - 1
            elif expected:
                missed += 1
            else:
                false += len(hits)
    return (false, missed, extra, max(delays, default=0), *calls)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pilot", type=Path)
    parser.add_argument("holdout", type=Path)
    args = parser.parse_args()
    writer = csv.writer(sys.stdout)
    writer.writerow(("set", "reference", "current", "threshold", "periods",
                     "min_ops", "min_allocations", "cooldown", "busy",
                     "false", "missed", "extra", "worst_delay",
                     "fixed_calls", "minor_calls", "sudden_calls", "repeated_calls",
                     "pulse_calls"))
    for label, directory in (("pilot", args.pilot), ("holdout", args.holdout)):
        traces = [load(directory, case) for case in CASES]
        for settings in product((600, 1000, 2000), (50, 100, 200), (.10, .20, .30), (1, 2, 3)):
            if settings[0] % settings[1]:
                continue
            writer.writerow((label, *settings, *BASELINE_GATES, 30,
                             *evaluate(traces, settings)))
        for gates in product((500, 1000, 15000), (64, 128, 1024), (0, 5, 15)):
            for busy in (0, 30):
                writer.writerow((label, *SELECTED, *gates, busy,
                                 *evaluate(traces, SELECTED, gates, busy)))


if __name__ == "__main__":
    main()
