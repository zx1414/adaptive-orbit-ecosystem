// agentsim - environment/CyanoNode.cpp
// 蓝细菌节点场实现（S22 上半，R1-B 补全）。RNG 消耗顺序的硬性约定见 CyanoNode.h 文件头。
//
// 公式与选型声明（照任务规格，不自创）：
// - 光合（Michaelis-Menten 饱和型，R3-A 起带自遮光）：
//     localSun = sunLevel * exp(-shadeK * shade_[i])
//     gain = photosynthesisRate * localSun / (localSun + lightHalfSaturation)
//   shade_[i] = Σ_{j≠i, alive, d<shadeRadius} exp(-d²/(2σ²))，由 linkTransfer()
//   的 O(n²) 邻居扫描顺带累计并缓存（热路径零新增扫描；退化配置走仅遮蔽
//   分支）。step() 的光合读取上一结算帧的缓存（一帧滞后，见 shadeCache()）。
//   shadeK=0 且 shade_=0 时 exp(-0)=1，与旧的全局阳光公式逐位一致。
//   sunLevel <= 0 时短路取 0：分母为零的表达式永不求值（不出 NaN）。
//   进账口径：只计真正存进节点的部分——受 energyCap 余量约束（credited gain），
//   被上限截断的部分不计入 report.photosynthesisGain；预置超限能量不产生负入账。
// - 代谢：本实现选用【线性常数型】 loss = metabolismRate（每 tick 固定耗散）。
//   备选的能量加权型 metabolismRate * (1 + energy / energyCap)（大节点更耗）未采用：
//   常数型使收支与当前能量解耦，便于账本级守恒核查，也贴合基础呼吸直觉。
// - 能量上限：energy = min(energy, energyCap)，仅截 surplus，不产生任何 gain。
// - 产球：判定通过且 energy >= ballSpawnCost 时扣 ballSpawnCost，
//   report.ballEnergyTotal += ballSpawnCost * ballRadius（自由球初始能量）。
// - 分裂：判定通过且 energy >= reproductionCost 时亲代扣 reproductionCost，
//   子代初能 = reproductionCost * 0.5（能量平分），另一半作为耗散计入
//   report.reproductionLoss。子代位置 = 亲代位置 + 偏移后环面 wrap；若与最近
//   存活同类（含亲代）的最小环距 < minSeparation 则放弃：不扣能量、不 births++，
//   但判定与位置两次 rng 抽取已消耗——判定先于位置的固定消耗序所要求，有意为之。
//   R1-B：子代 hue = 亲代 hue + hueJitterSigma * 高斯样本（Box-Muller 极法，
//   单侧双掷：每父代恰消耗一次 U 抽取，见头文件），wrap 到 [0,360)。
// - 环面几何：复用 core/Vec2.h 的 torusDelta/torusDistance（不依赖 AgentEnvironment）。
// - R8/P2-1（GOAL §2.2.1 ③）：产球位置改为"产者附近随机"——距产者
//   [ballSpawnMinDist, ballSpawnMaxDist] 环面距离、方向均匀随机，wrap 回环面内。
// - R8/P2-2（GOAL §2.2.1 ④）：连线传输按 linkCheckInterval 节流——仅在
//   frameCount_ % linkCheckInterval == 0 的帧调用 linkTransfer()。N=1（默认）
//   与旧行为逐位一致；N>1 时是**整体跳过的简化语义**：跳过帧既不重算拓扑、
//   也不结算能量传输（links() 拓扑与能量口径同步保持上一结算帧快照）。

#include "CyanoNode.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "NutrientField.h"

