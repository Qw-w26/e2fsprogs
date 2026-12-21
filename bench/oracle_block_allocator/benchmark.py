#!/usr/bin/env python3
"""Run paired FUSE/ext4 allocation experiments on reproducible traces."""

import argparse
from collections import Counter, defaultdict
from contextlib import ExitStack
import csv
import hashlib
from itertools import groupby
import json
import math
import os
from pathlib import Path
import random
import re
import shutil
import statistics
import subprocess
import time

from ortools.sat.python import cp_model

BLOCK = 4096
LAYOUT_FIELDS = ("file_blocks", "mapped_blocks", "dspan_blocks", "ideal_dspan_blocks",
                 "normalized_dspan", "physical_runs", "contiguous_ratio",
                 "logical_hole_blocks", "dispersion_blocks")


WORKLOADS = {
    "aging_allocation": ("span", ()),
    "mixed_lifetime": ("lifetime", (0, 1)),
    "dynamic_allocation": ("io", ()),
}
LAYOUT_MEDIANS = {
    "dspan_median": "dspan_blocks", "normalized_median": "normalized_dspan",
    "runs_median": "physical_runs", "extents_median": "leaf_extents",
    "contiguous_median": "contiguous_ratio", "holes_median": "logical_hole_blocks",
    "dispersion_median": "dispersion_blocks",
}
FIXTURES = ((1, 4, 2, 4, 1, 4, 3), (3, 1, 4, 2, 4, 1, 4),
            (2, 4, 1, 3, 1, 4, 4))


def peak_blocks(trace):
    live = {}
    peak = 0
    for op, file, *extent in trace:
        if op == "c":
            live[file] = set()
        elif op == "d":
            del live[file]
        elif op == "w":
            start, count = extent
            live[file].update(range(start, start + count))
            peak = max(peak, sum(map(len, live.values())))
    return peak


def address_map(build, device, file):
    blocksize, size, leaves, *blocks = map(int, run(
        binary(build, "extent_metrics"), "map", device, f"/f{file}").split())
    if blocksize != BLOCK or size != len(blocks) * BLOCK:
        raise RuntimeError(f"unexpected extent map for f{file}")
    return blocks, leaves


def stats(mount, backend):
    keys = ("decisions", "changed", "overhead_ns", "fallbacks",
            "detector_detections", "model_requests", "wasm_switches", "fuse_ops")
    if backend != "agent":
        return dict.fromkeys(keys, 0)
    values = []
    for name in ("stats", "fallbacks", "monitor"):
        values.extend(map(int, os.getxattr(mount, f"user.e2fs_agent.{name}").split(b",")))
    return dict(zip(keys, values, strict=True))


class AgentStartupError(RuntimeError):
    pass


class InfeasiblePlan(RuntimeError):
    pass


def run(*args, **kwargs):
    return subprocess.check_output(args, text=True, **kwargs)


def binary(build, name):
    return build / ("oracle2-" + name)


def write_csv(path, rows):
    if rows:
        pending = path.with_suffix(".tmp")
        with pending.open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
            writer.writeheader()
            writer.writerows(rows)
        pending.replace(path)


def fixture(build, image, peak, layout, runs=None, gap=None):
    with image.open("wb") as stream:
        stream.truncate(4 * 1024 * 1024)
    run(build / "misc/mke2fs", "-q", "-F", "-t", "ext4", "-b", str(BLOCK),
        "-o", "Linux", "-m", "0", "-O", "^has_journal,^resize_inode", image)
    metrics = binary(build, "extent_metrics")
    free = run(metrics, "free", image).split()
    debugfs = build / "debugfs/debugfs"
    reserve = len(free)
    commands = ["set_super_value r_blocks_count 1", "write /dev/null /reserve", f"fallocate /reserve 0 {reserve - 1}",
                f"set_inode_field /reserve size {reserve * BLOCK}"]
    run(debugfs, "-w", "-f", "-", image, input="\n".join(commands) + "\n",
        stderr=subprocess.STDOUT)
    mapping = list(map(int, run(metrics, "map", image, "/reserve").split()))[3:]
    if len(mapping) != reserve or 0 in mapping or run(metrics, "free", image).strip():
        raise RuntimeError("could not allocate the fixture reservation")
    # Split the available blocks into runs separated by allocated guard blocks.
    target = peak + 8
    widths = runs or {0: [target], 1: [7, 5, 9], 2: [2, 3, 2, 4]}[layout]
    commands = []
    expected = []
    position = 96
    while target:
        width = min(target, widths[len(commands) % len(widths)])
        commands.append(f"punch /reserve {position} {position + width - 1}")
        expected.extend(mapping[position:position + width])
        target -= width
        position += width + (gap if gap is not None else 13 + layout * 7)
    run(debugfs, "-w", "-f", "-", image, input="\n".join(commands) + "\n",
        stderr=subprocess.STDOUT)
    actual = list(map(int, run(metrics, "free", image).split()))
    # Punching can allocate a metadata block for the reservation's extent tree.
    if len(actual) < peak or not set(actual).issubset(expected):
        raise RuntimeError("fixture free bitmap differs from the design")
    if runs is None and layout == 0 and (len(actual) != len(expected) or
                        actual[-1] - actual[0] + 1 != len(actual)):
        raise RuntimeError("contiguous fixture is fragmented")
    run(build / "e2fsck/e2fsck", "-fn", image, stderr=subprocess.STDOUT)
    return actual


