"""11  搭出第一个有隐藏层的网络

请返回一个 PyTorch 网络。输入是每行 input_size 个特征，输出每行一个概率。
先把输入变成一组中间值，做一次非线性变换，再合成一个分数并转成概率。
至少用两层 nn.Linear，中间可以试试 nn.Tanh 或 nn.ReLU。
最后一层用 nn.Sigmoid。第 10 关的训练函数会直接拿来训练这个网络。

试试 python learn 11 --scene switches。只看一个开关，能判断灯会不会亮吗？
"""


def build_model(input_size):
    from torch import nn

    return None


if __name__ == "__main__":
    from _run import check
    check(11)
