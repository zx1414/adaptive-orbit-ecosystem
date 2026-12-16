"""03  怎样衡量预测误差

你预测一件事有 80% 的机会发生，实际没发生，误差的平方就是 (0.8 - 0)²。
请计算所有预测的平方误差，再求平均。这个数越小越好。

predictions 和 results 一一对应，非空且等长。
例如 [0.2, 0.8] 和 [0, 1] 的平均平方误差是 0.04。
想一想，先平均再平方，可能会抵消掉什么？
"""


def mse(predictions, results):
    return None


if __name__ == "__main__":
    from _run import check
    check(3)