def optimize(trace, free, costs, limit, priority="io", long_lived=()):
    model = cp_model.CpModel()
    locations = {}
    active = defaultdict(dict)
    breaks = {}
    charges = Counter()
    spans = []
    primary_spans = []
    domain = cp_model.Domain.from_values(free)
    # Every block retains its address through overwrites until its file is deleted.
    for op, file, *extent in trace:
        if op == "d":
            del active[file]
        elif op in ("r", "w"):
            start, length = extent
            for block in range(start, start + length):
                key = file, block
                if op == "w" and key not in locations:
                    locations[key] = model.new_int_var_from_domain(domain, f"f{file}_{block}")
                    active[file][block] = locations[key]
            if op == "w":
                model.add_all_different([x for blocks in active.values() for x in blocks.values()])
            for block in range(start, start + length - 1):
                key = file, block
                if key not in breaks:
                    left = locations[key]
                    right = locations[file, block + 1]
                    split = model.new_bool_var(f"split_{file}_{block}")
                    model.add(right != left + 1).only_enforce_if(split)
                    model.add(right == left + 1).only_enforce_if(~split)
                    breaks[key] = split
                charges[key] += costs[op]
        elif op == "map":
            blocks = list(active[file].values())
            low = model.new_int_var(free[0], free[-1], f"first_{file}")
            high = model.new_int_var(free[0], free[-1], f"last_{file}")
            span = model.new_int_var(len(blocks), free[-1] - free[0] + 1, f"span_{file}")
            model.add_min_equality(low, blocks)
            model.add_max_equality(high, blocks)
            model.add(span == high - low + 1)
            spans.append(span)
            if priority == "span" or (priority == "lifetime" and file in long_lived):
                primary_spans.append(span)

    # Request latency is primary, and total per-file span breaks ties.
    weight = len(spans) * (free[-1] - free[0] + 1) + 1
    cost = sum(charges[key] * var for key, var in breaks.items())
    if priority == "io":
        model.minimize(weight * cost + sum(spans))
    else:
        upper_io = sum(charges.values())
        model.minimize((1 + upper_io) * sum(primary_spans) + cost)
    solver = cp_model.CpSolver()
    solver.parameters.max_time_in_seconds = limit
    solver.parameters.num_search_workers = 8
    status = solver.solve(model)
    report = {"status": solver.status_name(status), "seconds": solver.wall_time,
              "objective": None, "lower_bound": solver.best_objective_bound}
    if status not in (cp_model.OPTIMAL, cp_model.FEASIBLE):
        return report, {}
    report["objective"] = solver.objective_value
    return report, {key: solver.value(var) for key, var in locations.items()}


def estimate(trace, maps, costs, rates):
    requests = Counter()
    nbytes = Counter()
    for op, file, *extent in trace:
        if op in ("r", "w"):
            start, length = extent
            blocks = maps[file][start:start + length]
            if len(blocks) != length or not all(blocks):
                raise RuntimeError("trace refers to unmapped data")
            requests[op] += 1 + sum(right != left + 1
                                    for left, right in zip(blocks, blocks[1:]))
            nbytes[op] += length * BLOCK
    ns = sum(requests[op] * costs[op] + nbytes[op] / rates[op] for op in nbytes)
    return {"modeled_requests": sum(requests.values()), "modeled_ms": ns / 1e6,
            "modeled_mib_s": sum(nbytes.values()) * 1e9 / (ns * 1024**2)}


def calibrate(out):
    path = out / "calibration.bin"
    costs, rates = {}, {}
    for op, name in (("w", "write"), ("r", "read")):
        result = json.loads(run("/usr/bin/fio", "--name=oracle2", f"--filename={path}",
                                "--size=32M", "--direct=1", "--ioengine=psync", "--iodepth=1",
                                f"--rw={name}", "--bs=256k", "--output-format=json"))
        large = result["jobs"][0][name]
        result = json.loads(run("/usr/bin/fio", "--name=oracle2", f"--filename={path}",
                                "--size=32M", "--direct=1", "--ioengine=psync", "--iodepth=1",
                                f"--rw=rand{name}", "--bs=4k", "--output-format=json"))
        small = result["jobs"][0][name]
        with (out / f"calibration-{name}.json").open("w") as stream:
            json.dump({"sequential": large, "random": small}, stream, indent=2)
        rates[op] = large["bw_bytes"] / 1e9
        costs[op] = max(1, round(small["lat_ns"]["mean"] - BLOCK / rates[op]))
    path.unlink()
    return costs, rates


def loop_counts(device):
    values = list(map(int, (Path("/sys/class/block") / Path(device).name / "stat").read_text().split()))
    return values[0], values[4], values[15] if len(values) >= 17 else 0


def layout_rows(build, maps, counts, case, backend):
    for file, blocks in sorted(maps.items()):
        values = run(binary(build, "extent_metrics"), "measure",
                     input="\n".join(map(str, blocks)) + "\n").strip().split(",")
        yield {"case": case, "backend": backend, "file": file,
               **dict(zip(LAYOUT_FIELDS, values)), "leaf_extents": counts.get(file, "")}


def summarize_trial(build, trace, snapshots, case, backend, costs, rates, long_lived):
    files, final, by_phase = [], {}, defaultdict(list)
    checkpoints = [i for i, (op, *_) in enumerate(trace)
                   if op == "map" and (i == 0 or trace[i - 1][0] != "map")]
    counts = [sum(1 for _ in group) for op, group in groupby(trace, key=lambda row: row[0])
              if op == "map"]
    groups = [index for index, count in zip(checkpoints, counts) for _ in range(count)]
    for checkpoint, (phase, file, blocks, leaves) in zip(groups, snapshots, strict=True):
        by_phase[checkpoint].extend((block, file) for block in blocks if block)
        final[file] = blocks
        row, = layout_rows(build, {file: blocks}, {file: leaves}, case, backend)
        files.append(dict(phase=phase, checkpoint=checkpoint, **row))
    locality = []
    for blocks in by_phase.values():
        blocks.sort()
        locality.extend(right - left - 1 for (left, a), (right, b)
                        in zip(blocks, blocks[1:]) if a != b)
    metrics = {metric: statistics.median(float(row[field]) for row in files)
               for metric, field in LAYOUT_MEDIANS.items()}
    metrics.update(max_normalized=max(float(row["normalized_dspan"]) for row in files),
                   cross_file_gap_median=statistics.median(locality) if locality else 0,
                   total_dspan=sum(int(row["dspan_blocks"]) for row in files),
                   long_lived_dspan=sum(int(row["dspan_blocks"]) for row in files
                                       if row["file"] in long_lived))
    return files, {**metrics, **estimate(trace, final, costs, rates)}



