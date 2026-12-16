# 算法研究与模型接口

使用 Python 可以逐步驱动游戏使用的模拟内核。训练环境按个体 ID 返回观测和结算，实验脚本可以实现任意策略与奖励。游戏菜单可运行导出的 24 输入、2 输出线性模型。

**第一次学训练网络**　先看 ZIP 或源码里的 [11 个渐进练习](../learn/README.md)，在解压后的目录或源码根目录运行 `python learn`。前 8 关只依赖 Python 标准库。下面的示例可以留到想把网络接到游戏时再读。

## 训练示例

需要 Python 3.10+，示例使用标准库。在免安装包的解压目录运行下列命令，从源码构建时将 `--exe` 改为 `build/agentsim.exe`。

```powershell
python tools/train_navigation.py --exe .\agentsim.exe --mod nutrient_diffusion --output models/nearest_food.txt
```

重启游戏，选择「养分扩散」和 `nearest_food`。示例用最近食物方向监督训练一个线性层。批跑时可使用 `--policy model.nearest_food` 选择同一个模型。

模型为 UTF-8 文本，首行为 `perceptron 2 24`，其后两行分别是对应输出的偏置与 24 个权重。可用 `tools/agentsim_env.py` 中的 `export_perceptron()` 导出。名称取文件名，规则与场景 ID 相同，目录为 `models/`。开启新局时解析出的权重会随存档保存。

推理先计算两个线性输出，分别截取到 [-1, 1]，然后把非零方向向量归一化。原始输出之和大于零时冲刺意愿为 0.5，其余情况为 0。使用孢子规则时，模型适配器会在最近食物进入约 85% 摄食半径后请求停下。

## 用自己的算法驱动环境

把实验脚本放进 `tools/`，或将其加入 Python 模块搜索路径。

```python
from agentsim_env import AgentSimEnv

with AgentSimEnv("agentsim.exe") as env:
    frame = env.reset(42, "nutrient_diffusion", ticks=300, audit=True)
    while not (frame["terminated"] or frame["truncated"]):
        if not frame["audit_ok"]:
            raise RuntimeError("Simulation audit failed")
        actions = {}
        for agent in frame["observations"]:
            if agent["food_ids"][0] is None:
                actions[agent["id"]] = (1.0, 0.0, 0.35, 0.0)
                continue
            close = agent["food_distances"][0] <= 0.85 * agent["bite_radius"]
            actions[agent["id"]] = (*agent["sensors"][:2], 0.0 if close else 0.65, 0.0)
        frame = env.step(actions)
```

- `reset(seed, scenario, ticks=…, nuclei=…, cyano=…, audit=…)` 启动一个独立回合。
- `observations` 是同一帧快照。每项包含字符串 `id`、核的能量、24 维 `sensors`、前三个食物通道的 `food_ids`、世界单位距离 `food_distances`、是否为孢子的 `food_is_spore`，以及摄食半径 `bite_radius`。没有对应目标时 ID 为 `null`。
- `step({id: (dx, dy, speed, boost)})` 提交导航动作。方向分量在 -1 至 1，速度比例和冲刺意愿在 0 至 1。省略的个体使用空动作。
- `outcomes` 报告上一帧个体的能量前后值、实际摄食组织量、吸收能量和存活状态。新生个体由 `birth_ids` 给出。
- `world` 分别报告核、成熟节点和孢子数，也提供总能量、养分、残骸与累计能量账。核种群灭绝时 `terminated` 为真，达到帧上限时 `truncated` 为真。

可以根据结算结果选择奖励，也可保持动作不变做场景对照。建议固定种子、初始数量、场景和帧数，随后跨多个种子比较。自定义 C++ 策略可在构造 `Simulation` 时注入 `IDecisionPolicy`。 [数据与时序](ARCHITECTURE.md)

## 批量采样，供后续训练使用

批量采样需要 3.3.0 或更新的程序。下面的命令以源码根目录为例。如果使用解压后的 ZIP，请将 Python 代码中的 `build/agentsim.exe` 换成 `agentsim.exe`，运行测速和训练脚本时追加 `--exe .\agentsim.exe`。已有 `build/ml` 环境时直接用其中的 Python，首次配置才需运行以下两行。

```powershell
python -m venv build/ml
.\build\ml\Scripts\python.exe -m pip install numpy torch
```

`AgentSimBatchEnv` 只需要 NumPy。它和逐行接口共享同一套 `reset` 参数、模拟内核与时间步进，启动时选择 `--research-binary`。在项目根目录运行的 Python 脚本中可以这样收集一步数据。