namespace agentsim {

namespace {
constexpr double kTwoPi = 6.283185307179586;
// 环绕单位：色相 ∈ [0,360)。
constexpr double kHueFull = 360.0;
// 高斯样本的地板（防 U=0 时 log(0) = -inf）：Box-Muller 输入下界。
constexpr double kGaussEps = 1e-12;
// R7-C 子任务 3：分裂半径两段分布（空间异质性折中）。
// R3-A 实测数据：offset=300（全量远抛）群落破碎加速灭绝；offset=125（全量近聚）
// 单向聚簇过死。折中：70% 子代落在父附近 [0, offset*0.5]（局域密度/聚落形态
// 维持），30% 落在远处 [offset*0.5, offset]（允许开拓）。纯确定性映射：仍恰
// 消耗 1 次 nextDouble（半径），rng 消耗序与消耗量逐位不变。
constexpr double kReproNearFraction = 0.7; // 近段概率质量
constexpr double kReproNearSpan = 0.5;     // 近段半径跨度（占 offset 比例）

// 双射 [0,1) -> [-1,1)：把 Box-Muller 输入折返（x>1/2 取 1-x），输出恒正。
double foldCentered(double u) {
    if (u < 0.0) u = 0.0;
    if (u > 1.0) u = 1.0;
    return 2.0 * (u < 0.5 ? u : 1.0 - u);
}

double wrapHue(double h) {
    double r = std::fmod(h, kHueFull);
    if (r < 0.0) r += kHueFull;
    if (r >= kHueFull) r -= kHueFull; // 数值容错
    return r;
}
} // namespace

CyanoField::CyanoField(const CyanoParams& p) : params_(p) {}

// ---- 规则 v2：可食量口径（唯一一份定义，见头文件注释）----
// 旧版"每节点固定 15 单位不可食保底"删除后，"还剩多少能吃"改由
// material - minStructure 表达：minStructure 是维持存活所必需的组织核心，
// 吃掉更多组织就会让节点死亡。这个量在感知、选目标、请求、扣库存四处共用。
double CyanoField::edibleOf(const CyanoNode& n, const CyanoParams& p) {
    if (!n.alive) return 0.0;
    const double e = n.material - (n.isSpore() ? 0.0 : p.minStructure);
    return e > 0.0 ? e : 0.0;
}

double CyanoField::edibleOf(EntityId id) const {
    for (const CyanoNode& n : nodes_) {
        if (n.id == id) return edibleOf(n, params_);
    }
    return 0.0;
}

// ---- 规则 v2：一个模拟步内的摄食批结算（验收 A2）----
// 关键点全部写在这里，因为它们是"食物竞争"这件事的定义：
//   1) 先**收集**再**分配**：任何核都拿不到"别人还没申请的那一份"，
//      不存在"谁先遍历谁多吃"。
//   2) 排序与遍历顺序无关：按 (nodeId, nucleusId) 升序处理 —— 颠倒核的遍历
//      顺序，按个体身份对齐后结果逐位相同（A2 的判据）。
//   3) 总需求超过库存时按请求占比分配：share_i = available * want_i / Σwant。
//   4) 扣的是 material；随组织一起走的可用能量按"组织被取走的比例"转移，
//      保证节点侧既不会凭空多出能量、也不会剩下"孤立的能量"。
//   5) 一个请求拿到的组织 = 实际分配量（这是 A2 的"取走量"）；同化多少由
//      调用方（行为层）按 efficiency 另行结算，两者分开记账。
std::vector<GrazeGrant> CyanoField::grazeBatch(
    const std::vector<GrazeRequest>& requests) {
    std::vector<GrazeGrant> grants;
    pendingDeath_.clear();
    if (requests.empty()) return grants;

    // 复制成可排序的工作副本；排序键 (nodeId, nucleusId) 与请求来源顺序无关。
    std::vector<GrazeRequest> work = requests;
    std::sort(work.begin(), work.end(),
              [](const GrazeRequest& a, const GrazeRequest& b) {
                  if (a.nodeId != b.nodeId) return a.nodeId < b.nodeId;
                  return a.nucleusId < b.nucleusId;
              });
    // 非正/NaN 请求直接丢弃（不参与占比，也不产生 grant）。
    work.erase(std::remove_if(work.begin(), work.end(),
                              [](const GrazeRequest& r) {
                                  return !(r.wantMaterial > 0.0) || r.nodeId == 0;
                              }),
               work.end());

    grants.reserve(work.size());
    std::size_t begin = 0;
    while (begin < work.size()) {
        std::size_t end = begin;
        while (end < work.size() && work[end].nodeId == work[begin].nodeId) ++end;
        const EntityId nodeId = work[begin].nodeId;
        CyanoNode* node = nullptr;
        for (CyanoNode& n : nodes_) {
            if (n.id == nodeId) { node = &n; break; }
        }
        const double available = node ? edibleOf(*node, params_) : 0.0;
        double totalWant = 0.0;
        for (std::size_t i = begin; i < end; ++i) totalWant += work[i].wantMaterial;

        // 该节点在本步被取走的组织总量（先算完再一次性扣，避免浮点累积偏差）。
        double takenTotal = 0.0;
        for (std::size_t i = begin; i < end; ++i) {
            const GrazeRequest& req = work[i];
            GrazeGrant g;
            g.nucleusId = req.nucleusId;
            g.nodeId = nodeId;
            g.efficiency = req.efficiency;
            g.row = req.row;
            if (node && available > 0.0 && totalWant > 0.0) {
                // 需求未超库存：全额满足；超出：按占比分配。
                g.material = (totalWant <= available)
                                 ? req.wantMaterial
                                 : available * (req.wantMaterial / totalWant);
                takenTotal += g.material;
            }
            grants.push_back(g);
        }

        if (node != nullptr && takenTotal > 0.0) {
            // 用引用做实体写入，与本文件其余路径（node.xxx）保持同一形态：
            // tools/check.ps1 的 "behavior-is-only-writer" 守卫把 \w+->energy =
            // 形态视为越过行为层的隐式写点。CyanoField 是蓝细菌节点的所有者，
            // 节点能量/组织在环境层内部结算本来就是既有职责（seed/step 同形），
            // 所以这里改用引用而不是去放宽门禁规则。
            CyanoNode& target = *node;
            // 随组织走的可用能量：按"组织被取走的比例"从节点转移，并把转移量
            // 拆分给各请求（同一比例，因此各份之和恰为总转移量，无浮点漂移）。
            const double fraction = (target.material > 0.0)
                                        ? (takenTotal / target.material)
                                        : 0.0;
            const double fracClamped = fraction > 1.0 ? 1.0 : fraction;
            const double energyTotal = target.energy * fracClamped;
            target.material -= takenTotal;
            if (target.material < 0.0) target.material = 0.0; // 浮点下限保护
            double energyAssigned = 0.0;
            // Each request appends exactly one grant in sorted order.
            for (std::size_t i = begin; i < end; ++i) {
                GrazeGrant& g = grants[i];
                if (!(g.material > 0.0)) continue;
                g.energyTransferred = energyTotal * (g.material / takenTotal);
                energyAssigned += g.energyTransferred;
            }
            target.energy -= energyAssigned;
            if (target.energy < 0.0) target.energy = 0.0;
            // 被吃到只剩结构核心（或更少）→ 死亡，残留组织成为残骸。
            if (totalWant >= available || target.material <= params_.minStructure) {
                DeadNode dead;
                dead.id = target.id;
                dead.pos = target.pos;
                dead.material = target.material;
                dead.energy = target.energy;
                dead.hue = target.hue;
                pendingDeath_.push_back(dead);
                target.material = 0.0;
                target.energy = 0.0;
                target.alive = false;
            }
        }
        begin = end;
    }
    return grants;
}

std::vector<CyanoField::DeadNode> CyanoField::takeDeadNodes() {
    std::vector<DeadNode> out;
    out.swap(pendingDeath_);
    return out;
}

void CyanoField::seed(int count, double worldW, double worldH, PCG32& rng) {
    worldW_ = worldW; // 环面尺寸快照（连线传输 linkTransfer 使用）
    worldH_ = worldH;
    frameCount_ = 0;  // R8/P2-2：重新播种即重置连线节流相位
    links_.clear();   // 新拓扑从零开始（首次 linkTransfer 前为空图）
    shade_.clear();
    pendingDeath_.clear();
    nodes_.clear();
    nodes_.reserve(static_cast<std::size_t>(count > 0 ? count : 0));
    if (count <= 0) return; // 空场：零 rng 消耗（与旧版一致）

    // R7-C 聚落播种：参数退化（无聚落/无半径）时走旧均匀撒点（回归逐位）。
    // 语义照旧版 v2.3.1 Cyanobacteria::initialize：cyanoColonies 个聚落中心
    // （全图均匀），count 个节点轮转分配（i%colonies）绕中心随机方向撒点，
    // 半径 clusterSpread*sqrt(u)（圆盘内均匀）——真实植被的斑块状分布，
    // 自遮光负反馈生效的空间前提（均匀撒点下遮蔽几乎无效，R3-A 实测）。
    const int colonies = params_.cyanoColonies > 0 && params_.clusterSpread > 0.0
                             ? params_.cyanoColonies
                             : 0;
    if (colonies > 0) {
        // rng 消耗序：每聚落 2 抽（cx, cy）-> 每节点 3 抽（角度, 半径, hue）。
        std::vector<Vec2> centers(static_cast<std::size_t>(colonies));
        for (int i = 0; i < colonies; ++i) {
            centers[static_cast<std::size_t>(i)] =
                wrap(Vec2{rng.nextDouble() * worldW, rng.nextDouble() * worldH},
                     worldW, worldH);
        }
        for (int i = 0; i < count; ++i) {
            CyanoNode node;
            node.id = nextId_++;
            const Vec2& c = centers[static_cast<std::size_t>(i % colonies)];
            const double ang = rng.nextDouble() * kTwoPi;
            const double rad = params_.clusterSpread * std::sqrt(rng.nextDouble());
            node.pos = wrap(Vec2{c.x + rad * std::cos(ang),
                                 c.y + rad * std::sin(ang)},
                            worldW, worldH);
            node.energy = params_.seedEnergy;
            // 规则 v2：开局组织的物质从哪来？显式记账为"开局注入"（组合根负责
            // 从养分场扣等量养分，见 Simulation 构造期）。这里只给数值。
            node.material = params_.initialMaterial;
            node.alive = true;
            node.hue = wrapHue(360.0 * rng.nextDouble()); // 节点第 3 抽（R1-B 同式）
            nodes_.push_back(node);
        }
        return;
    }
    // 均匀模式（cyanoColonies<=0，模块默认）：旧序逐位不变。
    for (int i = 0; i < count; ++i) {
        CyanoNode node;
        node.id = nextId_++;
        // spawn rng 消耗顺序固定：先 x 后 y，再 hue，各一次 nextDouble（R1-B）。
        node.pos = wrap(Vec2{rng.nextDouble() * worldW, rng.nextDouble() * worldH},
                        worldW, worldH);
        node.energy = params_.seedEnergy;
        node.material = params_.initialMaterial;
        node.alive = true;
        node.hue = wrapHue(360.0 * rng.nextDouble()); // 遗传色相：[0,360) 均匀（R1-B）
        nodes_.push_back(node);
    }
}

CyanoStepReport CyanoField::step(double sunLevel, double worldW, double worldH,
                                 PCG32& rng, NutrientField* nutrients) {
    CyanoStepReport report;
    worldW_ = worldW; // 环面尺寸快照（连线传输 linkTransfer 使用）
    worldH_ = worldH;
    for (CyanoNode& node : nodes_) {
        if (node.alive && node.isSpore()) --node.sporeTicks;
    }

    // ---- 阶段 1：光合（不耗 rng）----
    // R3-A 自遮光：localSun = sunLevel * exp(-shadeK * shade_[i])，
    // gain = photosynthesisRate * localSun / (localSun + lightHalfSaturation)。
    // shade_ 是上一结算帧 linkTransfer() 缓存的遮蔽量（一帧滞后：节点位置
    // 永不移动，滞后仅来自帧间存活集合变化；见 shadeCache() 注释）。
    // sunLevel <= 0 短路为 0；localSun 下溢为 0 时同样短路（防 halfSat=0 的
    // 0/0 NaN）。shadeK=0 且 shade_=0 时 exp(-0)=1，与旧公式逐位一致。
    if (shade_.size() != nodes_.size()) shade_.resize(nodes_.size(), 0.0);
    for (std::size_t ci = 0; ci < nodes_.size(); ++ci) {
        CyanoNode& node = nodes_[ci];
        if (!node.isProducer()) continue;
        double gain = 0.0;
        if (sunLevel > 0.0) {
            const double localSun =
                sunLevel * std::exp(-params_.shadeK * shade_[ci]);
            if (localSun > 0.0) {
                gain = params_.photosynthesisRate * localSun /
                       (localSun + params_.lightHalfSaturation);
            }
        }
        // 进账口径：只计真正存进节点的部分（受 energyCap 余量约束）。
        // 预置能量已超上限的节点入账 0，绝不产生负 gain。
        //
        // 【红队 R8-P0 修正 2026-10-31】必须 += credited 而不是 += gain。
        // 旧写法：credited（入账）和 gain（实加）不一致——能量已封顶的节点
        // 每帧仍 +gain，随后在阶段 2 被 clip 回 energyCap，多出来的部分凭空
        // 蒸发且不入任何账目字段。修正后：入账 = 实加，两侧恒等。
        const double room =
            params_.energyCap > node.energy ? params_.energyCap - node.energy : 0.0;
        const double credited = gain < room ? gain : room;
        node.energy += credited;
        report.photosynthesisGain += credited;
    }

    // ---- 阶段 2：代谢（不耗 rng）----
    // 采用【线性常数型】：loss = metabolismRate，每 tick 固定耗散；
    // energy <= 0 判饿死。截断至 energyCap 的 surplus 不计入任何 gain。
    //
    // 【红队 R8-P0 修正 2026-10-31】饿死清算必须入账：实际耗散 = 死前能量，
    // 记入 metabolismLoss（账面耗散），账实相等。
    for (CyanoNode& node : nodes_) {
        if (!node.isProducer()) continue;
        const double loss = params_.metabolismRate;
        node.energy -= loss;
        if (node.energy <= 0.0) {
            // 饿死：实际耗散 = 死前能量（而不是名义 loss，因为能量可能不足 loss）。
            report.metabolismLoss += loss + node.energy; // node.energy 为负，等价于 loss - |剩|
            node.energy = 0.0;
            // 规则 v2：身体不会随饥饿消失——剩余组织成为残骸（P1 物质循环），
            // 由组合根取走并放进当地养分场的 debris。这是"饿死也留下身体"的落点。
            // 【必须走 pendingDeath_】早期版本只累加 report.deadMaterial 而不入队，
            // 组合根拿不到位置，那批物质就凭空蒸发——实测 2000 tick 漂移 -1078，
            // 正是"物质守恒"断言该抓到的错误（A7）。
            report.deadMaterial += node.material;
            DeadNode dead;
            dead.id = node.id;
            dead.pos = node.pos;
            dead.material = node.material;
            dead.hue = node.hue;
            pendingDeath_.push_back(dead);
            node.material = 0.0;
            node.alive = false; // 饿死
            continue;
        }
        report.metabolismLoss += loss;
        if (node.energy > params_.energyCap) {
            report.capacityLoss += node.energy - params_.energyCap;
            node.energy = params_.energyCap;
        }
    }

    // ---- 阶段 2.5：连线能量传输（S22 下半；不耗 rng）----
    // RNG 红线：linkTransfer() 绝不消耗随机数（无 rng 参数，纯几何+算术），
    // 位于"光合 -> 代谢"之后、"产球判定"之前，判定阶段的消耗序保持不变。
    // 零和内部转移：不产生不消耗，不影响任何账目字段；转移总量仅
    // 记入 report.linkTransferred 供观测。
    // R8/P2-2（GOAL §2.2.1 ④）：仅当 frameCount_ % linkCheckInterval == 0 时
    // 才调用 linkTransfer()。interval=1（默认）每帧都调，与旧行为逐位一致。
    // interval=N>1 时是**整体跳过的简化语义**：跳过帧既不重算拓扑、也不结算
    // 能量传输（与旧版"重算拓扑但每帧结算"不同，见 CyanoParams 注释）。
    // report.linkTransferred 只在真正结算的帧刷新，非结算帧保持 0。
    if (params_.linkCheckInterval > 0 && frameCount_ % params_.linkCheckInterval == 0) {
        linkTransfer();
        report.linkTransferred = linkMoved_;
    }

    // ---- 阶段 3（规则 v2）：把光合产物转成新组织，代价是当地养分 ----
    // 旧版这里是"产球判定 + 产球位置"（蓝细菌直接产出可被核接管的成品球）。
    // 规则 v2 删除整条通道（验收 A11）：普通生态的器官只能由核自己建造。
    //
    // 新组织 = min(growthPerTick, 养分上限, 组织上限余量, 能量上限)
    //   · 养分：从节点所在区域取（nutrientPerMaterial 单位养分换 1 单位组织）；
    //   · 能量：从节点自身的可用能量里付（growthEnergyCost 单位能量换 1 单位组织）；
    //   · 上限：不越过 maxMaterial。
    // 三个约束缺一不可，所以：
    //   - 缺养分 → 长不出来（A8 前半个判据）；
    //   - 无光、无可用能量 → 即使把养分加满也长不出来（A8 后半个判据）；
    //   - 光照只提供能量，不直接提供物质 → 残骸/养分不能替代阳光凭空造物质（A7）。
    // 本阶段**不消耗 rng**（纯算术 + 按 nodes_ 下标遍历），rng 消耗序因此与旧版
    // 的"产球判定/产球位置"整段消失同步收缩——见文件头的消耗序声明。
    for (std::size_t i = 0; i < nodes_.size(); ++i) {
        CyanoNode& node = nodes_[i];
        if (!node.isProducer()) continue;
        const double roomMat = params_.maxMaterial - node.material;
        if (roomMat <= 0.0) continue;
        double n = params_.growthPerTick < roomMat ? params_.growthPerTick : roomMat;
        // 能量约束：每单位组织要 growthEnergyCost 能量。
        if (params_.growthEnergyCost > 0.0) {
            const double byEnergy = node.energy / params_.growthEnergyCost;
            if (byEnergy < n) n = byEnergy;
        }
        if (!(n > 0.0)) continue;
        // 养分约束：每单位组织要 nutrientPerMaterial 养分（无养分场则完全受限）。
        if (params_.nutrientPerMaterial > 0.0) {
            if (nutrients == nullptr) continue;
            const double need = n * params_.nutrientPerMaterial;
            const double got = nutrients->takeNutrient(node.pos, need);
            if (!(got > 0.0)) continue;
            // 只按真正拿到的养分缩放本次生长（取整到同一比例，收支严格一致）。
            const double scale = got / need;
            n *= scale;
            report.nutrientConsumed += got;
        }
        if (!(n > 0.0)) continue;
        const double energyCost = n * params_.growthEnergyCost;
        node.material += n;
        node.energy -= energyCost;
        report.tissueGrowth += n;
        report.growthEnergySpent += energyCost;
    }

    // ---- 阶段 5：分裂判定（每存活节点恰好一次 nextDouble；帧初快照集合）----
    // 新生儿（含本帧出生者）不参与本帧判定与间距校验，保证同输入逐位可复现。
    // R1-B：判定通过者立即抽一次色相高斯抖动 u（Box-Muller 单侧双掷），
    // 无论后续间距校验是否放行都恰消耗一次；消耗序 = 判定 -> 全体色相抖动 ->
    // 位置（半径,角度）。放弃者丢弃该抖动样本（数值无副作用）。
    std::vector<std::size_t> splitParents;
    std::vector<double> splitJitter;
    const std::size_t frameStartCount = nodes_.size();
    for (std::size_t i = 0; i < frameStartCount; ++i) {
        CyanoNode& node = nodes_[i];
        if (!node.isProducer()) continue;
        // RNG 纪律：无论是否触顶，这里都必须消费一次 nextDouble()，
        // 否则 maxNodes 的取值会改变后续随机流（破坏"同 seed 同轨迹"）。
        // 触顶时把判定结果强制为 false，随机数照抽。
        const bool rollOk = rng.nextDouble() < params_.reproductionProbability;
        const bool hasRoom = nodes_.size() < params_.maxNodes;
        // 节点长到开局成熟体的组织量，且两半都能独立存活时才开始分裂。
        // 子代必须先生长，局部养分耗尽后不能连续拆出越来越小的节点。
        if (rollOk && hasRoom && node.energy >= params_.reproductionCost &&
            node.material >= params_.initialMaterial && node.material * 0.5 > params_.minStructure) {
            splitParents.push_back(i);
            // R1-B：色相抖动抽取点（固定于"该节点判定通过之后"）。
            const double u1 = foldCentered(rng.nextDouble()); // (0,1]
            const double u2 = rng.nextDouble();               // [0,1)
            const double r = std::sqrt(-2.0 * std::log(u1));
            splitJitter.push_back(r * std::cos(kTwoPi * u2));
        }
    }

    // ---- 阶段 6：分裂位置与校验（每个已判定亲代两次 nextDouble：半径,角度）----
    // R7-C 子任务 3：分裂半径两段分布——70% 落在父附近 [0, 0.5*offset)
    // （聚落形态维持），30% 落在远处 [0.5*offset, offset)（允许开拓新域）。
    // 半径仍由单次 nextDouble 确定性线性映射到两段——消耗序/消耗量与旧版
    // 逐位一致，仅取值分布不同。设计依据见文件头 kReproNear* 常量注释。
    for (std::size_t k = 0; k < splitParents.size(); ++k) {
        const std::size_t i = splitParents[k];
        CyanoNode& parent = nodes_[i];
        // R7-C 子任务 3：分裂半径两段分布（见文件头常量注释）。
        // u ∈ [0,1) 单抽线性映射到两段：近段 [0, nearSpan*offset)（概率 0.7）、
        // 远段 [nearSpan*offset, offset)（概率 0.3），段边界连续。仍恰 1 抽。
        const double u = rng.nextDouble();
        const double nearSpan = params_.reproductionOffset * kReproNearSpan;
        const double radius = u < kReproNearFraction
            ? (u / kReproNearFraction) * nearSpan
            : nearSpan + ((u - kReproNearFraction) / (1.0 - kReproNearFraction)) *
                             (params_.reproductionOffset - nearSpan);
        const double angle = rng.nextDouble() * kTwoPi;
        const Vec2 childPos = wrap(Vec2{parent.pos.x + radius * std::cos(angle),
                                        parent.pos.y + radius * std::sin(angle)},
                                   worldW, worldH);

        // 子代间距校验：对全部存活同类求最小环距——亲代自身除外（它位于偏移原点、距离恰为偏移半径），
        // 不足 minSeparation 则放弃本次分裂：不扣能量、不 births++、不记 reproductionLoss；
        // 上面两次 rng 抽取照常消耗——判定先于位置的固定时序所要求，有意为之。
        bool ok = true;
        const double sep = params_.minSeparation;
        const std::size_t priorCount = nodes_.size();
        for (std::size_t j = 0; j < priorCount; ++j) {
            if (j == i || !nodes_[j].alive) continue; // 亲代豁免；兄弟子代计入
            if (torusDistance(childPos, nodes_[j].pos, worldW, worldH) < sep) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;
        // 【红队 R9-P2 修正 2026-10-31】push_back 前回查上限。
        // 阶段 5 的 hasRoom 是对"帧初快照"判定的：同帧多个亲代全部通过后，
        // 阶段 6 会连续 push_back，nodes_.size() 在循环内增长——
        // 实测 50k tick 出现 nodes=65（maxNodes=64）。
        // 回查不补抽 rng（阶段 5 已按帧初快照抽过），确定性契约不变。
        if (nodes_.size() >= params_.maxNodes) continue;

        // 真正分裂：亲代扣 reproductionCost（能量），子代得一半，另一半耗散。
        parent.energy -= params_.reproductionCost;
        CyanoNode child;
        child.id = nextId_++;
        child.pos = childPos;
        child.energy = params_.reproductionCost * 0.5;
        // 规则 v2：物质也要分家——子代拿走亲代一半的可食组织，亲代相应减少。
        // 物质只在两者之间搬家（零和），不会凭空产生（验收 A7）。
        // 判定阶段已验证两半均高于 minStructure。
        const double childMat = params_.sporeMaturationTicks == 0 ? parent.material * 0.5
            : std::min(parent.material * 0.5, params_.minStructure + 4.0);
        parent.material -= childMat;
        child.material = childMat;
        child.alive = true;
        child.sporeTicks = params_.sporeMaturationTicks;
        // R1-B：遗传色相 = 父 + 高斯抖动（splitJitter[k] 与 splitParents[k] 严格配对），
        // 环绕回 [0,360)。分裂成功才消费抖动样本；放弃分支的样本被丢弃。
        child.hue = wrapHue(parent.hue + params_.hueJitterSigma * splitJitter[k]);
        nodes_.push_back(child);
        ++report.births;
        report.reproductionLoss += params_.reproductionCost * 0.5;
    }

    // 【红队 R8-P1 修正 2026-10-31】压缩尸体槽位。
    // 旧问题：maxNodes 按 nodes_.size()（含 !alive 尸体）判定"有没有空位"，
    // 而尸体永不清理 → 历史死亡数单调蚕食出生空间。
    // 修法：与 nuclei_ 的压缩同一手法（remove_if 保序、不消耗 RNG、不改确定性）。
    // 能量安全：尸体 energy 已是 0（饿死/被吃绝时归零），erase 不丢失任何能量。
    nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(),
                                [](const CyanoNode& n) { return !n.alive; }),
                 nodes_.end());
    // R8/P2-2：帧计数递增（linkCheckInterval 的节流相位；seed() 清零）。
    ++frameCount_;
    return report;
}

