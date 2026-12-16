"""在项目目录运行 python learn。进度完全来自你写的练习，运行不会覆盖文件。"""

from __future__ import annotations

import argparse
import ast
import math
from pathlib import Path
from random import Random
import runpy
import sys
import traceback

from checks import Feedback, Pending, check_python, check_torch
from lab import show_results
from scenes import get_scene

STEPS = sorted(Path(__file__).with_name("steps").glob("[0-9][0-9]_*.py"))
HINTS = [
    ("如果只算 1 的个数，长短不同的两串结果能直接比较吗？",
     "sum(results) 能得到 1 的个数，len(results) 能得到总次数。"),
    ("把两个列表想成表格的两列。要根据第一列的组别，选出第二列的结果。",
     "用 zip(groups, results) 同时取组别和结果。符合条件时，用 chosen.append 加入结果。"),
    ("每条记录单独求误差的平方，最后才求平均。",
     "Python 里平方写成 ** 2。可以用 zip 同时拿到一次预测和一次真实结果。"),
    ("x 等于 0 时只剩 b，x 等于 1 时需要多加一个 w。", "想想用什么运算能让 x 控制 w 是否出现。"),
    ("小心分母的范围。先在纸上写成分数。", "把 1 和 math.exp(-z) 的和放在同一对括号里。"),
    ("先求右侧的函数值，再求左侧的函数值。", "两点的横坐标分别是 x+h 和 x-h。用右边减左边，分子分母顺序一致。"),
    ("坡度是正的，往右会越走越高。目标是走低。", "先计算 learning_rate 和 slope 的乘积，再想想加还是减。"),
    ("先让 steps 等于 1，手算一轮，再把这一轮放进循环。",
     "在 for 循环里用 dw, db = gradients(w, b) 拿到两个坡度。分别调用 update，并把返回值存回对应变量。"),
    ("先打印 x.shape、w.shape。普通乘号会逐个元素相乘。",
     "用 @ 做矩阵乘法。加上偏置后交给 torch.sigmoid。不要转成列表。"),
    ("训练有五个动作。清旧坡度、预测、求误差、算新坡度、更新。",
     "张量可以调用 .square() 和 .mean()。先对标量 loss 反向传播，再更新参数。"),
    ("一层 nn.Linear 要知道输入列数和输出列数，相邻两层需要对得上。",
     "用 nn.Sequential 串联各层。隐藏层先试 8 个单元，输出层只需要 1 个。"),
]


def task_text(path):
    try:
        module = ast.parse(path.read_text(encoding="utf-8-sig"))
        return ast.get_docstring(module) or path.stem
    except SyntaxError:
        # Keep the error reporter usable even with a broken docstring.
        return path.stem


def show_task(number, hints):
    path = STEPS[number - 1]
    print(f"\n第 {number} 关 / {len(STEPS)}    learn/steps/{path.name}")
    print(task_text(path).removeprefix(f"{number:02}").lstrip())
    for text in HINTS[number - 1][:hints]:
        print(f"提示  {text}")
    if hints < len(HINTS[number - 1]):
        print(f"想看提示时运行  python learn {number}" + " --hint" * (hints + 1))


def preview(scene):
    rows = scene.sample()[:8]
    print("抽样看几条记录，每列是一次观察。")
    print("组别   ", [int(x[0]) for x, _ in rows])
    print("结果   ", [y for _, y in rows], "  1 表示发生，0 表示没有")
    print(f"第 0 组是 {scene.groups[0]}，第 1 组是 {scene.groups[1]}。")


def play(scene):
    rows = Random().sample(scene.test, min(5, len(scene.test)))
    print(f"现在猜 {len(rows)} 次新结果。输入 0 到 1 之间的概率，直接回车退出。")
    errors = []
    for x, y in rows:
        details = [scene.groups[int(x[0])]]
        details.extend(f"{name} = {v:.3g}" for name, v in zip(scene.columns[1:], x[1:]))
        print("   ".join(details))
        while True:
            try:
                raw = input("你猜发生的概率有多大？ ").strip()
                if not raw:
                    return
                p = float(raw)
                if 0 <= p <= 1:
                    break
            except ValueError:
                pass
            except EOFError:
                return
            print("请输入小数，比如 0.7 表示七成。")
        errors.append((p - y) ** 2)
        print(f"结果 {y}  ·  这次的平方误差 {errors[-1]:.3f}")
    print(f"你的平均平方误差是 {sum(errors)/len(errors):.3f}。越小越好。")
    print("每次都猜 0.5，平均平方误差会是 0.250。样本很少，先别急着下结论。")
    print("第 3 关会让你亲手计算这个指标。")


