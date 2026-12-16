"""08  亲手写第一个训练循环

用前几关拼出一个能学习的概率模型。w 和 b 是第 4 关的两个参数。
调用 gradients(w, b) 会得到两个坡度 dw 和 db，背后用的是你第 6 关的函数。
update 是你第 7 关写的函数。每轮先求两个坡度，再分别更新 w 和 b。

重复 steps 轮，返回 (w, b)。尝试改一改下面的轮数和学习率。
观察训练误差和验证误差，它们是否总是一起下降？
"""

STEPS = 80
LEARNING_RATE = 1.0


def fit(w, b, gradients, update, steps, learning_rate):
    # 在这里写循环。每轮只调用一次 gradients。
    return None


if __name__ == "__main__":
    from _run import check
    check(8)
