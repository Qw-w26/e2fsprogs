#!/usr/bin/env python3
"""Replay the same ext4 workload and solve the offline data-block placement."""
import argparse
from collections import Counter, defaultdict
import csv
import hashlib
import io
import json
import math
import os
from pathlib import Path
import random
import shutil
import statistics
import subprocess
import time

from ortools.sat.python import cp_model

BLOCK = 4096
FACTORS = ("file_size", "file_count", "free_layout", "write_order", "growth")
LAYOUT_FIELDS = ("file_blocks", "mapped_blocks", "dspan_blocks", "ideal_dspan_blocks",
                 "normalized_dspan", "physical_runs", "contiguous_ratio",
                 "logical_hole_blocks", "dispersion_blocks")


class AgentStartupError(RuntimeError):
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


def read_csv(path):
    if not path.exists():
        return []
    with path.open(newline="") as stream:
        return [{**row, "case": int(row["case"])} for row in csv.DictReader(stream)]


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


def workload(size, count, order, growth):
    trace = [("c", file) for file in range(count)]
    chunks = [(block, min(growth, size - block)) for block in range(0, size, growth)]
    if order == "serial":
        trace.extend(("w", file, *chunk) for file in range(count) for chunk in chunks)
    else:
        if order == "reverse":
            chunks.reverse()
        trace.extend(("w", file, *chunk) for chunk in chunks for file in range(count))
    trace.extend([("s", 0), ("r", 0, 0, size), ("map", 0), ("d", 0), ("c", count)])
    trace.extend(("w", count, *chunk) for chunk in chunks)
    trace.append(("s", count))
    for file in range(1, count + 1):
        trace.extend([("r", file, 0, size), ("map", file)])
    return trace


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


