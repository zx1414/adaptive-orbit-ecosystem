"""10  让 PyTorch 算坡度

写一轮训练。model(x) 使用你上一关的批量预测，y 是真实结果。
optimizer 管理模型参数。先清掉旧坡度，预测，算平均平方误差，
让 PyTorch 反向计算坡度，再让 optimizer 更新参数。
返回这次更新前的误差数值，用 loss.item() 取出。

会用到 optimizer.zero_grad()、loss.backward() 和 optimizer.step()。
你已经在第 6 到 8 关手动做过这些事了。

函数只做一步。外面的实验会重复 EPOCHS 轮，每轮看一遍全部训练记录。
通过后试着改变轮数或学习率 TORCH_LR，观察误差变化。
"""

EPOCHS = 160
TORCH_LR = 0.03


def train_step(model, optimizer, x, y):
    return None


if __name__ == "__main__":
    from _run import check
    check(10)
