"""05  分数变成概率

把任意分数 z 变成 0 到 1 之间的概率。试试 S 形函数 sigmoid。
它的数学定义是 1 / (1 + e 的 -z 次方)。math.exp(t) 表示 e 的 t 次方。

输入 0 得 0.5。输入 2 约得 0.881。输入 -2 呢？
完成后回到第 4 关，改一改 W 和 B，观察验证误差。
"""

import math


def sigmoid(z):
    return None


if __name__ == "__main__":
    from _run import check
    check(5)