DEFAULTS = dict(files=6, waves=8, phases=3, max_blocks=12, chunk=4,
                lifetime="mixed", size="mixed", allocation="sequential",
                access="sequential", change="fixed", occupancy=.65,
                free_runs=[8, 16, 32], checkpoint=4, batch=1, image_mib=16)
SCENARIOS = {
    "churn": dict(lifetime="short", size="small", access="random", chunk=1),
    "stream": dict(lifetime="long", size="large", access="stream", occupancy=.50),
    "overwrite": dict(lifetime="multimodal", size="fixed", access="overwrite"),
    "switch": dict(lifetime="changing", size="mixed", change="single",
                   files=8, waves=100, phases=2, checkpoint=25, chunk=32,
                   max_blocks=32, free_runs=[4, 24, 48], occupancy=.87, image_mib=64),
    "repeated": dict(change="multiple", allocation="random", access="mixed"),
    "periodic": dict(change="periodic", allocation="random", access="mixed"),
    "random": dict(change="random", lifetime="multimodal", access="random"),
    "drift": dict(change="drift", lifetime="changing", size="tail"),
    "pressure": dict(change="staged", lifetime="multimodal", size="tail",
                     allocation="random", access="mixed", files=24, max_blocks=32,
                     waves=12, occupancy=.91, batch=4, image_mib=64),
}
TIERS = {
    "quick": (("aging_allocation", "mixed_lifetime", "dynamic_allocation", "churn"),
              [11]),
    "core": (tuple(WORKLOADS) + ("churn", "stream", "overwrite", "switch", "repeated"),
             [11, 23, 47]),
    "stress": (("periodic", "random", "drift", "pressure"), [109, 157, 211]),
}
ACCESS = ("sequential", "random", "stream", "overwrite", "mixed")


def intensity(mode, phase, phases, rng):
    schedules = {
        "fixed": (0,),
        "single": (0, 1),
        "multiple": (0, 1, .25),
        "periodic": (0, 1),
        "staged": (0, .8, .4, 1),
    }
    if mode == "single":
        return int(phase > 0)
    if mode == "drift":
        return phase / max(1, phases - 1)
    if mode == "random":
        return rng.random()
    values = schedules[mode]
    return values[phase % len(values)]


