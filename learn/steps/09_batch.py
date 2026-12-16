"""09  用 PyTorch 一次预测很多行

前面一次处理一个 x。现在把 N 条记录排成 N 行，每行有 D 个特征。
x 的形状为 [N, D]，权重 w 为 [D, 1]，偏置 b 为一个数。
每行的分数是特征和权重逐个相乘再相加，最后加上 b。
用 torch.sigmoid 把分数变成概率。请返回形状为 [N, 1] 的张量。

这是第 4、5 关的批量版本。保持张量的计算过程，下一关会用它自动求坡度。
"""


def batch(x, w, b):
    import torch

    return None


if __name__ == "__main__":
    from _run import check
    check(9)
