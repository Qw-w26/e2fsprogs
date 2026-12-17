#!/usr/bin/env python3
"""Compare buffered ext4 allocation with causal Agent and offline Oracle policies."""
import argparse
from collections import Counter, defaultdict
from contextlib import ExitStack
import hashlib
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

from oracle2 import (AgentStartupError, BLOCK, binary, calibrate, estimate, fixture, layout_rows,
                     loop_counts, optimize, run, write_csv)

WORKLOADS = {
    "aging_allocation": ("span", ()),
    "mixed_lifetime": ("lifetime", (0, 1)),
    "dynamic_allocation": ("io", ()),
}
METRICS = {
    "dspan_median": "min",
    "normalized_median": "min",
    "max_normalized": "min",
    "runs_median": "min",
    "extents_median": "min",
    "contiguous_median": "max",
    "holes_median": "min",
    "dispersion_median": "min",
    "cross_file_gap_median": "min",
    "modeled_requests": "min",
    "modeled_ms": "min",
    "modeled_mib_s": "max",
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
    if backend != "agent":
        return dict(decisions=0, changed=0, overhead_ns=0, fallbacks=0)
    values = os.getxattr(mount, "user.e2fs_agent.stats").decode().split(",")
    keys = ("decisions", "changed", "overhead_ns")
    return {**dict(zip(keys, map(int, values))),
            "fallbacks": int(os.getxattr(mount, "user.e2fs_agent.fallbacks"))}


def replay(build, target, image, trace, settings, backend, plan, debug, prompt):
    env = {k: v for k, v in os.environ.items() if k not in
           ("E2FS_AGENT_CONFIG", "E2FS_AGENT_PROMPT", "FUSE4FS_LOGFILE",
            "E2FS_ORACLE_PLACEMENT")}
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
    device = run("losetup", "--find", "--show", "--direct-io=on", image).strip()
    daemon = None
    events, phases, snapshots, batches = [], [], [], []
    policy_hash = ""
    try:
        args = ["-o", "fuse4fs_debug"] if debug else []
        with logfile.open("w") as stream:
            daemon = subprocess.Popen([daemon_bin, "-f", *args, device, mount],
                                      stdout=stream, stderr=stream, env=env)
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            if daemon.poll() is not None:
                raise RuntimeError(f"mount failed, see {logfile}")
            log = logfile.read_text()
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
                    daemon.wait(timeout=5)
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
    (target / "maps.json").write_text(json.dumps(snapshots))
    write_csv(target / "phases.csv", phases)
    if debug and backend == "agent":
        decisions = re.findall(r"allocation_agent_decision (.*)", logfile.read_text())
        decision_rows = [dict(item.split("=", 1) for item in line.split())
                         for line in decisions]
        write_csv(target / "decisions.csv", decision_rows)
        if len(decision_rows) != totals["decisions"]:
            raise RuntimeError("incomplete Agent decision log")

    latencies = sorted(row["latency_ns"] for row in events if row["op"] in "rw")
    active_ns = sum(batch["latency_ns"] for batch in batches if batch["op"] in "rws")
    counts = {key: sum(batch[key] for batch in batches) for key in ("reads", "writes", "flushes")}
    return snapshots, phases, dict(
        **totals, **counts, device_requests=sum(counts.values()),
        data_calls=len(latencies), actual_ms=active_ns / 1e6,
        median_ms=statistics.median(latencies) / 1e6,
        p99_ms=latencies[math.ceil(.99 * len(latencies)) - 1] / 1e6,
        actual_mib_s=sum(row["bytes"] for row in events) * 1e9 / (1024**2 * active_ns),
        policy_sha256=policy_hash)


def summarize_trial(build, trace, snapshots, case, backend, costs, rates, long_lived):
    files, final, by_phase = [], {}, defaultdict(list)
    for phase, file, blocks, leaves in snapshots:
        by_phase[phase].extend((block, file) for block in blocks if block)
        final[file] = blocks
        row, = layout_rows(build, {file: blocks}, {file: leaves}, case, backend)
        files.append(dict(phase=phase, **row))
    locality = []
    for blocks in by_phase.values():
        blocks.sort()
        locality.extend(right - left - 1 for (left, a), (right, b)
                        in zip(blocks, blocks[1:]) if a != b)
    metrics = {metric: statistics.median(float(row[field]) for row in files)
               for metric, field in LAYOUT_MEDIANS.items()}
    metrics.update(max_normalized=max(float(row["normalized_dspan"]) for row in files),
                   cross_file_gap_median=statistics.median(locality),
                   total_dspan=sum(int(row["dspan_blocks"]) for row in files),
                   long_lived_dspan=sum(int(row["dspan_blocks"]) for row in files
                                       if row["file"] in long_lived))
    return files, {**metrics, **estimate(trace, final, costs, rates)}


def compare(trials):
    rows = []
    extra = dict(total_dspan="min", modeled_ms="min", device_requests="min",
                 reads="min", writes="min", flushes="min", median_ms="min",
                 p99_ms="min", actual_ms="min", actual_mib_s="max")
    for workload in WORKLOADS:
        metrics = {**METRICS, **extra}
        if workload == "mixed_lifetime":
            metrics["long_lived_dspan"] = "min"
        subset = [trial for trial in trials if trial["workload"] == workload]
        for metric, direction in metrics.items():
            values = {backend: statistics.median(row[metric] for row in subset
                                                if row["backend"] == backend)
                      for backend in ("off", "agent", "oracle")}
            off, agent, oracle = (values[name] for name in ("off", "agent", "oracle"))
            improvement = (off - agent) * (1 if direction == "min" else -1)
            rows.append(dict(workload=workload, metric=metric, **values,
                             status="better" if improvement > 1e-9 else
                             "worse" if improvement < -1e-9 else "tie",
                             agent_minus_off=agent - off,
                             agent_minus_oracle=agent - oracle,
                             off_minus_oracle=off - oracle))
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--agent-config", type=Path, required=True)
    parser.add_argument("--agent-prompt", type=Path)
    parser.add_argument("--solve-seconds", default=30, type=float)
    parser.add_argument("--repeats", default=3, type=int)
    parser.add_argument("--model", type=Path)
    parser.add_argument("--debug", action="store_true")
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("repeats must be positive")
    out, build = args.output.resolve(), args.build.resolve()
    config = args.agent_config.resolve(strict=True)
    prompt = args.agent_prompt.resolve(strict=True) if args.agent_prompt else None
    out.mkdir()
    if args.model:
        model = json.loads(args.model.read_text())
    else:
        costs, rates = calibrate(out)
        model = dict(request_ns=costs, bytes_per_ns=rates)
    (out / "model.json").write_text(json.dumps(model, indent=2))
    costs, rates = model["request_ns"], model["bytes_per_ns"]
    trials, files, solver, phases = [], [], [], []
    for workload, (priority, long_lived) in WORKLOADS.items():
        raw = run(binary(build, workload))
        trace = [(op, *map(int, args)) for op, *args in map(str.split, raw.splitlines())]
        for repeat in range(args.repeats):
            case = 1 + len(solver)
            folder = out / f"case-{case}"
            folder.mkdir()
            info = dict(case=case, workload=workload, repeat=repeat)
            print(info, flush=True)
            (folder / "trace.txt").write_text(raw)
            original = folder / "initial.img"
            free = fixture(build, original, peak_blocks(trace), 1,
                           FIXTURES[repeat % len(FIXTURES)], 2)
            (folder / "free.json").write_text(json.dumps(free))
            report, placement = optimize(trace, free, costs, args.solve_seconds,
                                         priority, long_lived)
            solver.append(dict(**info, priority=priority, **report))
            write_csv(out / "solver.csv", solver)
            if report["status"] != "OPTIMAL":
                raise RuntimeError(f"Oracle optimum unproven, see {out / 'solver.csv'}")
            plan = folder / "placement.txt"
            plan.write_text("".join(f"{f} {b} {p}\n" for (f, b), p in placement.items()))
            treatments = ["off", "agent", "oracle"]
            random.Random(2202 + case).shuffle(treatments)
            for backend in treatments:
                target = folder / backend
                for attempt in range(1, 5):
                    target.mkdir()
                    image = target / "trial.img"
                    shutil.copyfile(original, image)
                    try:
                        snapshots, phase_rows, observed = replay(
                            build, target, image, trace, config, backend, plan,
                            args.debug, prompt)
                    except AgentStartupError as error:
                        print(error, flush=True)
                        if attempt == 4:
                            raise
                        target.rename(folder / f"agent-attempt-{attempt}")
                    else:
                        break
                if backend == "oracle":
                    for _, file, blocks, _ in snapshots:
                        if any(placement[file, i] != block for i, block in enumerate(blocks)):
                            raise RuntimeError(f"Oracle placement differs from replay in case {case}")
                layout, measured = summarize_trial(
                    build, trace, snapshots, case, backend, costs, rates, long_lived)
                files.extend(dict(workload=workload, **row) for row in layout)
                trials.append(dict(**info, backend=backend, **measured, **observed))
                phases.extend(dict(**info, backend=backend, **row) for row in phase_rows)
                write_csv(out / "trials.csv", trials)
                write_csv(out / "files.csv", files)
                write_csv(out / "phases.csv", phases)
                print(backend, observed["changed"], measured["modeled_requests"], flush=True)
    rows = compare(trials)
    write_csv(out / "comparison.csv", rows)
    counts = Counter(row["status"] for row in rows if row["metric"] in METRICS)
    print(f"Predicted/layout comparisons: {dict(counts)}", flush=True)


if __name__ == "__main__":
    main()