```python
import numpy as np
from tools.agentsim_batch import AgentSimBatchEnv

with AgentSimBatchEnv("build/agentsim.exe") as env:
    before = env.reset(42, ticks=300, nuclei=12, cyano=48, audit=True)
    x = before.sensors
    actions = np.zeros((len(x), 4), dtype=np.float32)
    actions[:, 0] = 1.0
    actions[:, 2] = 0.35
    after = env.step(actions)
    assert after.audit_ok
    assert np.array_equal(after.outcomes["id"], before.ids)
    print(x.shape, after.outcomes["energy_absorbed"].sum())
```

| 字段 | 怎样读取 |
| --- | --- |
| `before.ids` 和 `before.sensors` | 活核 ID 是 `uint64`。感知是形状 `[N, 24]` 的连续 `float32` 副本，可以交给 `torch.from_numpy` |
| `before.observations` | 保留原始双精度能量、感知和距离。食物 ID 为 0 表示缺失 |
| `actions` | 按当前行顺序提交完整的 `[N, 4]` 数组，列为方向 x、方向 y、速度比例、冲刺意愿。取值范围与逐行接口相同 |
| `after.outcomes` | 与刚提交的动作逐行对齐，包含刚死亡的核。第一帧为空 |
| `after.next_indices` | 上一帧每一行在新观测中的下标。死亡的行为 -1，索引前先用 `>= 0` 过滤 |
| `after.birth_ids` | 本步出生的核，附在幸存者之后。它们还没有上一步动作 |

在 `terminated`（灭绝）、`truncated`（到达帧数上限）或 `audit_ok` 为假时停止提交动作。达到帧数上限时，批量接口保留最后一次观测，JSON v1 为兼容旧脚本仍返回空观测。

使用 `python tools/benchmark_research.py` 可在安装 NumPy 的环境中比较两种接口。它会预热一次，默认计时五次，计入启动、输入转换和模拟步进，核对最终状态、步数和审计结果。可追加 `--baseline-exe 路径` 对比保留的旧版程序。采样吞吐量不包含模型训练。

## 可选参考，模仿觅食策略

[train_torch.py](../tools/train_torch.py) 是一个独立的完整示例，练习不会导入它。它用可见食物时的 24 维感知、三个相对距离、三个孢子标记，学习规则策略给出的方向和速度。看不到食物时各策略使用相同的巡游动作。训练世界与评估世界按种子分开，默认在 CPU 上运行。

```powershell
.\build\ml\Scripts\python.exe tools/train_torch.py --output build/navigation.pt
.\build\ml\Scripts\python.exe tools/train_torch.py --eval-only --output build/navigation.pt --eval-seeds 201 202 203
```

第一条命令训练并重载权重，再在新世界比较巡游、规则策略和模型。第二条命令只读取权重，更新同名的 `.json` 报告。报告记录训练误差、参数、种子和各回合的吸收能量、存活数量等。模仿动作的误差和实际生存表现需要分别看。这里的 `.pt` 用于 Python 环境，游戏菜单仍使用上面的线性文本格式。

## 源码自检

```powershell
python -S tests/python/test_learning.py
powershell -NoProfile -ExecutionPolicy Bypass -File tools/check.ps1 -ResearchPython .\build\ml\Scripts\python.exe
```

第一条用标准库验证学习入口，跳过可选的张量检查。第二条构建源码并运行原有检查，还会核对随附数据、两种接口的结果与新生和死亡个体的行号，装有 PyTorch 时额外验证训练与重载。测试使用临时文件，不覆盖练习和参考权重。

## 感知向量 v1

| 下标 | 含义 |
| --- | --- |
| 0–5 | 按距离取前三个食物候选的相对方向，x、y 交替排列 |
| 6–8 | 同一批候选的归一化接近度 |
| 9 | 最近食物的归一化距离 |
| 10–12 | 自身速度的 x、y 分量和大小，均除以 `1 + speed` |
| 13 | 到最近坐标卷绕缝的归一化距离 |
| 14–15 | 读通道噪声幅度、保留值 0 |
| 16–17 | 温度失真度、归一化温度采样 |
| 18–20 | 最近邻核的归一化距离、单位方向 x 与 y |
| 21 | 核自身能量占容量的比例 |
| 22–23 | 可施力球数量除以 8、最近可施力球的归一化距离 |

食物候选的缺失槽用 `food_ids` 中的 `null` 标识。距离和方向可能带感知噪声。缺少邻核时对应三个值为 `[1, 0, 0]`。缺少可施力球时末两维为 `[0, 1]`。