def workload(options, seed):
    rng = random.Random(seed)
    schedule = random.Random(seed ^ 0x31F0)
    trace, info, live = [], {}, {}
    previous = 0
    phases = []
    for phase in range(options["phases"]):
        level = intensity(options["change"], phase, options["phases"], schedule)
        phases.append(dict(phase=phase, intensity=level, change=level != previous,
                           trace_index=len(trace)))
        previous = level
        trace.append(("p", phase))
        for wave in range(options["waves"]):
            tick = phase * options["waves"] + wave
            for file, expiry in list(live.items()):
                if expiry <= tick:
                    trace.append(("d", file))
                    del live[file]
            writes = []
            new_files = []
            for _ in range(options["files"]):
                maximum = options["max_blocks"]
                sizes = dict(small=min(2, maximum), large=maximum,
                             fixed=max(1, maximum // 2),
                             mixed=maximum if rng.random() < .5 else 1,
                             tail=min(maximum, int(rng.paretovariate(1.25))))
                size = sizes[options["size"]]
                if options["change"] != "fixed":
                    size = max(1, round(size * (.2 + .8 * level)))
                    if options["change"] == "single":
                        size = 1 if level else maximum
                lifetimes = dict(short=1, long=7, mixed=rng.choice((1, 5)),
                                 multimodal=rng.choice((1, 2, 6, 10)),
                                 changing=1 + round(5 * level))
                lifetime = lifetimes[options["lifetime"]]
                file = len(info)
                info[file] = dict(blocks=size, lifetime_waves=lifetime)
                live[file] = tick + lifetime
                new_files.append(file)
                trace.append(("c", file))
                chunk = options["chunk"]
                parts = [(block, min(chunk, size - block))
                         for block in range(0, size, chunk)]
                if options["allocation"] == "random":
                    rng.shuffle(parts)
                writes.append([("w", file, *part) for part in parts])
            # Preserve each file's write order even when other files allocate concurrently.
            width = options["batch"]
            for start in range(0, len(writes), width):
                slots = writes[start:start + width]
                for i in range(max(map(len, slots))):
                    batch = [slot[i] for slot in slots if i < len(slot)]
                    if len(batch) > 1:
                        trace.append(("b", len(batch)))
                    trace.extend(batch)
            access = options["access"]
            for file in new_files:
                size = info[file]["blocks"]
                if access in ("overwrite", "mixed"):
                    trace.append(("w", file, rng.randrange(size), 1))
                if access == "random" or access == "mixed":
                    order = rng.sample(range(size), min(4, size))
                    trace.extend(("r", file, block, 1) for block in order)
                if access in ("sequential", "mixed"):
                    trace.append(("r", file, 0, size))
            if (wave + 1) % options["checkpoint"] == 0 or wave + 1 == options["waves"]:
                trace.append(("s", new_files[-1]))
                trace.extend(("map", file) for file in live)
    return trace, info, phases


def create_fixture(build, image, options, peak):
    total = options["image_mib"] * 1024**2 // BLOCK
    image.touch()
    with image.open("r+b") as stream:
        stream.truncate(total * BLOCK)
    run(build / "misc/mke2fs", "-q", "-F", "-t", "ext4", "-b", str(BLOCK),
        "-o", "Linux", "-m", "0", "-O", "^has_journal,^resize_inode", image)
    debugfs = build / "debugfs/debugfs"
    metrics = binary(build, "extent_metrics")
    initial = list(map(int, run(metrics, "free", image).split()))
    target = round(total * (1 - options["occupancy"]))
    if target <= peak + 8 or target > len(initial):
        raise ValueError(f"fixture has {target} free blocks for peak {peak} "
                         f"(usable capacity {len(initial)})")
    widths = options["free_runs"]
    reserved = len(initial) - max(widths)
    commands = ["set_super_value r_blocks_count 1", "write /dev/null /reserve",
                f"fallocate /reserve 0 {reserved - 1}",
                f"set_inode_field /reserve size {reserved * BLOCK}"]
    run(debugfs, "-w", "-f", "-", image, input="\n".join(commands) + "\n",
        stderr=subprocess.STDOUT)
    reserve_map = list(map(int, run(metrics, "map", image, "/reserve").split()))[3:]
    if len(reserve_map) != reserved or not all(reserve_map):
        raise RuntimeError("fixture reserve allocation incomplete")
    free = list(map(int, run(metrics, "free", image).split()))
    remaining = target - len(free)
    commands = []
    position = 0
    while remaining > 0:
        width = min(remaining, widths[len(commands) % len(widths)])
        commands.append(f"punch /reserve {position} {position + width - 1}")
        position += width + max(1, (reserved - remaining) // max(1, target))
        remaining -= width
    if position > reserved:
        raise ValueError("free-run widths do not fit requested occupancy")
    run(debugfs, "-w", "-f", "-", image, input="\n".join(commands) + "\n",
        stderr=subprocess.STDOUT)
    free = list(map(int, run(metrics, "free", image).split()))
    if len(free) <= peak + 8:
        raise RuntimeError("fixture has insufficient space after metadata allocation")
    run(build / "e2fsck/e2fsck", "-fn", image, stderr=subprocess.STDOUT)
    return free


def free_extents(free):
    return [(run[0], len(run)) for _, group in groupby(
        enumerate(sorted(free)), lambda item: item[1] - item[0])
            for run in [[block for _, block in group]]]


def offline_plan(trace, free, reserve, direction):
    """Pack complete files with their known final size and recycle on delete."""
    sizes = defaultdict(int)
    for op, file, *args in trace:
        if op == "w":
            sizes[file] = max(sizes[file], sum(args))
    placement = {}
    live = {}
    # Protect a few free blocks for filesystem metadata.
    available = set(free[reserve:])
    for op, file, *_ in trace:
        if op == "d":
            available.update(live.pop(file))
        if op != "w" or file in live:
            continue
        remaining = sizes[file]
        blocks = []
        runs = free_extents(available)
        if direction == "best":
            runs.sort(key=lambda pair: (pair[1] < remaining,
                                        pair[1] if pair[1] >= remaining else -pair[1]))
        elif direction == "largest":
            runs.sort(key=lambda pair: -pair[1])
        for start, length in runs:
            take = min(remaining, length)
            blocks.extend(range(start, start + take))
            remaining -= take
            if not remaining:
                break
        if remaining:
            raise ValueError("offline placement exhausted free blocks")
        available.difference_update(blocks)
        placement.update(((file, block), address) for block, address in enumerate(blocks))
        live[file] = blocks
    return placement


def operation_features(events, maps):
    for event in events:
        op = event["op"]
        if op not in ("r", "w", "s"):
            continue
        count = int(event["blocks"])
        splits = 0
        if count:
            first = int(event["start"])
            blocks = maps[int(event["file"])][first:first + count]
            if len(blocks) != count or not all(blocks):
                raise RuntimeError("cost calculation needs a complete allocation map")
            splits = sum(right != left + 1 for left, right in zip(blocks, blocks[1:]))
        yield event, (1, count, splits)


def fit_model(samples):
    """Fit nonnegative fixed, per-block and extra-run terms by operation."""
    result = {}
    for op, observations in samples.items():
        by_shape = defaultdict(list)
        for features, latency in observations:
            by_shape[features].append(latency)
        rows = [(x, statistics.median(values), len(values))
                for x, values in by_shape.items()]
        weights = [0.] * 3
        for _ in range(100):
            for column in range(len(weights)):
                denominator = sum(n * x[column] ** 2 for x, _, n in rows)
                if denominator:
                    residual = sum(n * x[column] *
                                   (y - sum(w * v for i, (w, v) in
                                            enumerate(zip(weights, x)) if i != column))
                                   for x, y, n in rows)
                    weights[column] = max(0, residual / denominator)
        result[op] = weights
    return result


def measure_phases(target, snapshots, costs, rates, model):
    with (target / "events.csv").open() as stream:
        events = list(csv.DictReader(stream))
    with (target / "batches.csv").open() as stream:
        batches = list(csv.DictReader(stream))
    maps = {}
    for _, file, blocks, _ in snapshots:
        maps[file] = blocks
    # Transient files may only appear between checkpoints. The replay captures a
    # last map for every file, including the ones about to be deleted.
    samples = defaultdict(list)
    phases = defaultdict(Counter)
    predictions = defaultdict(float)
    fio_predictions = defaultdict(float)
    for row, features in operation_features(events, maps):
        op, phase, batch = row["op"], int(row["phase"]), int(row["batch"])
        latency = int(row["latency_ns"])
        samples[op].append((features, latency))
        fixed, count, splits = features
        if op in costs:
            legacy = (fixed + splits) * costs[op] + count * BLOCK / rates[op]
        else:
            legacy = 0
        expected = sum(w * x for w, x in zip(model[op], features)) if op in model else legacy
        predictions[batch] = max(expected, predictions[batch])
        fio_predictions[batch] = max(legacy, fio_predictions[batch])
        phases[phase]["bytes"] += int(row["bytes"])
    for row in batches:
        phase, elapsed = int(row["phase"]), int(row["latency_ns"])
        op = row["op"]
        phases[phase]["predicted_ns"] += predictions[int(row["batch"])]
        phases[phase]["fio_predicted_ns"] += fio_predictions[int(row["batch"])]
        phases[phase][f"{op}_ns"] += elapsed
        if op in "rws":
            phases[phase]["actual_ns"] += elapsed
        for field in ("reads", "writes", "flushes"):
            phases[phase][field] += int(row[field])
    result = []
    for phase, data in sorted(phases.items()):
        actual = data["actual_ns"]
        predicted = data["predicted_ns"]
        result.append(dict(phase=phase, bytes=data["bytes"], actual_ns=actual,
                           predicted_ns=predicted, abs_error_ns=abs(predicted - actual),
                           fio_predicted_ns=data["fio_predicted_ns"],
                           relative_error=abs(predicted - actual) / actual if actual else "",
                           sync_ns=data["s_ns"], snapshot_sync_ns=data["m_ns"],
                           create_ns=data["c_ns"],
                           delete_ns=data["d_ns"], write_ns=data["w_ns"],
                           reads=data["reads"], writes=data["writes"],
                           flushes=data["flushes"]))
    return result, samples


def trial_trace(trace):
    """Capture maps for transient files that disappear between checkpoints."""
    result = []
    missing = set()
    for operation in trace:
        op, file, *_ = operation
        if op == "w":
            missing.add(file)
        elif op == "map":
            missing.discard(file)
        elif op == "d" and file in missing:
            result.append(("map", file))
            missing.remove(file)
        result.append(operation)
    result.extend(("map", file) for file in sorted(missing))
    # The extent reader opens the loop device independently of the daemon.
    # Flush buffered metadata before each group of on-disk snapshots.
    flushed = []
    for operation in result:
        if (operation[0] == "map" and
                (not flushed or flushed[-1][0] not in ("s", "map"))):
            flushed.append(("m", operation[1]))
        flushed.append(operation)
    return flushed


def logged_decisions(target):
    kinds = {"allocation_agent_detection": "detector",
             "allocation_agent_generation": "generation",
             "allocation_agent_shadow": "decision"}
    for line in (target / "mount.log").read_text().splitlines():
        tag, _, fields = line.partition(" ")
        if tag in kinds:
            values = dict(re.findall(r"(\w+)=([^ ]+)", fields))
            yield dict(kind=kinds[tag], **values)
        elif tag == "allocation_agent_json":
            yield json.loads(fields)


def verify_plan(snapshots, placement):
    for _, file, blocks, _ in snapshots:
        if any(block and block != placement[file, logical]
               for logical, block in enumerate(blocks)):
            raise RuntimeError(f"Oracle placement differs from replay for f{file}")


def decision_feedback(folder):
    """Pair post-decision operations with the same operations in an ablation."""
    decisions = folder / "on/decisions.jsonl"
    reference = folder / "continuity"
    if not reference.exists():
        reference = folder / "native"
    if not decisions.exists() or not reference.exists():
        return []
    with (folder / "on/events.csv").open() as stream:
        active = list(csv.DictReader(stream))
    with (reference / "batches.csv").open() as stream:
        baseline = {row["batch"]: int(row["latency_ns"])
                    for row in csv.DictReader(stream)}
    with (folder / "on/batches.csv").open() as stream:
        adapted = {row["batch"]: int(row["latency_ns"])
                   for row in csv.DictReader(stream)}
    timings = folder / "on/map-timing.csv"
    if timings.exists():
        with timings.open() as stream:
            maps_at = [int(row["time_ns"]) for row in csv.DictReader(stream)]
        reference_maps = json.loads((reference / "maps.json").read_text())
        adapted_maps = json.loads((folder / "on/maps.json").read_text())
    else:
        maps_at, reference_maps, adapted_maps = [], [], []
    history = [json.loads(line) for line in decisions.read_text().splitlines()]
    rows = []
    for decision in history:
        if decision["kind"] != "native_decision":
            continue
        stamp = decision["time_ns"]
        end = min((event["time_ns"] for event in history
                   if event["kind"] == "native_detection" and event["time_ns"] > stamp),
                  default=float("inf"))
        batches = {row["batch"] for row in active if row["op"] in "rws" and
                   stamp < int(row["start_ns"]) < end}
        before = sum(baseline[batch] for batch in batches)
        after = sum(adapted[batch] for batch in batches)
        spans = []
        for time_ns, left, right in zip(maps_at, reference_maps, adapted_maps, strict=True):
            if stamp < time_ns < end:
                spans.append(tuple(max(blocks) - min(block for block in blocks if block) + 1
                                   for blocks in (left[2], right[2]) if any(blocks)))
        complete = [pair for pair in spans if len(pair) == 2]
        rows.append(dict(id=decision["id"], reference=reference.name,
                         accepted=decision["accepted"],
                         batches=len(batches), native_ns=before, adaptive_ns=after,
                         savings_ns=before - after, snapshots=len(complete),
                         dspan_delta=statistics.median(r - l for l, r in complete)
                         if complete else ""))
    return rows


def process_usage(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
    scale = 1e9 / os.sysconf("SC_CLK_TCK")
    return dict(daemon_cpu_ns=round((int(fields[11]) + int(fields[12])) * scale),
                daemon_rss_bytes=int(fields[21]) * os.sysconf("SC_PAGE_SIZE"))


def replay(build, target, image, trace, settings, backend, plan, prompt, extra_env,
           fuse_timing):
    env = {k: v for k, v in os.environ.items() if k not in
           ("E2FS_AGENT_CONFIG", "E2FS_AGENT_PROMPT", "FUSE4FS_LOGFILE",
            "E2FS_ORACLE_PLACEMENT")}
    env.update(extra_env)
    daemon_bin = build / "fuse4fs/fuse4fs"
    if backend == "agent":
        env["E2FS_AGENT_CONFIG"] = str(settings)
        if prompt:
            env["E2FS_AGENT_PROMPT"] = str(prompt)
    elif backend == "oracle":
        daemon_bin = build / "fuse4fs/fuse4fs-oracle"
        env["E2FS_ORACLE_PLACEMENT"] = str(plan)
    mount = target / "mnt"
    mount.mkdir()
    logfile = target / "mount.log"
    timing_log = target / "fuse-timing.log"
    device = run("losetup", "--find", "--show", "--direct-io=on", image).strip()
    daemon = None
    events, phases, snapshots, batches, map_times = [], [], [], [], []
    policy_hash = ""
    usage = {}
    try:
        with ExitStack() as logs:
            stream = logs.enter_context(logfile.open("w"))
            options = ["-o", "timing"] if fuse_timing else []
            output = logs.enter_context(timing_log.open("w")) if fuse_timing else stream
            daemon = subprocess.Popen([daemon_bin, "-f", *options, device, mount],
                                      stdout=output, stderr=stream, env=env)
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            if daemon.poll() is not None:
                raise RuntimeError(f"mount failed, see {logfile}")
            log = logfile.read_text()
            if fuse_timing:
                log += timing_log.read_text()
            if backend == "agent" and "policy unavailable" in log:
                raise AgentStartupError(f"Agent startup failed, see {logfile}")
            if os.path.ismount(mount) and (backend != "agent" or
                                          "policy loaded" in log):
                # An actual request waits for the daemon to finish FUSE init.
                mount.stat()
                break
            time.sleep(.05)
        else:
            raise RuntimeError(f"mount timed out, see {logfile}")
        if backend == "agent":
            source = Path("agent_workspace/policy.c").read_bytes()
            (target / "policy.c").write_bytes(source)
            policy_hash = hashlib.sha256(source).hexdigest()
        with ExitStack() as stack:
            workers = [stack.enter_context(subprocess.Popen(
                [binary(build, "workload_trace"), mount, "--timestamps"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
                for _ in range(max((item[1] for item in trace if item[0] == "b"),
                                   default=1))]
            try:
                phase = 0
                last_stats = stats(mount, backend)
                pending = iter(trace)
                for item in pending:
                    op, file, *_ = item
                    if op == "p":
                        now = stats(mount, backend)
                        if phases or events:
                            phases.append(dict(phase=phase, **{
                                key: now[key] - last_stats[key] for key in now}))
                        phase, last_stats = file, now
                        continue
                    if op == "map":
                        blocks, leaves = address_map(build, device, file)
                        snapshots.append((phase, file, blocks, leaves))
                        if extra_env.get("E2FS_BENCH_AGENT_TRACE"):
                            map_times.append(dict(time_ns=time.monotonic_ns()))
                        continue

                    operations = [next(pending) for _ in range(file)] if op == "b" else [item]
                    before = loop_counts(device)
                    for worker, operation in zip(workers, operations):
                        worker.stdin.write(" ".join(map(str, operation)) + "\n")
                        worker.stdin.flush()
                    group = []
                    for worker, operation in zip(workers, operations):
                        fields = worker.stdout.readline().strip().split(",")
                        if len(fields) != 7:
                            raise RuntimeError(f"replay failed on {operation}, see {logfile}")
                        keys = ("file", "start", "blocks", "bytes", "latency_ns", "start_ns")
                        group.append(dict(phase=phase, batch=len(batches), op=fields[0],
                                          **dict(zip(keys, map(int, fields[1:])))))
                    events.extend(group)
                    after = loop_counts(device)
                    elapsed = (max(e["start_ns"] + e["latency_ns"] for e in group) -
                               min(e["start_ns"] for e in group))
                    batches.append(dict(phase=phase, batch=len(batches), op=group[0]["op"],
                                        latency_ns=elapsed, workers=len(group),
                                        **dict(zip(("reads", "writes", "flushes"),
                                                   (b - a for a, b in zip(before, after))))))
                totals = stats(mount, backend)
                if extra_env.get("E2FS_BENCH_AGENT_TRACE"):
                    usage = process_usage(daemon.pid)
                phases.append(dict(phase=phase, **{
                    key: totals[key] - last_stats[key] for key in totals}))
            finally:
                for worker in workers:
                    worker.stdin.close()
                for worker in workers:
                    if worker.wait(timeout=5):
                        raise RuntimeError(f"replay worker failed, see {logfile}")
    finally:
        try:
            if os.path.ismount(mount):
                run("fusermount3", "-u", mount)
            if daemon:
                try:
                    daemon.wait(timeout=180 if backend == "agent" else 10)
                except subprocess.TimeoutExpired:
                    daemon.kill()
                    daemon.wait()
                if daemon.returncode:
                    raise RuntimeError(f"fuse4fs exited {daemon.returncode}, see {logfile}")
        finally:
            run("losetup", "-d", device)
    (target / "fsck.log").write_text(run(build / "e2fsck/e2fsck", "-fn", image,
                                         stderr=subprocess.STDOUT))
    write_csv(target / "events.csv", events)
    write_csv(target / "batches.csv", batches)
    write_csv(target / "map-timing.csv", map_times)
    (target / "maps.json").write_text(json.dumps(snapshots))
    write_csv(target / "phases.csv", phases)
    latencies = sorted(row["latency_ns"] for row in events if row["op"] in "rw")
    active_ns = sum(batch["latency_ns"] for batch in batches if batch["op"] in "rws")
    counts = {key: sum(batch[key] for batch in batches) for key in ("reads", "writes", "flushes")}
    return snapshots, phases, dict(
        **totals, **counts, device_requests=sum(counts.values()),
        data_calls=len(latencies), actual_ms=active_ns / 1e6,
        median_ms=statistics.median(latencies) / 1e6,
        p99_ms=latencies[math.ceil(.99 * len(latencies)) - 1] / 1e6,
        actual_mib_s=sum(row["bytes"] for row in events) * 1e9 / (1024**2 * active_ns),
        policy_sha256=policy_hash, **usage)


def run_trial(build, target, original, trace, config, prompt, backend,
              placement, debug, costs, rates, model, binaries, fuse_timing=False):
    target.mkdir()
    image = target / "trial.img"
    shutil.copyfile(original, image)
    plan = None
    if placement:
        plan = target / "placement.txt"
        plan.write_text("".join(f"{f} {b} {p}\n" for (f, b), p in sorted(placement.items())))
    variant = binaries.get(backend, build)
    replay_mode = "oracle" if placement else "off" if backend in ("off", "oracle") else "agent"
    settings = {"E2FS_BENCH_AGENT_MODE": backend
                if backend in ("native", "unguarded", "continuity")
                else "streaming"}
    if debug:
        settings["E2FS_BENCH_AGENT_TRACE"] = "1"
    try:
        snapshots, counters, metrics = replay(variant, target, image, trace, config,
                                              replay_mode, plan, prompt, settings, fuse_timing)
    except RuntimeError as error:
        if placement and "oracle_plan_unavailable " in (target / "mount.log").read_text():
            raise InfeasiblePlan(str(error)) from error
        raise
    if placement:
        verify_plan(snapshots, placement)
    phase_rows, samples = measure_phases(target, snapshots, costs, rates, model)
    decisions = list(logged_decisions(target))
    if fuse_timing:
        pairs = re.findall(r"lock=([\d.]+)ms elapsed=([\d.]+)ms",
                           (target / "fuse-timing.log").read_text())
        metrics.update(fuse_lock_ms=sum(float(lock) for lock, _ in pairs),
                       fuse_locked_ms=sum(float(elapsed) for _, elapsed in pairs))
    if debug:
        (target / "decisions.jsonl").write_text(
            "".join(json.dumps(row) + "\n" for row in decisions))
    (target / "trial.img").unlink()
    metrics.update(detections=sum(row["kind"] == "detector" for row in decisions),
                   generated=sum(row["kind"] == "generation" for row in decisions),
                   accepted=sum(int(row.get("accepted", 0)) for row in decisions
                                if row["kind"] == "decision"),
                   native_switches=sum(int(row["accepted"]) for row in decisions
                                       if row["kind"] == "native_decision"))
    return snapshots, counters, metrics, phase_rows, samples


def scenario_options(parser, args):
    overrides = json.loads(args.settings.read_text()) if args.settings else {}
    for name, values in overrides.items():
        if name not in SCENARIOS or set(values) - DEFAULTS.keys():
            parser.error(f"unknown scenario or setting in {name}")
    scenarios = {name: {**DEFAULTS, **preset, **overrides.get(name, {})}
                 for name, preset in SCENARIOS.items()}
    for name, options in scenarios.items():
        counts = ("files", "waves", "phases", "max_blocks", "chunk", "checkpoint",
                  "batch", "image_mib")
        if (not all(type(options[key]) is int and options[key] > 0 for key in counts)
                or not 0 <= options["occupancy"] < 1
                or not options["free_runs"]
                or not all(type(n) is int and n > 0 for n in options["free_runs"])
                or options["max_blocks"] > 1024
                or options["access"] not in ACCESS
                or options["allocation"] not in ("sequential", "random")
                or options["lifetime"] not in ("short", "long", "mixed", "multimodal", "changing")
                or options["size"] not in ("small", "large", "mixed", "fixed", "tail")
                or options["change"] not in ("fixed", "single", "multiple", "periodic",
                                             "random", "drift", "staged")):
            parser.error(f"invalid settings for {name}")
    return scenarios


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--tier", choices=TIERS, default="quick")
    parser.add_argument("--scenarios", nargs="+", choices=tuple(WORKLOADS) + tuple(SCENARIOS))
    parser.add_argument("--seeds", nargs="+", type=int)
    parser.add_argument("--settings", type=Path, help="JSON mapping scenario to overrides")
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--agent-config", type=Path)
    parser.add_argument("--agent-prompt", type=Path)
    parser.add_argument("--agent-build", type=Path, help="build containing the experimental Agent")
    parser.add_argument("--variant", action="append", default=[], metavar="NAME=BUILD")
    parser.add_argument("--fio-model", type=Path)
    parser.add_argument("--train-model", type=Path, nargs="+", metavar="TRIAL")
    parser.add_argument("--fuse-model", type=Path)
    parser.add_argument("--oracle-repeats", type=int, default=2)
    parser.add_argument("--solve-seconds", type=float, default=5)
    parser.add_argument("--debug", action="store_true")
    parser.add_argument("--fuse-timing", action="store_true",
                        help="collect diagnostic FUSE lock and operation timings")
    args = parser.parse_args()
    if args.oracle_repeats < 1 or args.solve_seconds <= 0:
        parser.error("Oracle repeats and solve time must be positive")
    variants = {}
    if args.agent_config:
        variants["original_on"] = args.build.resolve()
    if args.agent_build:
        variants["on"] = args.agent_build.resolve()
    for value in args.variant:
        label, sep, path = value.partition("=")
        if not sep or not re.fullmatch(r"[a-z][a-z0-9_-]*", label) or label in (
                *variants, "off", "oracle") or not path:
            parser.error(f"invalid variant {value}")
        variants[label] = Path(path).resolve()
    if variants and not args.agent_config:
        parser.error("Agent variants require --agent-config")
    names, seeds = TIERS[args.tier]
    names, seeds = args.scenarios or names, args.seeds or seeds
    out, build = args.output.resolve(), args.build.resolve()
    config = args.agent_config.resolve(strict=True) if args.agent_config else None
    prompt = args.agent_prompt.resolve(strict=True) if args.agent_prompt else None
    scenarios = scenario_options(parser, args)
    out.mkdir()
    if args.fio_model:
        fio = json.loads(args.fio_model.read_text())
        costs, rates = fio["request_ns"], fio["bytes_per_ns"]
    else:
        costs, rates = calibrate(out)
    (out / "fio-model.json").write_text(json.dumps(dict(request_ns=costs, bytes_per_ns=rates)))
    model = json.loads(args.fuse_model.read_text()) if args.fuse_model else {}
    if args.train_model:
        if args.fuse_model:
            parser.error("choose a pretrained model or training trials")
        training = defaultdict(list)
        for target in args.train_model:
            snapshots = json.loads((target / "maps.json").read_text())
            _, samples = measure_phases(target, snapshots, costs, rates, {})
            for op, rows in samples.items():
                training[op].extend(rows)
        model = fit_model(training)
    (out / "fuse-model.json").write_text(json.dumps(model))
    (out / "manifest.json").write_text(json.dumps(dict(tier=args.tier, seeds=seeds,
        scenarios={name: scenarios.get(name) for name in names},
        variants={name: str(path) for name, path in variants.items()}), indent=2))

    trials, phases, file_rows, oracle_rows, feedback = [], [], [], [], []
    for name in names:
        for seed in seeds:
            case = f"{name}-{seed}"
            print(case, flush=True)
            folder = out / case
            folder.mkdir()
            original = folder / "initial.img"
            if name in WORKLOADS:
                raw = run(binary(build, name))
                trace = [(values[0], *map(int, values[1:]))
                         for values in map(str.split, raw.splitlines())]
                data, features = {}, []
                free = fixture(build, original, peak_blocks(trace), 1,
                               FIXTURES[seed % len(FIXTURES)], 2)
                reserve = 0
            else:
                trace, data, features = workload(scenarios[name], seed)
                free = create_fixture(build, original, scenarios[name], peak_blocks(trace))
                reserve = min(48, len(free) - peak_blocks(trace) - 8)
            (folder / "metadata.json").write_text(json.dumps(dict(files=data, phases=features,
                free_blocks=len(free), peak_blocks=peak_blocks(trace),
                free_extents=free_extents(free))))
            (folder / "trace.txt").write_text(
                "".join(" ".join(map(str, op)) + "\n" for op in trace))
            trace = trial_trace(trace)
            plans = {label: offline_plan(trace, free, reserve, label)
                     for label in ("best", "largest", "first")}
            plans["default"] = None
            if name in WORKLOADS:
                priority, long_lived = WORKLOADS[name]
                report, plan = optimize(trace, free, costs, args.solve_seconds,
                                        priority, long_lived)
                (folder / "solver.json").write_text(json.dumps(report))
                if plan:
                    plans["solver"] = plan
            order = [(strategy, repetition)
                     for strategy in plans for repetition in range(args.oracle_repeats)]
            rng = random.Random(seed)
            rng.shuffle(order)
            measured = defaultdict(list)
            for strategy, repetition in order:
                target = folder / f"select-{strategy}-{repetition}"
                try:
                    _, _, observed, _, _ = run_trial(build, target, original, trace, config,
                        prompt, "oracle", plans[strategy], False, costs, rates, model, {})
                except InfeasiblePlan as error:
                    print(f"  infeasible plan {strategy}: {error}", flush=True)
                    observed = {"actual_ms": ""}
                else:
                    measured[strategy].append(observed["actual_ms"])
                oracle_rows.append(dict(scenario=name, seed=seed, strategy=strategy,
                                        repeat=repetition, actual_ms=observed["actual_ms"]))
            chosen = min((strategy for strategy in measured
                          if len(measured[strategy]) == args.oracle_repeats),
                         key=lambda strategy: (statistics.median(measured[strategy]), strategy))
            write_csv(out / "oracle-selection.csv", oracle_rows)
            treatments = ["off", *variants, "oracle"]
            rng.shuffle(treatments)
            for backend in treatments:
                placement = plans[chosen] if backend == "oracle" else None
                snapshots, counters, observed, phase_rows, _ = run_trial(
                    build, folder / backend, original, trace, config, prompt, backend,
                    placement, args.debug, costs, rates, model, variants, args.fuse_timing)
                layouts, predicted = summarize_trial(build, trace, snapshots, case, backend,
                    costs, rates, WORKLOADS.get(name, (None, ()))[1])
                common = dict(scenario=name, seed=seed, backend=backend)
                actual = observed["actual_ms"]
                prediction = sum(row["predicted_ns"] for row in phase_rows) / 1e6
                fio_prediction = sum(row["fio_predicted_ns"] for row in phase_rows) / 1e6
                trials.append(dict(**common, oracle_policy=chosen, **predicted, **observed,
                                   predicted_ms=prediction, abs_error_ms=abs(prediction-actual),
                                   relative_error=abs(prediction - actual) / actual,
                                   fio_relative_error=abs(fio_prediction - actual) / actual))
                file_rows.extend(dict(**row, scenario=name, seed=seed,
                                      lifetime_waves=data.get(row["file"], {}).get("lifetime_waves", ""))
                                 for row in layouts)
                counters_by_phase = {row["phase"]: row for row in counters}
                phases.extend(dict(**common, **row, **{
                    key: value for key, value in counters_by_phase.get(row["phase"], {}).items()
                    if key != "phase"}) for row in phase_rows)
                write_csv(out / "trials.csv", trials)
                write_csv(out / "phases.csv", phases)
                write_csv(out / "files.csv", file_rows)
                print(f"  {backend} {actual:.3f} ms", flush=True)
            feedback.extend(dict(scenario=name, seed=seed, **row)
                            for row in decision_feedback(folder))
            write_csv(out / "decision-feedback.csv", feedback)
            original.unlink()


if __name__ == "__main__":
    main()