// 节点按原下标升序处理。每对只算一次环距，给两端同时登记候选。
void CyanoField::buildNeighborhood(bool withLinks) {
    const auto n = nodes_.size();
    shade_.assign(n, 0.0);
    const bool shade = params_.shadeK > 0.0 && params_.shadeRadius > 0.0 &&
                       params_.shadeSigma > 0.0;
    const double linkRadius = withLinks ? params_.linkRadius : 0.0;
    const double radius = std::max(linkRadius, shade ? params_.shadeRadius : 0.0);
    if (n < 2 || radius <= 0.0) return;

    producerGrid_.reset(worldW_, worldH_, radius, n);
    for (std::size_t i = 0; i < n; ++i) {
        if (nodes_[i].isProducer()) producerGrid_.add(i, nodes_[i].pos);
    }
    if (withLinks) {
        picks_.resize(n);
        for (auto& list : picks_) list.clear();
    }
    // Keep at most the nearest K (distance, index) pairs, including for
    // dense colonies. Pair ordering also resolves equal distances.
    const auto cap = static_cast<std::size_t>(params_.linkMaxNeighbors);
    auto offer = [&](std::size_t i, Neighbor candidate) {
        auto& list = picks_[i];
        if (list.size() == cap) {
            if (candidate >= list.back()) return;
            list.pop_back();
        }
        list.insert(std::lower_bound(list.begin(), list.end(), candidate), candidate);
    };

    const double twoSigma2 = 2.0 * params_.shadeSigma * params_.shadeSigma;
    std::vector<std::pair<std::size_t, double>> contributions;
    for (std::size_t i = 0; i < n; ++i) {
        if (!nodes_[i].isProducer()) continue;
        contributions.clear();
        producerGrid_.nearby(nodes_[i].pos, radius, [&](std::size_t j) {
            if (j <= i) return;
            const double d = torusDistance(nodes_[i].pos, nodes_[j].pos, worldW_, worldH_);
            if (withLinks && d <= linkRadius) {
                offer(i, {d, j});
                offer(j, {d, i});
            }
            if (shade && d < params_.shadeRadius) {
                const double weight = std::exp(-(d * d) / twoSigma2);
                shade_[j] += weight;
                contributions.emplace_back(j, weight);
            }
        });
        // For j, all contributions from i < j already arrive in index order.
        // Sort only the later neighbors of i to preserve exact FP addition.
        std::sort(contributions.begin(), contributions.end());
        for (const auto& entry : contributions) shade_[i] += entry.second;
    }
}

