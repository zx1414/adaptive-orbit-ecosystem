"""02  条件概率

如果只看其中一组，事情发生的机会会变吗？比如只从 B 袋抽球。

groups 是每次的组别，results 是对应的结果，wanted 是你想看的组。
把属于 wanted 组的结果按原顺序放进新列表，返回这个列表。
例如 groups 为 [0, 1, 1]，results 为 [1, 0, 1]，wanted 为 1，应返回 [0, 1]。

第 1 关的 rate 会接过你的列表，计算这一组的频率。
"""


def select(groups, results, wanted):
    chosen = []
    # 试着逐次查看组别和结果。请在这里补上筛选过程。
    return None


if __name__ == "__main__":
    from _run import check
    check(2)
