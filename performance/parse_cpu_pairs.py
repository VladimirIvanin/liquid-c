"""Run MRI parse CPU pairs or summarize their JSONL results."""

import argparse
from datetime import datetime
import json
import os
from pathlib import Path
import re
import statistics
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
INPUTS = Path(os.environ.get("PARSE_CPU_INPUTS", ROOT / "tmp/bench-warn")).resolve()
RUBY = Path(os.environ.get("PARSE_CPU_RUBY", INPUTS / "runtime32/bin/ruby")).resolve()
OUTPUT = Path(os.environ.get("PARSE_CPU_DIR", ROOT / "tmp/parse-cpu")).resolve()


def run(args):
    left, right = args.left, args.right
    if left[0] == right[0]:
        raise ValueError("use different labels for the two engines")
    if min(args.pairs, args.iterations) < 1 or args.warmup < 0:
        raise ValueError("expected positive pairs and iterations and nonnegative warmup")
    if args.cpu not in os.sched_getaffinity(0):
        raise ValueError(f"CPU {args.cpu} is outside allowed affinity")

    env = {key: val for key, val in os.environ.items()
           if not key.startswith(("RUBY", "BUNDLE_", "GEM_", "LIQUID_C_", "LD_"))}
    env.update(GEM_HOME=str(INPUTS / "gems32"),
               GEM_PATH=f"{INPUTS}/gems32:{RUBY.parent.parent}/lib/ruby/gems/3.2.0",
               PARSE_CPU_INPUTS=str(INPUTS),
               PARSE_CPU_RUBY=str(RUBY),
               PARSE_CPU_DIR=str(OUTPUT))

    args.output.parent.mkdir(parents=True, exist_ok=True)
    metadata = {}
    fixtures = {}
    with args.output.open("x") as raw, args.output.with_suffix(".stderr").open("x") as errors:
        for index in range(1, args.pairs + 1):
            order = (left, right) if index % 2 else (right, left)
            for position, (label, version) in enumerate(order, 1):
                command = ["taskset", "-c", str(args.cpu), str(RUBY), "--disable-yjit",
                           str(HERE / "parse_cpu.rb"), label, version, args.phase, args.scope,
                           str(args.iterations), str(args.warmup)]
                started = datetime.now().astimezone().isoformat()
                errors.write(f"pair {index}, position {position}, {label}\n")
                errors.flush()
                stdout = subprocess.check_output(command, env=env, text=True, stderr=errors)
                meta, *results = map(json.loads, stdout.splitlines())
                assert results and meta["meta"]["cpu"] == args.cpu
                if metadata.setdefault(label, meta) != meta:
                    raise RuntimeError(f"engine metadata changed for {label}")
                for row in results:
                    fixture = row["fixture"]
                    digest = row["fixture_sha256"]
                    if fixtures.setdefault(fixture, digest) != digest:
                        raise RuntimeError(f"fixture changed for {fixture}")
                    assert row["phase"] == args.phase and len(row["samples"]) == 5
                    record = dict(row, **meta, pair=index, position=position, label=label, arm="left" if label == left[0]
                                  else "right", started=started, command=command)
                    raw.write(json.dumps(record) + "\n")
                raw.flush()
            print(f"{args.output.name}: {index}/{args.pairs} pairs", flush=True)


def summarize(paths):
    for path in paths:
        groups = {}
        for row in map(json.loads, path.read_text().splitlines()):
            group = groups.setdefault((row["phase"], row["fixture"]), {})
            key = row["pair"], row["arm"]
            if key in group:
                raise ValueError(f"{path}: duplicate sample for {key}")
            group[key] = row["label"], statistics.median(s["cpu_us"] for s in row["samples"]), statistics.median(
                s["objects"] for s in row["samples"])
        if not groups:
            raise ValueError(f"{path}: no samples")
        print(f"\n{path} (CPU µs/op; median paired delta, full range; objects/op)")
        for (phase, fixture), group in groups.items():
            n = len(group) // 2
            left = [group[i, "left"] for i in range(1, n + 1)]
            right = [group[i, "right"] for i in range(1, n + 1)]
            delta = [100 * (r[1] / l[1] - 1) for l, r in zip(left, right, strict=True)]
            print(f"{phase:13} {fixture:32} {n:2}  {left[0][0]} {statistics.median(v[1] for v in left):8.3f}  "
                  f"{right[0][0]} {statistics.median(v[1] for v in right):8.3f}  {statistics.median(delta):+7.2f}%  "
                  f"[{min(delta):+7.2f}%, {max(delta):+7.2f}%]  "
                  f"{statistics.median(v[2] for v in left):6.1f} -> {statistics.median(v[2] for v in right):6.1f}")


def engine(value):
    label, separator, version = value.partition(":")
    if not separator or not version or not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9._-]*", label):
        raise argparse.ArgumentTypeError("expected build-label:extension-version (pure:none for pure Ruby)")
    return label, version


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="action", required=True)
    bench = sub.add_parser("run")
    bench.add_argument("left", type=engine)
    bench.add_argument("right", type=engine)
    bench.add_argument("output", type=Path)
    bench.add_argument("--cpu", type=int, default=6)
    bench.add_argument("--pairs", type=int, default=5)
    bench.add_argument("--iterations", type=int, default=2400)
    bench.add_argument("--warmup", type=int, default=150)
    bench.add_argument("--phase", choices=("parse", "render", "parse_render"), default="parse")
    bench.add_argument("--scope", default="all", help="all, criteria, or an exact fixture ID")
    summary = sub.add_parser("summary")
    summary.add_argument("paths", type=Path, nargs="+")
    args = parser.parse_args()
    if args.action == "run":
        run(args)
    else:
        summarize(args.paths)


if __name__ == "__main__":
    main()