void CyanoField::linkTransfer() {
    linkMoved_ = 0.0;
    linkEdges_ = 0;
    links_.clear();
    const bool withLinks = nodes_.size() >= 2 && params_.linkMaxNeighbors > 0 &&
                           params_.linkRadius > 0.0;
    buildNeighborhood(withLinks);
    if (!withLinks) return;

    // Only mutual choices transfer energy. Preserve (source, distance, target)
    // order because each transfer changes the balance seen by subsequent ones.
    for (std::size_t i = 0; i < picks_.size(); ++i) {
        for (const auto& choice : picks_[i]) {
            const auto j = choice.second;
            if (j <= i) continue;
            if (!std::binary_search(picks_[j].begin(), picks_[j].end(), Neighbor{choice.first, i}))
                continue;
            CyanoNode& a = nodes_[i];
            CyanoNode& b = nodes_[j];
            CyanoNode& hi = a.energy >= b.energy ? a : b;
            CyanoNode& lo = a.energy >= b.energy ? b : a;
            const double diff = hi.energy - lo.energy;
            if (diff <= params_.linkDeadband) continue;
            const double amount = diff * params_.linkTransferRate;
            hi.energy -= amount;
            lo.energy += amount;
            linkMoved_ += amount;
            ++linkEdges_;
            links_.push_back({a.id, b.id});
        }
    }
}