def diagnose(error):
    if isinstance(error, Feedback):
        print(f"\n再试一次  {error}")
    elif isinstance(error, ModuleNotFoundError) and error.name == "torch":
        print("\n第 9 关起才需要 PyTorch。当前 Python 里没有找到它。")
        print(r"本项目已装好时可运行  .\build\ml\Scripts\python.exe learn")
        print("环境准备方法见 learn/README.md。")
    elif isinstance(error, SyntaxError):
        print(f"\n{Path(error.filename or '').name} 第 {error.lineno} 行有语法问题。{error.msg}")
        if error.text:
            print(error.text.strip())
    else:
        frames = traceback.extract_tb(error.__traceback__)
        step = next((item for item in reversed(frames) if Path(item.filename) in STEPS), None)
        if step:
            print(f"\n检查 {Path(step.filename).name} 第 {step.lineno} 行  {step.line}")
        print(f"{type(error).__name__}  {error}")


def check_step(index, work):
    path = STEPS[index - 1]
    name = path.stem.split("_", 1)[1]
    ns = runpy.run_path(str(path))
    if not callable(ns.get(name)):
        raise Feedback(f"找不到函数 {name}。请保留题目中的函数名。")
    if index < 9:
        check_python(index, ns[name])
    else:
        check_torch(index, ns[name])
    work[name] = ns[name]
    settings = {4: ("W", "B"), 8: ("STEPS", "LEARNING_RATE"), 10: ("EPOCHS", "TORCH_LR")}
    for key in settings.get(index, ()):
        value = ns.get(key)
        if not isinstance(value, (int, float)) or not math.isfinite(value):
            raise Feedback(f"请在 {path.name} 里给 {key} 设置一个有限的数值。")
        minimum = 1 if key == "EPOCHS" else 0
        if key in ("STEPS", "EPOCHS") and (not isinstance(value, int) or value < minimum):
            raise Feedback("STEPS 要用非负整数，EPOCHS 要用正整数。")
        if key in ("LEARNING_RATE", "TORCH_LR") and value <= 0:
            raise Feedback("学习率要大于 0。")
        work[key] = value


def practice(scene, number, hints):
    work = {}
    passed = 0
    for index in range(1, (number or len(STEPS)) + 1):
        # If there is a gap, still let the learner run the requested exercise.
        separate = index > passed + 1
        if separate and index != number:
            continue
        try:
            check_step(index, work)
        except Exception as error:
            if number and number > index:
                continue
            if isinstance(error, Pending):
                break
            if index == 9 and not number and isinstance(error, ModuleNotFoundError) and error.name == "torch":
                break
            show_task(index, hints)
            diagnose(error)
            return 1
        if separate:
            print(f"\n第 {number} 关单独检查通过。串起完整实验时，从第 {passed + 1} 关继续。")
            return 0
        passed = index

    if number and number > passed + 1:
        show_task(number, hints)
        print(f"改好函数后保存，再运行  python learn {number}")
        print(f"串起完整实验时，从第 {passed + 1} 关继续。")
        return 0
    if passed:
        print("\n第 1 关检查通过。" if passed == 1 else f"\n第 1 到 {passed} 关检查通过。")
        try:
            show_results(scene, work, passed)
        except Exception as error:
            diagnose(error)
            return 1
    if passed == len(STEPS):
        print("\n全部完成。换个场景做对照，或在 learn/my_scene.py 设计自己的实验。")
    elif number and number == passed:
        print(f"\n下一关  python learn {passed + 1}")
    else:
        show_task(passed + 1, hints)
        if passed == 8:
            print(r"下一阶段需要 PyTorch。环境准备见 learn/README.md。")
            print(r"保存后用项目环境运行  .\build\ml\Scripts\python.exe learn")
        else:
            print("改好函数后保存，再运行  python learn")
    return 0


def main(argv=None):
    if not sys.stdout.isatty() and hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("number", nargs="?", type=int, help="练习编号。省略时从第一道没完成的题继续。")
    parser.add_argument("--scene", choices=("bags", "switches", "eco", "mine"), default="bags",
                        help="抽球、开关、原作觅食或自定义实验")
    parser.add_argument("--seed", type=int, help="换一批验证数据。eco 场景会启动本地模拟。")
    parser.add_argument("--hint", action="count", default=0, help="查看提示，重复一次可多看一条")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--list", action="store_true", help="列出学习路线")
    group.add_argument("--play", action="store_true", help="先玩 5 次概率猜测")
    args = parser.parse_args(argv)
    if args.number is not None and not 1 <= args.number <= len(STEPS):
        parser.error(f"练习编号为 1 到 {len(STEPS)}")
    if args.seed is not None and not 0 <= args.seed < 2**64:
        parser.error("种子应为 0 到 2 的 64 次方减 1 之间的整数。")
    if args.list:
        for i, path in enumerate(STEPS, 1):
            if i in (1, 4, 9):
                print({1: "从观察到概率", 4: "\n手写训练循环", 9: "\n走进 PyTorch"}[i])
            print("  " + task_text(path).splitlines()[0])
        return 0
    try:
        scene = get_scene(args.scene, args.seed)
        print(f"\n概率实验室    {scene.question}")
        preview(scene)
        if args.play:
            play(scene)
            return 0
        return practice(scene, args.number, args.hint)
    except (ValueError, TypeError, OSError, RuntimeError, SyntaxError, ImportError) as error:
        diagnose(error)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