def observed(build, folder, image, trace, config, policy):
    env = dict(os.environ)
    env.pop("E2FS_AGENT_CONFIG", None)
    env.pop("E2FS_AGENT_PROMPT", None)
    log = folder / "mount.log"
    mount = folder / "mnt"
    mount.mkdir()
    device = run("losetup", "--find", "--show", "--direct-io=on", image).strip()
    if config:
        env["E2FS_AGENT_CONFIG"] = str(config)
    if policy:
        env["E2FS_AGENT_PROMPT"] = str(policy)
    worker = daemon = None
    maps, counts, events = {}, {}, []
    try:
        with log.open("w") as stream:
            daemon = subprocess.Popen([build / "fuse4fs/fuse4fs", "-f", device, mount],
                                      env=env, stdout=stream, stderr=stream)
        for _ in range(1200):
            if os.path.ismount(mount) and (not config or
                    "Allocation Agent policy loaded" in log.read_text()):
                break
            if config and "Allocation Agent policy unavailable" in log.read_text():
                raise AgentStartupError(f"Agent policy unavailable, see {log}")
            if daemon.poll() is not None:
                raise RuntimeError(f"fuse4fs startup failed, see {log}")
            time.sleep(.1)
        else:
            raise RuntimeError(f"fuse4fs startup timed out, see {log}")
        worker = subprocess.Popen([binary(build, "workload_trace"), mount],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        workspace = Path("agent_workspace/policy.c")
        if config and not workspace.is_file():
            raise RuntimeError("Agent policy loaded without a policy.c artifact")
        policy_hash = hashlib.sha256(workspace.read_bytes()).hexdigest() if config else ""
        for op, file, *extent in trace:
            if op == "map":
                raw = run(binary(build, "extent_metrics"), "map", device, f"/f{file}")
                blocksize, size, leaves, *blocks = map(int, raw.split())
                if blocksize != BLOCK or size != len(blocks) * BLOCK or not all(blocks):
                    raise RuntimeError(f"unexpected extent map for f{file}: {raw}")
                maps[file] = blocks
                counts[file] = leaves
                continue
            before = loop_counts(device)
            worker.stdin.write(" ".join(map(str, (op, file, *extent))) + "\n")
            worker.stdin.flush()
            row = worker.stdout.readline().strip().split(",")
            if len(row) != 6:
                raise RuntimeError(f"replay failed on {(op, file, *extent)}")
            after = loop_counts(device)
            fields = ["file", "start", "blocks", "bytes", "latency_ns"]
            event = {"op": row[0], **dict(zip(fields, map(int, row[1:])))}
            event.update(zip(("device_reads", "device_writes", "device_flushes"),
                             (end - start for start, end in zip(before, after))))
            events.append(event)
        worker.stdin.close()
        if worker.wait(timeout=5):
            raise RuntimeError("workload replay did not finish")
        fallbacks = int(os.getxattr(mount, "user.e2fs_agent.fallbacks")) if config else 0
    finally:
        if worker and worker.poll() is None:
            worker.kill()
            worker.wait()
        try:
            if os.path.ismount(mount):
                run("fusermount3", "-u", mount)
            if daemon:
                if daemon.poll() is None:
                    try:
                        daemon.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        daemon.terminate()
                        daemon.wait(timeout=5)
                if daemon.returncode:
                    raise RuntimeError(f"fuse4fs exited with {daemon.returncode}, see {log}")
        finally:
            run("losetup", "-d", device)
    (folder / "fsck.log").write_text(run(build / "e2fsck/e2fsck", "-fn", image,
                                         stderr=subprocess.STDOUT))
    (folder / "maps.json").write_text(json.dumps(maps, indent=2))
    write_csv(folder / "events.csv", events)
    data = [event for event in events if event["op"] in ("r", "w")]
    latencies = sorted(event["latency_ns"] for event in data)
    sync_ns = sum(event["latency_ns"] for event in events if event["op"] == "s")
    stats = {key: sum(event[key] for event in events)
             for key in ("device_reads", "device_writes", "device_flushes")}
    stats.update({"data_calls": len(data), "p99_ms": latencies[math.ceil(.99 * len(data)) - 1] / 1e6,
                  "sync_ms": sync_ns / 1e6,
                  "mib_s": sum(event["bytes"] for event in data) * 1e9 /
                  (1024**2 * (sum(latencies) + sync_ns)), "fallbacks": fallbacks,
                  "policy_sha256": policy_hash})
    return maps, counts, stats


def layout_rows(build, maps, counts, case, backend):
    for file, blocks in sorted(maps.items()):
        values = run(binary(build, "extent_metrics"), "measure",
                     input="\n".join(map(str, blocks)) + "\n").strip().split(",")
        yield {"case": case, "backend": backend, "file": file,
               **dict(zip(LAYOUT_FIELDS, values)), "leaf_extents": counts.get(file, "")}


def sensitivity(files, trials, factors):
    spans = defaultdict(list)
    for row in files:
        spans[row["case"], row["backend"]].append(float(row["normalized_dspan"]))
    requests = {(row["case"], row["backend"]): int(row["modeled_requests"]) for row in trials}
    cases = [row["case"] for row in factors]
    if not cases:
        return []
    tail = sorted(max(spans[case, "agent"]) for case in cases)[math.ceil(.9 * len(cases)) - 1]
    rows = []
    for factor in ("size", "count", "layout", "order", "growth"):
        for level in sorted({row[factor] for row in factors}):
            group = [row["case"] for row in factors if row[factor] == level]
            paired_oracle = [case for case in group if (case, "oracle") in spans]
            rows.append({
                "factor": factor, "level": level, "cases": len(group),
                "agent_tail_cases": sum(max(spans[case, "agent"]) >= tail for case in group),
                "agent_tail_threshold": tail,
                "median_agent_max_normalized_dspan":
                    statistics.median(max(spans[case, "agent"]) for case in group),
                "median_agent_minus_off_max_normalized_dspan":
                    statistics.median(max(spans[case, "agent"]) - max(spans[case, "off"])
                                      for case in group),
                "median_extra_requests_vs_oracle":
                    statistics.median(requests[case, "agent"] - requests[case, "oracle"]
                                      for case in paired_oracle) if paired_oracle else "",
            })
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--agent-config", type=Path, required=True)
    parser.add_argument("--agent-prompt", type=Path)
    parser.add_argument("--samples", type=int, default=12)
    parser.add_argument("--seed", type=int, default=2102)
    parser.add_argument("--design", type=Path)
    parser.add_argument("--solve-seconds", type=float, default=30)
    parser.add_argument("--resume", action="store_true")
    args = parser.parse_args()
    out, build = args.output.resolve(), args.build.resolve()
    config = args.agent_config.resolve(strict=True)
    prompt = args.agent_prompt.resolve(strict=True) if args.agent_prompt else None
    design = (("import", args.design) if args.design else ("lhs", str(args.samples), str(args.seed)))
    design_csv = run(binary(build, "chopper_adapter"), *design)
    if args.resume:
        if (out / "design.csv").read_text() != design_csv:
            parser.error("resume requires the original design")
        model = json.loads((out / "model.json").read_text())
    else:
        out.mkdir()
        (out / "design.csv").write_text(design_csv)
        costs, rates = calibrate(out)
        model = {"request_ns": costs, "bytes_per_ns": rates}
        (out / "model.json").write_text(json.dumps(model, indent=2))
    costs, rates = model["request_ns"], model["bytes_per_ns"]
    factors = read_csv(out / "factors.csv")
    completed = {row["case"] for row in factors}
    files, trials, solutions = (
        [row for row in read_csv(out / name) if row["case"] in completed]
        for name in ("files.csv", "trials.csv", "solver.csv"))
    for row in csv.DictReader(io.StringIO(design_csv)):
        case = int(row["case"])
        if case in completed:
            continue
        levels = [float(row[factor]) for factor in FACTORS]
        size = 3 + min(3, int(levels[0] * 4))
        count = 2 + min(2, int(levels[1] * 3))
        layout = min(2, int(levels[2] * 3))
        order = ("serial", "interleave", "reverse")[min(2, int(levels[3] * 3))]
        growth = min(size, 1 + int(levels[4] * size))
        factors.append(dict(case=case, size=str(size), count=str(count), layout=str(layout),
                            order=order, growth=str(growth)))
        print(f"Case {case}: {factors[-1]}", flush=True)
        trace = workload(size, count, order, growth)
        folder = out / f"case-{case}"
        if folder.exists():
            archived = out / f"case-{case}-partial-{time.time_ns()}"
            folder.rename(archived)
        folder.mkdir()
        (folder / "trace.txt").write_text("".join(" ".join(map(str, op)) + "\n" for op in trace))
        original = folder / "initial.img"
        free = fixture(build, original, size * count, layout)
        (folder / "free.json").write_text(json.dumps(free))
        report, placement = optimize(trace, free, costs, args.solve_seconds)
        solutions.append({"case": case, **report})
        print(f"Case {case}: {report}", flush=True)
        ideal = {file: list(range(1, size + 1)) for file in range(count + 1)}
        alternatives = [("ideal", ideal)]
        if placement:
            oracle = {file: [placement[file, block] for block in range(size)]
                      for file in range(count + 1)}
            alternatives.append(("oracle", oracle))
            (folder / "oracle.json").write_text(json.dumps(oracle, indent=2))
        for backend, maps in alternatives:
            files.extend(layout_rows(build, maps, {}, case, backend))
            trials.append({"case": case, "backend": backend,
                           **estimate(trace, maps, costs, rates)})
        treatments = [("off", None), ("agent", config)]
        random.Random(args.seed + case).shuffle(treatments)
        for backend, settings in treatments:
            target = folder / backend
            for attempt in range(1, 4):
                target.mkdir()
                image = target / "trial.img"
                shutil.copyfile(original, image)
                try:
                    maps, leaf_counts, stats = observed(build, target, image, trace, settings, prompt)
                except AgentStartupError:
                    if attempt == 3:
                        raise
                    target.rename(folder / f"{backend}-attempt-{attempt}")
                    print(f"Case {case}: retrying Agent startup", flush=True)
                    continue
                break
            files.extend(layout_rows(build, maps, leaf_counts, case, backend))
            trials.append({"case": case, "backend": backend,
                           **estimate(trace, maps, costs, rates), **stats})
            print(f"Case {case}: {backend} finished", flush=True)
        fields = dict.fromkeys(key for trial in trials for key in trial)
        write_csv(out / "trials.csv", [{key: trial.get(key) for key in fields} for trial in trials])
        write_csv(out / "files.csv", files)
        write_csv(out / "solver.csv", solutions)
        write_csv(out / "sensitivity.csv", sensitivity(files, trials, factors))
        write_csv(out / "factors.csv", factors)


if __name__ == "__main__":
    main()