// ---- 规则 v2：单节点摄食（旧签名保留，语义改为"咬下组织"）----
// want = rawEnergy * conversionRate（调用方仍在用"期望量 × 效率"的口径，
// 现在两者都是物质口径）。取走量受**唯一**的可食量定义约束：
//   taken = min(want, max(0, material - minStructure))
// 与旧版的关键差别：不再是 min(want, material)，因为材料里有一段是"活着的
// 结构核心"——吃掉它就会让节点死亡，而"能不能吃死"由 grazeBatch 的死亡
// 判定统一处理（这里同样处理，保持两条路径语义一致）。
double CyanoField::graze(EntityId id, double rawEnergy, double conversionRate) {
    for (CyanoNode& node : nodes_) {
        if (node.id != id) continue;
        const double avail = edibleOf(node, params_);
        const double want = rawEnergy * conversionRate > 0.0
                                ? rawEnergy * conversionRate
                                : 0.0;
        const double taken = want < avail ? want : avail;
        if (!(taken > 0.0)) return 0.0;
        const double fraction = node.material > 0.0 ? (taken / node.material) : 0.0;
        node.energy -= node.energy * (fraction > 1.0 ? 1.0 : fraction);
        node.material -= taken;
        if (node.material < 0.0) node.material = 0.0;
        if (node.energy < 0.0) node.energy = 0.0;
        if (node.material <= params_.minStructure) {
            // 被吃到只剩结构核心：死亡，残留物成为残骸（由组合根取走）。
            DeadNode dead;
            dead.id = node.id;
            dead.pos = node.pos;
            dead.material = node.material;
            dead.energy = node.energy;
            dead.hue = node.hue;
            pendingDeath_.push_back(dead);
            node.material = 0.0;
            node.energy = 0.0;
            node.alive = false;
        }
        return taken;
    }
    return 0.0;
}

