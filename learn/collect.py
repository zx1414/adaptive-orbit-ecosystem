"""从原作逐帧协议采样。只在重新采样时需要游戏程序和 tools/agentsim_env.py。"""

from __future__ import annotations

import argparse
import csv
import math
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TRAIN_SEEDS = (11, 23, 37)
TEST_SEEDS = (73, 101)
WINDOW = 12
FIELDS = ("seed", "tick", "id", "near", "visible", "speed", "energy", "ate")


def action(agent, tick):
    visible = agent["food_ids"][0] is not None
    angle = int(agent["id"]) * 2.4 + tick // 60
    dx, dy = agent["sensors"][:2] if visible else (math.cos(angle), math.sin(angle))
    stop = visible and agent["food_distances"][0] <= 0.85 * agent["bite_radius"]
    return dx, dy, 0.0 if stop else 0.5, 0.0


def collect(seed, executable=None):
    if str(ROOT / "tools") not in sys.path:
        sys.path.insert(0, str(ROOT / "tools"))
    from agentsim_env import AgentSimEnv

    if executable is None:
        executable = ROOT / "build" / "agentsim.exe"
        if not executable.exists():
            executable = ROOT / "agentsim.exe"
    if not executable.is_file():
        raise FileNotFoundError("实时采样需要 agentsim.exe。先构建游戏，或去掉 --seed 使用随附记录。")

    with AgentSimEnv(executable, ROOT) as env:
        frame = env.reset(seed, nuclei=8, cyano=96, ticks=16 * WINDOW, audit=True)
        while not (frame["truncated"] or frame["terminated"]):
            start = frame
            ate = set()
            for _ in range(WINDOW):
                actions = {a["id"]: action(a, frame["tick"]) for a in frame["observations"]}
                frame = env.step(actions)
                if not frame["audit_ok"]:
                    raise RuntimeError(f"种子 {seed} 第 {frame['tick']} 帧能量审计失败。")
                ate.update(o["id"] for o in frame["outcomes"] if o["material_taken"] > 0)
                if frame["terminated"] or frame["truncated"]:
                    break
            # 窗口开始时就要能看到全部输入。未来 12 帧只提供答案，按 ID 对齐。
            for agent in start["observations"]:
                visible = agent["food_ids"][0] is not None
                near = visible and agent["food_distances"][0] <= agent["bite_radius"]
                yield dict(seed=seed, tick=start["tick"], id=agent["id"], near=int(near),
                           visible=int(visible), speed=round(agent["sensors"][12], 6),
                           energy=round(agent["sensors"][21], 6), ate=int(agent["id"] in ate))


def main():
    if not sys.stdout.isatty() and hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--out", type=Path, default=ROOT / "build" / "foraging.csv")
    args = parser.parse_args()
    rows = [row for seed in TRAIN_SEEDS + TEST_SEEDS for row in collect(seed, args.exe)]
    args.out.parent.mkdir(exist_ok=True, parents=True)
    with args.out.open("w", encoding="utf-8", newline="") as file:
        writer = csv.DictWriter(file, fieldnames=FIELDS, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    print(f"已保存 {len(rows)} 条记录到 {args.out}")


if __name__ == "__main__":
    main()
