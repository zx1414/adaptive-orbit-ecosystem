"""Compare end-to-end JSON and NumPy rollout throughput with identical actions."""

import argparse
import statistics
import time

import numpy as np

from agentsim_batch import AgentSimBatchEnv
from agentsim_env import AgentSimEnv


def rollout(client, exe, args):
    # Include process creation, reset, conversion to model inputs, steps and close.
    start = time.perf_counter()
    samples = 0
    command = (1.0, 0.0, 0.35, 0.0)
    with client(exe, args.extensions_dir) as env:
        frame = env.reset(args.seed, args.mod, ticks=args.ticks, nuclei=args.nuclei,
                          cyano=args.cyano, audit=True)
        if client is AgentSimBatchEnv:
            while not (frame.terminated or frame.truncated):
                x = frame.sensors
                samples += len(x)
                actions = np.empty((len(x), 4))
                actions[:] = command
                frame = env.step(actions)
            result = frame.tick, samples, frame.world, frame.audit_ok
        else:
            while not (frame["terminated"] or frame["truncated"]):
                obs = frame["observations"]
                x = np.asarray([row["sensors"] for row in obs], dtype=np.float32)
                samples += len(x)
                frame = env.step({row["id"]: command for row in obs})
            result = frame["tick"], samples, frame["world"], frame["audit_ok"]
    return time.perf_counter() - start, result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default="build/agentsim.exe")
    parser.add_argument("--baseline-exe", help="Optional older JSON executable")
    parser.add_argument("--extensions-dir")
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--mod", default="standard")
    parser.add_argument("--nuclei", type=int, default=12)
    parser.add_argument("--cyano", type=int, default=48)
    parser.add_argument("--ticks", type=int, default=300)
    parser.add_argument("--repeats", type=int, default=5)
    args = parser.parse_args()
    if min(args.repeats, args.ticks, args.nuclei) < 1:
        parser.error("repeats, ticks and nuclei must be positive")
    cases = [("JSON", AgentSimEnv, args.exe), ("NumPy", AgentSimBatchEnv, args.exe)]
    if args.baseline_exe:
        cases.insert(0, ("old JSON", AgentSimEnv, args.baseline_exe))
    timings = {name: [] for name, _, _ in cases}
    reference = None
    for run in range(args.repeats + 1):
        for name, client, exe in cases:
            elapsed, result = rollout(client, exe, args)
            if reference is None:
                reference = result
            if result != reference or not result[-1]:
                raise RuntimeError(f"{name} diverged or failed audit: {result} vs {reference}")
            if run:  # first pass warms up the executables
                timings[name].append(elapsed)
    ticks, samples, _, _ = reference
    print(f"{ticks} ticks, {samples} agent steps, identical final world, audit OK")
    first = statistics.median(timings[cases[0][0]])
    for name, durations in timings.items():
        elapsed = statistics.median(durations)
        print(f"{name:10} {elapsed:.4f} s median    {samples/elapsed:10,.0f} agent steps/s"
              f"    {first/elapsed:.2f}x")


if __name__ == "__main__":
    main()