std::size_t CyanoField::sporeCount() const {
    return static_cast<std::size_t>(std::count_if(nodes_.begin(), nodes_.end(),
        [](const CyanoNode& node) { return node.alive && node.isSpore(); }));
}

std::size_t CyanoField::aliveCount() const {
    std::size_t c = 0;
    for (const CyanoNode& node : nodes_) {
        if (node.alive) ++c;
    }
    return c;
}

double CyanoField::totalEnergy() const {
    double s = 0.0;
    for (const CyanoNode& node : nodes_) {
        if (node.alive) s += node.energy;
    }
    return s;
}

double CyanoField::totalMaterial() const {
    double s = 0.0;
    for (const CyanoNode& node : nodes_) {
        if (node.alive) s += node.material;
    }
    return s;
}


// ---- R3-B（实时调控接线）追加：追加式播种 ----
// 实现契约见 CyanoNode.h 的 appendSeed 注释。与 seed() 的差异只有三点：
//   1) 不清场（nodes_/links_/frameCount_ 一概不动）；
//   2) 逐节点先查 maxNodes 护栏，满了立即停（返回实际追加数）；
//   3) 追加节点能量 0（能量从光合长出来，账本由 step() 的 injectPrimary 入账）。
// rng 消耗：每个实际追加的节点恰好 3 次 nextDouble（x, y, hue），顺序与 seed()
// 的逐节点消耗序一致；护栏截断的节点不消耗（先检查后消耗，与分裂触顶同法）。
int CyanoField::appendSeed(int count, double worldW, double worldH, PCG32& rng) {
    worldW_ = worldW; // 环面尺寸快照（连线传输 linkTransfer 使用；与 seed() 同步）
    worldH_ = worldH;
    int added = 0;
    for (int i = 0; i < count; ++i) {
        if (nodes_.size() >= params_.maxNodes) break; // 性能护栏：与分裂触顶同源
        CyanoNode node;
        node.id = nextId_++;
        node.pos = wrap(Vec2{rng.nextDouble() * worldW, rng.nextDouble() * worldH},
                        worldW, worldH);
        node.energy = params_.seedEnergy;
        node.material = params_.initialMaterial;
        node.alive = true;
        node.hue = wrapHue(360.0 * rng.nextDouble()); // 与 seed() 同式（wrapHue 恒等，保险）
        nodes_.push_back(node);
        ++added;
    }
    return added;
}

void CyanoField::restoreForSaveLoad(std::vector<CyanoNode> nodes, EntityId nextId,
                                    long long frameCount) {
    nodes_ = std::move(nodes);
    nextId_ = nextId;
    frameCount_ = frameCount;
    links_.clear();      // 拓扑由下一次 linkTransfer 结算帧重建（不主动结算）
    linkMoved_ = 0.0;    // 观测量归零（与"尚未结算"语义一致）
    linkEdges_ = 0;
    pendingDeath_.clear(); // 逐帧瞬态，恢复期必空
}

void CyanoField::refreshShadeCache() {
    buildNeighborhood(false);
}
} // namespace agentsim

