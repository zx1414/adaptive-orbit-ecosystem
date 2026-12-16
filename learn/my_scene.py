"""选做。把这里换成自己的小游戏，用 python learn --scene mine 运行。"""

from random import Random

question = "投两枚骰子，点数之和会超过 7 吗？"
groups = ("第一枚小", "第一枚大")
columns = ("第一枚是否大于 3", "第一枚点数除以 6")


def draw(seed):
    rng = Random(seed)
    rows = []
    for _ in range(240):
        first = rng.randint(1, 6)
        second = rng.randint(1, 6)
        # 做预测时只能看见第一枚，第二枚只参与最后的判定。
        features = (int(first > 3), first / 6)
        result = int(first + second > 7)
        rows.append((features, result))
    return rows
