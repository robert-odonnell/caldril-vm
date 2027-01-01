#!/usr/bin/env python3
"""Instruction units and CPU time of TypeScript programs on one compiler and VM build.

  measure.py run --compiler COMPILER --runner RUNNER --std DIR --projects DIR [--projects DIR] --out DIR
  measure.py compare BEFORE AFTER

`run` compiles every project below the given corpora and every program beside this script, runs each
once to count its units and check its output, then times the timed programs one after another and keeps
the lowest CPU time of --runs. It writes DIR/results.json. Units depend only on the modules; CPU time
compares only between runs on one quiet machine.
"""

import argparse
import concurrent.futures
import json
import math
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
# The largest program that finishes uses under 200 million units; what runs on past this is left out.
UNIT_LIMIT = 250_000_000
TIMED = ("btree-index", "access-policies", "grid-astar", "order-projections", "lru-cache")
UNITS = re.compile(r"^instructions: (\d+)\s*\Z", re.M)


def compile_project(arguments, name, source, module):
    command = [arguments.compiler, "compile", "--level", "4", str(source), "-o", str(module)]
    run = subprocess.run(command, capture_output=True, text=True)
    if run.returncode != 0 or not module.exists():
        lines = (run.stderr + run.stdout).strip().splitlines()
        return name, lines[0] if lines else f"exit {run.returncode}"
    return name, None


def execute(arguments, module, *options):
    """(exit code, stdout, stderr, CPU seconds, KiB resident at most) of one run."""
    command = [arguments.runner, str(module), "--module-path", arguments.std, "--allow", "all",
               "--max-instructions", str(UNIT_LIMIT), *options]
    with tempfile.TemporaryFile() as out, tempfile.TemporaryFile() as err:
        child = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=out, stderr=err, cwd=module.parent)
        _, status, usage = os.wait4(child.pid, 0)
        child.returncode = os.waitstatus_to_exitcode(status)
        out.seek(0)
        err.seek(0)
        return (child.returncode, out.read().decode("utf-8", "replace"), err.read().decode("utf-8", "replace"),
                usage.ru_utime + usage.ru_stime, usage.ru_maxrss)


def count(arguments, name, module, expected):
    code, out, err, _, _ = execute(arguments, module, "--report-instructions")
    match = UNITS.search(err)
    row = {"units": int(match.group(1)) if match and code != 3 else None, "exit": code, "bytes": module.stat().st_size}
    if expected is not None and expected.exists():
        row["output"] = "same" if out == expected.read_text(encoding="utf-8").replace("\r\n", "\n") else "differs"
    return name, row


def run(arguments):
    out = Path(arguments.out).resolve()
    out.mkdir(parents=True, exist_ok=True)
    arguments.compiler, arguments.runner, arguments.std = (
        str(Path(path).resolve()) for path in (arguments.compiler, arguments.runner, arguments.std))
    sources = {path.stem: (path, None) for path in sorted((HERE / "programs").glob("*.ts"))}
    micro = tuple(sources)
    for corpus in arguments.projects:
        for manifest in sorted(Path(corpus).resolve().glob("*/*.rproj")):
            directory = manifest.parent
            sources[f"{Path(corpus).name}/{directory.name}"] = (manifest, directory / "expected.txt")
    modules = {name: out / (name.replace("/", "-") + ".rmod") for name in sources}
    results = {"programs": {}, "refused": {}, "cpu": {}}
    with concurrent.futures.ThreadPoolExecutor(arguments.jobs) as pool:
        for name, error in pool.map(lambda name: compile_project(arguments, name, sources[name][0], modules[name]), sources):
            if error is not None:
                results["refused"][name] = error
        compiled = [name for name in sources if name not in results["refused"]]
        results["programs"] = dict(pool.map(lambda name: count(arguments, name, modules[name], sources[name][1]), compiled))
    timed = [name for name in compiled if name in micro or name.split("/")[-1] in TIMED]
    best = {name: [float("inf"), 0] for name in timed}
    for _ in range(arguments.runs):  # Interleaved, so a slow spell does not fall on one program.
        for name in timed:
            _, _, _, cpu, resident = execute(arguments, modules[name])
            best[name] = [min(best[name][0], cpu), max(best[name][1], resident)]
    results["cpu"] = {name: {"ms": round(cpu * 1000, 1), "maxResidentKiB": resident} for name, (cpu, resident) in best.items()}
    (out / "results.json").write_text(json.dumps(results, indent=1) + "\n", encoding="utf-8")
    counted = [row["units"] for name, row in results["programs"].items() if "/" in name and row["units"] is not None]
    print(f"{len(counted)} project modules, {sum(counted):,} units; {len(results['refused'])} not compiled; "
          f"{sum(row.get('output') == 'differs' for row in results['programs'].values())} with other output")
    for name, row in results["cpu"].items():
        print(f"{name:32} {results['programs'][name]['units'] or 0:>14,} units {row['ms']:>9.1f} ms")


def change(before, after):
    return f"{(after - before) / before * 100:+.2f}%" if before else "-"


def compare(arguments):
    before, after = (json.loads((Path(path) / "results.json").read_text(encoding="utf-8")) for path in (arguments.before, arguments.after))
    old, new = before["programs"], after["programs"]
    for name in sorted(old.keys() ^ new.keys()):
        print(f"only {'before' if name in old else 'after'}: {name}")
    shared = [name for name in old if name in new]
    for name in shared:
        for key in ("exit", "output"):
            if old[name].get(key) != new[name].get(key):
                print(f"{name}: {key} {old[name].get(key)} -> {new[name].get(key)}")
    projects = [name for name in shared if "/" in name and old[name]["units"] is not None and new[name]["units"] is not None]
    left, right = (sum(rows[name]["units"] for name in projects) for rows in (old, new))
    print(f"{len(projects)} project modules: {left:,} -> {right:,} units ({change(left, right)})")
    ratios = sorted((new[name]["units"] / old[name]["units"], name) for name in projects)
    if ratios:
        mean = math.exp(sum(math.log(ratio) for ratio, _ in ratios) / len(ratios))
        print(f"geometric mean {(mean - 1) * 100:+.2f}%")
        print(f"median {(ratios[len(ratios) // 2][0] - 1) * 100:+.2f}%; most {ratios[0][1]} {(ratios[0][0] - 1) * 100:+.2f}%; "
              f"least {ratios[-1][1]} {(ratios[-1][0] - 1) * 100:+.2f}%; {sum(ratio > 1 for ratio, _ in ratios)} went up")
    for name in before["cpu"]:
        if name not in after["cpu"]:
            continue
        units = old[name]["units"], new[name]["units"]
        cpu = before["cpu"][name]["ms"], after["cpu"][name]["ms"]
        print(f"{name:32} {units[0]:>13,} -> {units[1]:>13,} units ({change(*units)})  "
              f"{cpu[0]:>8.1f} -> {cpu[1]:>8.1f} ms ({change(*cpu)})")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    runner = commands.add_parser("run")
    for name in ("compiler", "runner", "std", "out"):
        runner.add_argument(f"--{name}", required=True)
    runner.add_argument("--projects", action="append", default=[])
    runner.add_argument("--jobs", type=int, default=os.cpu_count())
    runner.add_argument("--runs", type=int, default=7)
    comparer = commands.add_parser("compare")
    comparer.add_argument("before")
    comparer.add_argument("after")
    arguments = parser.parse_args()
    run(arguments) if arguments.command == "run" else compare(arguments)


if __name__ == "__main__":
    sys.exit(main())
