"""每个实验只需提供一批 (观察值, 结果)。第一项观察值是 0 或 1，供前几关分组。"""

from __future__ import annotations

import csv
import math
from dataclasses import dataclass
from pathlib import Path
from random import Random

from collect import TEST_SEEDS, TRAIN_SEEDS, collect

Rows = list[tuple[tuple[float, ...], int]]


@dataclass
class Scene:
    question: str
    groups: tuple[str, str]
    columns: tuple[str, ...]
    train: Rows
    test: Rows

    def sample(self):
        """取固定顺序的子样本，方便对照 8 次、40 次和全部记录。"""
        return Random(42).sample(self.train, min(40, len(self.train)))


def bags(seed):
    rng = Random(seed)
    rows = []
    for _ in range(240):
        bag = rng.randrange(2)
        red = rng.randrange(10) < (2, 7)[bag]
        rows.append(((bag,), int(red)))
    return rows


def switches(seed):
    # 只有一个开关打开时灯亮。单独看任何一个开关都不够。
    rows = [((a, b), int(a != b)) for _ in range(60) for a in (0, 1) for b in (0, 1)]
    Random(seed).shuffle(rows)
    return rows


def ecology(seed):
    def sample(row):
        x = tuple(float(row[key]) for key in ("near", "visible", "speed", "energy"))
        return x, int(row["ate"])

    train, test = [], []
    with Path(__file__).with_name("foraging.csv").open(encoding="utf-8") as file:
        for row in csv.DictReader(file):
            if int(row["seed"]) in TRAIN_SEEDS:
                train.append(sample(row))
            elif int(row["seed"]) in TEST_SEEDS:
                test.append(sample(row))
    if seed is not None:
        if seed in TRAIN_SEEDS:
            raise ValueError(f"种子 {seed} 已用于训练，请换一个种子做验证。")
        test = [sample(row) for row in collect(seed)]
    return Scene("这个核在接下来的 12 帧里会吃到东西吗？", ("未见近食", "有近食"),
                 ("有近食", "可见食物", "速度比例", "能量比例"), train, test)


def get_scene(name, seed=None):
    if name == "eco":
        scene = ecology(seed)
    else:
        if seed == 42:
            raise ValueError("42 是训练种子。换一个数字试试。")
        if name == "bags":
            draw, question = bags, "这次会抽到红球吗？每次随机选一个袋子，抽完放回。"
            groups, columns = ("A 袋", "B 袋"), ("袋子",)
        elif name == "switches":
            draw, question = switches, "给定两个开关，灯会亮吗？"
            groups, columns = ("左关", "左开"), ("左开关", "右开关")
        else:
            from my_scene import draw, question, groups, columns
        scene = Scene(question, groups, columns, draw(42), draw(123 if seed is None else seed))
    if len(scene.groups) != 2:
        raise ValueError("请给第 0 组和第 1 组各起一个名字。")
    for rows in (scene.train, scene.test):
        if not rows:
            raise ValueError("这个实验没有记录。请检查 draw(seed) 的返回值。")
        for x, y in rows:
            if (len(x) != len(scene.columns) or not x or x[0] not in (0, 1)
                    or not all(map(math.isfinite, x)) or y not in (0, 1)):
                raise ValueError("每条记录需要一组有限的输入值和一个 0/1 结果，第一列也应为 0 或 1。")
    if {x[0] for x, _ in scene.train} != {0, 1}:
        raise ValueError("训练记录的第一列需要同时出现 0 和 1，才能分成两组。")
    return scene
