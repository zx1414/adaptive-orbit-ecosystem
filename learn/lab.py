"""把已完成的小函数串起来。训练时不传入验证集，展示时再统一比较。"""

from __future__ import annotations

import math

from checks import Feedback


def probability(value):
    p = float(value)
    if not 0 <= p <= 1:
        raise Feedback(f"概率应该在 0 和 1 之间，刚才得到了 {p}。")
    return p


def show_results(scene, work, level):
    if not level:
        return
    # The first feature is always the binary group. Later, PyTorch gets all columns.
    group = [int(x[0]) for x, _ in scene.train]
    y = [result for _, result in scene.train]
    rate = work["rate"]
    overall = probability(rate(y))
    print(f"\n你的实验  ·  {len(y)} 条训练记录")
    print(f"总频率  {overall:.1%}")
    if level < 2:
        sample = [result for _, result in scene.sample()]
        for count in (8, 40):
            if count < len(y):
                print(f"只看抽样的前 {count} 条  {probability(rate(sample[:count])):.1%}")
        print("换一批记录，频率也会变化。如果只看其中一组呢？")
        return
    by_group = []
    for g, name in enumerate(scene.groups):
        selected = work["select"](group, y, g)
        p = probability(rate(selected))
        by_group.append(p)
        print(f"{name}  {p:6.1%}  {'#' * round(24 * p)}  ({len(selected)} 次)")
    if level < 3:
        return

    mse = work["mse"]
    print(f"\n平均平方误差越小越好  ·  验证用另 {len(scene.test)} 条记录")
    print("预测方法                 训练       验证")

    def compare(name, train_probs, test_probs):
        train_error = mse(train_probs, y)
        test_error = mse(test_probs, [r for _, r in scene.test])
        print(f"{name}    {train_error:9.5f}  {test_error:9.5f}")

    def compare_groups(name, probabilities):
        compare(name, [probabilities[g] for g in group],
                [probabilities[int(x[0])] for x, _ in scene.test])

    compare_groups("总是猜总频率    ", [overall, overall])
    compare_groups("按组猜频率      ", by_group)
    if level < 4:
        return
    w, b = work["W"], work["B"]
    score = work["score"]
    if level == 4:
        print(f"\n两组的原始分数为 {score(0, w, b):.3f} 和 {score(1, w, b):.3f}。")
        return

    def predictions(weight, bias):
        return [probability(work["sigmoid"](score(g, weight, bias))) for g in (0, 1)]

    def loss(weight, bias):
        p = predictions(weight, bias)
        return mse([p[g] for g in group], y)

    compare_groups("你设定的参数    ", predictions(w, b))
    if level == 5:
        print("两组的预测概率为", " 和 ".join(f"{p:.1%}" for p in predictions(w, b)))
        return

    snapshots = []

    def gradients(weight, bias):
        # Hold one parameter fixed while measuring the other one's slope.
        if level == 8:
            snapshots.append((weight, bias))
        dw = work["slope"](lambda v: loss(v, bias), weight, 0.001)
        db = work["slope"](lambda v: loss(weight, v), bias, 0.001)
        return dw, db

    dw, db = gradients(w, b)
    if level == 6:
        print("\n一次只动一个参数，比较训练误差。")
        print("参数    减少 0.001      原值       增加 0.001     你算的坡度")
        for name, left, right, slope in [
            ("w", loss(w - 0.001, b), loss(w + 0.001, b), dw),
            ("b", loss(w, b - 0.001), loss(w, b + 0.001), db),
        ]:
            print(f" {name}      {left:.7f}    {loss(w, b):.7f}    {right:.7f}      {slope:+.5f}")
        print("要让误差变小，w 和 b 分别该往哪边调？")
        return
    update = work["update"]
    lr = work.get("LEARNING_RATE", 1.0)
    first = update(w, dw, lr), update(b, db, lr)
    compare_groups("只调了一次      ", predictions(*first))
    if level < 8:
        print(f"\nw 从 {w:.4f} 调到 {first[0]:.4f}，b 从 {b:.4f} 调到 {first[1]:.4f}。")
        return
    snapshots.clear()
    fitted = work["fit"](w, b, gradients, update, work["STEPS"], lr)
    compare_groups("你的训练循环    ", predictions(*fitted))
    if level == 8:
        snapshots.append(fitted)
        print("\n轮数        w         b       训练误差")
        for i, (weight, bias) in enumerate(snapshots):
            if i in (0, 1, 10, 40, len(snapshots) - 1):
                print(f"{i:4}  {weight:8.4f}  {bias:8.4f}     {loss(weight, bias):.5f}")
    print(f"\n学习率 {lr}，{work['STEPS']} 轮后  w = {fitted[0]:.4f}，b = {fitted[1]:.4f}")
    for name, p in zip(scene.groups, predictions(*fitted)):
        print(f"{name}  训练后预测 {p:.1%}")
    if level >= 9:
        tensor_experiment(scene, work, level, compare)


def tensor_experiment(scene, work, level, compare):
    import torch
    from torch import nn

    torch.manual_seed(42)
    train_x = torch.tensor([x for x, _ in scene.train], dtype=torch.float32)
    train_y = torch.tensor([[y] for _, y in scene.train], dtype=torch.float32)
    test_x = torch.tensor([x for x, _ in scene.test], dtype=torch.float32)
    width = train_x.shape[1]
    print(f"\n批量输入 {list(train_x.shape)}  ·  {'、'.join(scene.columns)}")

    class LinearProbability(nn.Module):
        def __init__(self):
            super().__init__()
            self.w = nn.Parameter(torch.zeros(width, 1))
            self.b = nn.Parameter(torch.zeros(1))

        def forward(self, inputs):
            return work["batch"](inputs, self.w, self.b)

    linear = LinearProbability()
    if level == 9:
        with torch.no_grad():
            print("参数全为 0 时，前四个预测是", linear(train_x[:4]).flatten().tolist())
        return

    epochs = work["EPOCHS"]
    print(f"用 Adam 调整参数，学习率 {work['TORCH_LR']}，共 {epochs} 轮。")
    print("预测方法                 训练       验证")

    def evaluate(name, model):
        torch.manual_seed(42)
        optimizer = torch.optim.Adam(model.parameters(), lr=work["TORCH_LR"])
        checkpoints = []
        model.train()
        for epoch in range(1, epochs + 1):
            value = float(work["train_step"](model, optimizer, train_x, train_y))
            if not math.isfinite(value):
                raise Feedback("训练误差不是有限数，请检查学习率、输入和损失。")
            if epoch in (1, 10, 40, epochs):
                checkpoints.append(f"第 {epoch} 轮 {value:.4f}")
        model.eval()
        with torch.no_grad():
            test_probs = model(test_x).flatten().tolist()
            compare(name, model(train_x).flatten().tolist(), test_probs)
        print("  更新前的训练误差  " + " → ".join(checkpoints))
        return test_probs

    simple = evaluate("单层模型        ", linear)
    if level == 11:
        hidden = evaluate("带隐藏层的模型  ", work["build_model"](width))
        print("\n看几条验证记录，两个模型各猜了多大概率？")
        shown = set()
        for (features, actual), a, b in zip(scene.test, simple, hidden):
            row = tuple(features)
            if row in shown:
                continue
            shown.add(row)
            values = ", ".join(f"{v:.3g}" for v in row)
            print(f"[{values}]  单层 {a:.1%}  隐藏层 {b:.1%}  实际 {actual}")
            if len(shown) == 4:
                break
