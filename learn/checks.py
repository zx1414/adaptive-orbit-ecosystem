"""Small counterexamples give immediate feedback without filling in an exercise."""

from __future__ import annotations

import math


class Pending(Exception):
    """The exercise still returns None."""


class Feedback(Exception):
    """An expected learning error, suitable for display without a traceback."""


def answer(value):
    if value is None:
        raise Pending
    return value


def close(actual, expected, example, tolerance=1e-6):
    value = answer(actual)
    try:
        correct = not isinstance(value, (bool, str)) and math.isclose(
            float(value), expected, abs_tol=tolerance, rel_tol=tolerance)
    except (TypeError, ValueError):
        correct = False
    if not correct:
        raise Feedback(f"{example}\n期望约为 {expected:.6g}，你返回了 {value!r}。")


def check_python(number, fn):
    if number == 1:
        for ys, expected in [([1, 0, 1, 1], 0.75), ([0, 0, 1, 0, 0], 0.2), ([0], 0), ([1, 1], 1)]:
            close(fn(ys), expected, f"观察结果为 {ys}。请用小数表示比例。")
    elif number == 2:
        for group, expected in [(1, [0, 1, 1]), (0, [1, 0])]:
            value = answer(fn([0, 1, 1, 0, 1], [1, 0, 1, 0, 1], group))
            if value != expected:
                raise Feedback(f"组别 [0, 1, 1, 0, 1]，结果 [1, 0, 1, 0, 1]。\n"
                               f"只保留第 {group} 组，应得到 {expected}，你返回了 {value!r}。")
    elif number == 3:
        for p, y, expected in [([0.2, 0.8], [0, 1], 0.04), ([1, 1, 0], [1, 0, 0], 1/3),
                               ([0, 1], [0, 1], 0)]:
            close(fn(p, y), expected, f"预测为 {p}，实际为 {y}。")
    elif number == 4:
        for args, expected in [((0, 3, -1), -1), ((1, 3, -1), 2), ((1, -2, 0.5), -1.5)]:
            close(fn(*args), expected, f"score{args}")
    elif number == 5:
        for z, expected in [(0, 0.5), (2, 0.880797078), (-2, 0.119202922), (10, 0.999954602)]:
            close(fn(z), expected, f"sigmoid({z})")
    elif number == 6:
        close(fn(lambda x: x*x, 2.0, 0.1), 4.0, "f(x) = x²，在 2 附近各取 0.1。")
        close(fn(lambda x: 5 - 3*x, 4.0, 0.01), -3.0, "f(x) = 5 - 3x，是一条向下的直线。")
        close(fn(lambda x: x*x, 0.0, 0.01), 0.0, "f(x) = x²，在最低点附近。")
    elif number == 7:
        for args, expected in [((5, 2, 0.1), 4.8), ((0, -3, 0.5), 1.5), ((2, 0, 0.1), 2)]:
            close(fn(*args), expected, f"update{args}")
    elif number == 8:
        # A tiny convex task with a known result. Verify that the student's
        # loop uses the supplied gradients and update function at every step.
        for steps, expected in [(0, (0, 2)), (1, (1, 0)), (3, (1.75, -1.5))]:
            calls = []
            changes = []

            def gradients(w, b):
                calls.append((w, b))
                return w - 2, b + 2

            def update(value, slope, learning_rate):
                changes.append(value)
                return value - learning_rate * slope

            w, b = answer(fn(0, 2, gradients, update, steps, 0.5))
            if len(calls) != steps:
                raise Feedback(f"应当计算 {steps} 次坡度，这次计算了 {len(calls)} 次。")
            if len(changes) != 2 * steps:
                raise Feedback("每一轮都要用传进来的 update 分别更新 w 和 b。")
            close(w, expected[0], f"从 (0, 2) 开始，练习坡度 (w - 2, b + 2)，走 {steps} 步后的 w。")
            close(b, expected[1], f"同样走 {steps} 步后的 b。")


def check_torch(number, fn):
    import torch
    from torch import nn

    torch.manual_seed(42)
    torch.set_num_threads(1)
    if number == 9:
        x = torch.tensor([[1.0, 0], [0, 1], [1, 1]])
        w = torch.tensor([[2.0], [-2.0]], requires_grad=True)
        b = torch.tensor([1.0], requires_grad=True)
        p = answer(fn(x, w, b))
        if not torch.is_tensor(p) or p.shape != (3, 1):
            raise Feedback("3 条记录各有 2 列，每条需要一个预测，请返回形状 [3, 1] 的张量。")
        for predicted, expected in zip(p.detach().flatten(), [0.95257413, 0.26894142, 0.73105858]):
            close(predicted, expected, "输入为 [[1, 0], [0, 1], [1, 1]]，权重为 [[2], [-2]]，偏置为 1。")
        if not p.requires_grad:
            raise Feedback("结果和参数之间的计算断开了。请直接对张量进行运算。")
        grads = torch.autograd.grad(p.sum(), (w, b), allow_unused=True)
        if any(g is None or not torch.isfinite(g).all() for g in grads):
            raise Feedback("请让 w 和 b 都参与计算，并保留梯度。")
    elif number == 10:
        model = nn.Sequential(nn.Linear(1, 1, bias=False), nn.Sigmoid())
        nn.init.zeros_(model[0].weight)
        opt = torch.optim.SGD(model.parameters(), lr=0.4)
        x = torch.tensor([[1.0], [1.0]])
        for y, before, after in [(1.0, 0.25, 0.1), (0.0, 0.27560315, -0.00473378)]:
            loss = fn(model, opt, x, torch.full_like(x, y))
            if torch.is_tensor(loss):
                raise Feedback("请用 .item() 把这次的误差转成普通数值再返回。")
            close(loss, before, f"两条相同的记录，实际结果都是 {y}，检查更新前的平均平方误差。")
            close(model[0].weight.item(), after, "更新后的权重不对。检查清空旧坡度和更新参数的顺序。")
    else:
        for width in (1, 4):
            net = answer(fn(width))
            if not isinstance(net, nn.Module):
                raise Feedback("请返回网络本身，类型应当是 torch.nn.Module。")
            layers = list(net.modules())
            if sum(isinstance(layer, nn.Linear) for layer in layers) < 2:
                raise Feedback("最少需要两层线性变换，在它们之间加上非线性激活函数。")
            if isinstance(net, nn.Sequential):
                positions = [i for i, layer in enumerate(net) if isinstance(layer, nn.Linear)]
                if len(positions) >= 2 and all(isinstance(net[i], (nn.Linear, nn.Identity))
                                               for i in range(positions[0], positions[-1])):
                    raise Feedback("连续的线性层可以合并为一层。试着在两层之间加入非线性激活函数。")
            out = net(torch.randn(5, width))
            if out.shape != (5, 1) or not ((out >= 0) & (out <= 1)).all():
                raise Feedback("每条记录需要一个 0 到 1 之间的数，请检查输出形状和最后的激活函数。")
            if not out.requires_grad:
                raise Feedback("预测要能传回梯度，检查有没有把输出转成普通数字。")
