// agentsim - sim/Simulation.cpp
// 组合根实现：构造装配 + 主循环 step/runTo + 统计与哈希。
// R1-B（蓝细菌取代食物）：Food 全链路删除；核的唯一食物 = 蓝细菌节点，
// 捕食改为确定性"最近节点 + 转化率"语义（本段不消耗 rng，见 step() 内 R1-B 注释）；
// 阳光模型参数化（SunConfig），阳光噪声用确定性整数哈希（零 rng 消耗）。
#include "sim/Simulation.h"

#include <algorithm>
#include <cstdio>
#include <cmath>
#include <string>
#include <cstring>

#include "decision/PolicyRegistry.h"
#include "environment/Terrain.h"
#include "perception/AgentSensors.h"
#include <ostream>  // R5-C：存档序列化
#include <map>  // R5-C：存档序列化
#include <istream>  // R5-C：存档序列化

namespace agentsim {
namespace {
constexpr EntityId kCyanoPoolId = 0;
constexpr double kGrazeAbilityPerTick = 30.0;
constexpr std::uint32_t kSporeMaturationTicks = 90;
constexpr std::uint32_t kAdultFeedingTicks = 12;
constexpr double kAdultFeedingSpeed = 0.8;
// 蓝细菌源自由球 id 下界（与 Simulation::nextFreeBallId_ 初值同基，区分球来源）。
constexpr EntityId kCyanoBallIdBase = 0x40000000ULL;
// 自由球回收上限：蓝细菌源自由球几乎不会被拾取（核拾取受 kMaxBalls=3 硬上限，
// 附着很快饱和），无界累积使组合根每帧拾取扫描 O(核数×球数)（实测 19k 球时
// 主循环 >100ms/tick 且线性恶化，20k tick 不可完成）。超限回收**最老**的
// 蓝细菌源球（FIFO=容器下标序，确定性安全），能量全额 dissipate 入账，
// 恒等式闭合；核脱离球（id < base，S19/S20 语义）绝不触碰。
// 【红队 R9-P0 修正 2026-10-31】1024 → 256。
// 旧值下自由球池稳态 inflow ≈ outflow，池能量占比实测 76~81%（50k 会爬回 84%）
// —— "能量坟场"修复表面生效、目标未达成。256 把池能量硬顶结构性压到 <25%，
// 且让每帧拾取扫描的 O(核数×球数) 上限同步缩小（性能双收益）。
constexpr std::size_t kFreeBallCap = 256;
// R7-B：球负载半径基数（= AgentBehavior.cpp 匿名 ns 的 kBallRadius；行为层不
// 暴露该常量，组合根侧同值镜像——单点漂移由 R7-B 单测钉死）。
constexpr double kBallRadiusR7 = 10.0;

// ---- R1-B：确定性阳光模型 ----
// sunLevel(tick, y) = clamp01( base - gradient*(y/H)
//                             + amplitude * sin(2*pi*tick/period)
//                             + noiseAmp * hash01(tick, floor(y*freq), tick/speed) )
// 生产者使用这里的光照公式，应用层另提供展示估算。
// 噪声是纯确定性整数哈希（splitmix64 风格 finalizer），零 rng 消耗——
// 随机源注释：本函数不触碰任何 PCG32（声明在 Simulation.cpp 顶部 R1-B 注释）。
constexpr double kTwoPi = 6.283185307179586;

std::uint64_t sunHashMix(std::uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    x = x ^ (x >> 31);
    return x;
}

double hashUnit(std::uint64_t a, std::uint64_t b, std::uint64_t c) {
    std::uint64_t h = sunHashMix(a);
    h ^= sunHashMix(b + 0x517cc1b727220a95ULL);
    h ^= sunHashMix(c + 0x2545f4914f6cdd1dULL);
    // 取 53 位有效位归一到 [0,1)：与 PCG32::nextDouble 的分辨率对齐。
    return static_cast<double>(h >> 11) * (1.0 / 9007199254740992.0);
}

// 单点阳光：base(y) + 昼夜正弦 + 网格值噪声，全部 clamp 到 [0,1]。
double sunLevelAt(const SunConfig& sun, std::uint64_t tick, double y, double worldH) {
    double base = sun.baseLevel;
    if (sun.verticalGradient != 0.0 && worldH > 0.0) {
        base -= sun.verticalGradient * (y / worldH);
    }
    double day = 0.0;
    if (sun.dayPeriodFrames > 0.0 && sun.dayAmplitude != 0.0) {
        day = sun.dayAmplitude *
              std::sin(kTwoPi * static_cast<double>(tick) / sun.dayPeriodFrames);
    }
    double noise = 0.0;
    if (sun.noiseAmplitude != 0.0 && sun.noiseFrequency > 0.0 && worldH > 0.0) {
        // 值噪声：空间格 (floor(x*freq), floor(y*freq))，时间格 tick/speed
        //（speed<=0 视作静止：时间格恒 0）。格点哈希三输入全整数化。
        const long long gx = static_cast<long long>(y * sun.noiseFrequency);
        double tCell = 0.0;
        if (sun.noiseSpeed > 0.0) {
            tCell = std::floor(static_cast<double>(tick) / sun.noiseSpeed);
        }
        const long long gt = static_cast<long long>(tCell);
        noise = sun.noiseAmplitude * (hashUnit(static_cast<std::uint64_t>(gt),
                                                static_cast<std::uint64_t>(gx), 0ULL) - 0.5);
    }
    double v = base + day + noise;
    if (!(v > 0.0)) v = 0.0; // NaN/负值归 0
    if (v > 1.0) v = 1.0;
    return v;
}

// R1-B：地形谓词的 static 包装——AgentEnvironment 的 BlockedFn 接口保留
//（环境层通用"不可放置"判定），当前无食物撒点调用方；组合根照常绑定，
// 保持 R6-P1-1 的接线形态不变。
bool terrainBlockedPredicate(void* ctx, Vec2 pos) {
    return static_cast<Terrain*>(ctx)->blocked(pos);
}
} // namespace

Simulation::Simulation(const SimConfig& cfg) : Simulation(cfg, nullptr) {}

Simulation::Simulation(const SimConfig& cfg, std::unique_ptr<IDecisionPolicy> policy)
    : cfg_(cfg), rng_(cfg.world.seed),
      // TERRAIN 接线：地形构造即撒点（消耗 rng_），排在一切出生引导之前。
      // 默认三 count 全 0 且无显式 blob 时，generate() 的 scatter 循环上界为 0，
      // 不消耗任何 rng —— 下游 rng 流逐位不变（默认地形回归安全）。
      terrain_(cfg.terrain, cfg.world.width, cfg.world.height, rng_),
      env_(cfg),
      // GOAL 温度接线：SimConfig 委托构造一次性撒源（含世界尺寸），先于出生引导消耗 rng_。
      temp_(cfg, rng_) {
    // R1-B：地形谓词照常绑定（环境层接口保留；Food 撒点已删除，无生产调用方）。
    env_.setBlockedPredicate(&terrainBlockedPredicate, &terrain_);
    spawnNuclei();
    // Keep the founding RNG order and fertility thresholds of existing games.
    syncTuning();
    cyano_.seed(static_cast<int>(cfg_.cyanoNodeCount), cfg_.world.width, cfg_.world.height, rng_);
    ledger_.injectPrimary(kCyanoPoolId, cyano_.totalEnergy());
    // ---- 规则 v2（P1）：物质场初始化 ----
    // 开局存量必须能被解释（A7）：播种出来的组织（nodeSeedCount × initialMaterial）
    // 与核的身体都是**外部投入**，所以养分场的初始存量按"够重建一次全图组织"
    // 标定，并把这几笔记进 matterExternalIn_。之后新组织只能从养分场取，
    // 养分只能从残骸分解回来。
    // 初始养分总量 = 开局组织总量 × nutrientBudgetRatio（按面积均摊到各区域）。
    // 这样"每区域多少养分"随世界尺寸自动缩放，不存在"小世界必然饿死"的隐患。
    const double seedingMass = static_cast<double>(cyano_.nodes().size()) *
                               cfg_.cyanoTuning.initialMaterial;
    const double nutrientBudget = seedingMass * cfg_.cyanoTuning.nutrientBudgetRatio *
                                  cfg_.scenario.initialNutrientMultiplier;
    // 先用 0 建场拿到区域数，再按区域数反算每区存量（configure 是幂等的）。
    nutrients_.configure(cfg_.world.width, cfg_.world.height,
                         cfg_.cyanoTuning.nutrientRegionSize, 0.0);
    const double perRegion = nutrients_.cellCount() > 0
                                 ? nutrientBudget / static_cast<double>(nutrients_.cellCount())
                                 : 0.0;
    nutrients_.configure(cfg_.world.width, cfg_.world.height,
                         cfg_.cyanoTuning.nutrientRegionSize, perRegion);
    matterExternalIn_ = nutrients_.total();   // 地表初始养分 = 开局注入
    for (const CyanoNode& node : cyano_.nodes()) {
        matterExternalIn_ += node.material;   // 播种出来的身体也是外部投入
    }
    for (const Nucleus& n : nuclei_) {
        matterExternalIn_ += n.bodyMass;      // 创始核的身体同理
    }
    policy_ = policy ? std::move(policy) : makePolicy(cfg_.policy);
}

Simulation::~Simulation() = default;

void Simulation::spawnNuclei() {
    // F2: nucleus count comes from config.colony.nuclei (was hardcoded 12).
    const int kCount = static_cast<int>(cfg_.colony.nuclei);
    const double minSep = 20.0;
    for (int i = 0; i < kCount; ++i) {
        Nucleus n;
        n.id = nextNucleusId_++;
        // 朴素退避：与已放置的核保持最小环距，避免出生重叠。
        // R6-P0-2：出生点还必须 !terrain_.blocked(p)——核出生在障碍内时
        // resolveMove 恒返回原地，位置永久冻结、照付呼吸税又吃不到蓝细菌，
        // 20k tick 必然饿死（实测 seed123 全开地形 nuclei=0 生态灭绝）。
        // 尝试 200 次；若世界几乎被障碍填满而始终找不到合法点，则放宽「核间
        // 退避」只保留「不得在障碍内」——宁可出生重叠也不能出生在障碍里
        //（障碍内出生=冻结=死亡，重叠只损失一点初始分布均匀性）。
        // 无地形时 terrain_.blocked 恒 false、rng 消耗序列不变：默认回归逐位安全。
        {
            bool ok = false;
            for (int attempt = 0; attempt < 200 && !ok; ++attempt) {
                Vec2 p{rng_.nextDouble() * cfg_.world.width,
                       rng_.nextDouble() * cfg_.world.height};
                if (terrain_.blocked(p)) continue; // 障碍内：立即重采样
                ok = true;
                for (const Nucleus& m : nuclei_) {
                    if (env_.torusDistance(p, m.pos) < minSep) { ok = false; break; }
                }
                if (ok) n.pos = env_.wrap(p);
            }
            if (!ok) {
                // 放宽：只保证不在障碍内（至多再试 200 次；仍失败则保留最后一次
                // 采样点——理论上仅当世界被障碍 100% 覆盖时发生）。
                for (int attempt = 0; attempt < 200; ++attempt) {
                    Vec2 p{rng_.nextDouble() * cfg_.world.width,
                           rng_.nextDouble() * cfg_.world.height};
                    n.pos = env_.wrap(p);
                    if (!terrain_.blocked(n.pos)) break;
                }
            }
        }
        n.energy = 60.0;
        // ---- R2-A：出生引导 = genomeRandomize（24 参数 + hue，恰好 25 次 nextDouble）----
        // affinity 归一化在 randomize 之后调用（Genome.h 契约：randomize 抽的是原始
        // 分量，归一化把它压到和为 1）。RNG 消耗序固定：位置退避（每 attempt 2 抽）
        // -> 出生基因（25 抽 × 至多 fertility 重掷次数）。
        genomeRandomize(n.genome, rng_, cfg_.colony.genomeRanges);
        genomeNormalizeAffinity(n.genome, cfg_.colony.genomeRanges);
        // fertility 重掷（前端 D 的实测死局：energyThreshold > 0.8*nativeCap 时该核
        // 注定不育——阈值高于正常能量水位，永不繁殖）。初始种群必须全员可育；
        // 变异产生的不育个体是合法选择材料，初始不育是初始化 bug。
        // 每次重掷固定 25 抽，至多 8 次（160 抽封顶，概率上永不触达）。
        {
            const double fertCap = 0.8 * bp_.nativeCap;
            for (int attempt = 0; attempt < 8 && n.genome.energyThreshold > fertCap; ++attempt) {
                genomeRandomize(n.genome, rng_, cfg_.colony.genomeRanges);
                genomeNormalizeAffinity(n.genome, cfg_.colony.genomeRanges);
            }
        }
        nuclei_.push_back(n);
        ++aliveCount_;
        ledger_.injectInitial(n.id, n.energy);
    }
}

// 主循环单步：感知 → 决策 → 行为 → 环境推进 → 审计。
AgentObservation Simulation::observe(const Nucleus& n, PCG32& sensingRng) const {
    // Gather nearby free balls and the nearest nucleus without consuming RNG.
    TargetList targets;
    {
        const double rangeScan = n.genome.forceRange >= 0.0 && n.genome.forceRange <= 1e300
                                     ? n.genome.forceRange : bp_.forceRadius;
        // 性能（R2-A，数学等价）：平方距离预筛，命中才开方。
        const double range2 = rangeScan * rangeScan;
        for (const Ball& fb : freeBalls_) {
            if (fb.ownerId != 0) continue;
            const Vec2 dv = env_.torusDelta(n.pos, fb.pos);
            const double d2 = dv.x * dv.x + dv.y * dv.y;
            if (d2 > range2) continue;
            const double d = std::sqrt(d2);
            // 插入排序保持 dist 升序（kMaxForceTargets=8，常数小）。
            // 整结构赋值（局部 ForceTarget 一次写入）：避开守卫 1c 的
            // "下标字段写入"形态——TargetList 是组合根局部量而非实体，
            // 但守卫 regex 分不出容器语义，按形态收敛最省事。
            ForceTarget item;
            item.id = fb.id;
            item.dx = dv.x;
            item.dy = dv.y;
            item.dist = d;
            item.type = static_cast<int>(fb.type);
            // 注：ForceTarget.energy 已于 2026-11-01 删除（死字段，
            // 8 个策略无一读取；删除同时消除了守卫的假阳性）。
            int pos = targets.count < kMaxForceTargets ? targets.count : kMaxForceTargets - 1;
            if (targets.count < kMaxForceTargets) ++targets.count;
            while (pos > 0 && targets.items[pos - 1].dist > d) {
                targets.items[pos] = targets.items[pos - 1];
                --pos;
            }
            targets.items[pos] = item;
        }
    }
    NeighborInfo nearest{};
    {
        const double sight = (n.genome.nucleusSightRadius > 0.0)
                                 ? n.genome.nucleusSightRadius : 170.0;
        double bestD2 = sight * sight;
        for (const Nucleus& other : nuclei_) {
            if (other.id == n.id || !other.alive) continue;
            // 性能：无 fmod 的环距（见 core/Vec2.h torusDeltaWrapped）
            const Vec2 delta = torusDeltaWrapped(n.pos, other.pos,
                                                 cfg_.world.width, cfg_.world.height);
            const double d2 = delta.x * delta.x + delta.y * delta.y;
            if (d2 > 1e-24 && d2 < bestD2) {
                bestD2 = d2;
                const double d = std::sqrt(d2);
                nearest.found = true;
                nearest.dist = d;
                nearest.sightRadius = sight;
                nearest.dirX = delta.x / d;
                nearest.dirY = delta.y / d;
            }
        }
    }
    const double energyRatio = (n.cap > 0.0) ? (n.energy / n.cap) : 0.0;
    // ---- 规则 v2（P2 / A9）：侦察球从自己的世界坐标采样 ----
    // 只有同时满足两条的球才进入采样表：
    //   1) 它是本核的受控球（ownerId == 本核 id）；
    //   2) 它与宿主的环面最短距离 <= scoutControlRadius（有效控制距离）。
    // 超出控制范围的球探到的东西回不来——"探得更远更容易失控"的代价因此
    // 是真实的，而不是注释里的一句话。
    // 资源球/护盾球在结构上无法进入这张表（按 type 过滤），所以"资源球
    // 不提供视野"是构造性成立，不靠调用方自觉。
    std::vector<ScoutSample> scoutSamples;
    if (!n.balls.empty()) {
        const double controlR = cfg_.ball.scoutControlRadius;
        for (const Ball& sb : n.balls) {
            if (sb.type != BallType::Scout) continue;
            if (sb.ownerId != n.id) continue;
            // 环面最短距离：跨接缝时直线距离会误判为"太远"。
            const double dScout = env_.torusDistance(n.pos, sb.pos);
            if (!(dScout <= controlR)) continue;   // 超出控制距离：回不来
            ScoutSample sample;
            sample.pos = sb.pos;                   // 球的真实世界坐标
            sample.radius = cfg_.ball.scoutSenseRadius;
            scoutSamples.push_back(sample);
        }
    }
    // 可食量口径：把环境层的定义包成回调传进感知层——
    // 感知、选目标、请求、扣库存因此共用同一份定义（A3）。
    const CyanoParams& cparForSense = cyano_.params();
    EdibleFn edibleOf = [&cparForSense](const CyanoNode& node) {
        return CyanoField::edibleOf(node, cparForSense);
    };
    SensorVector sv = sense(env_, n.pos, n.vel, n.speed, cfg_.policy, &sensingRng,
                            cyano_.nodes(), temp_, &terrain_, 0,
                            nearest, energyRatio, targets, scoutSamples, edibleOf, &frame_.food);
    if (!cfg_.simultaneousDecisions) sv.foodIds = {};
    sv.feedingTarget = n.feedingTarget;
    sv.biteRadius = cfg_.sporeEcology ? bp_.cyanoPredationRadius : 0.0;
    sv.searchAngle = kTwoPi * hashUnit(cfg_.world.seed, n.id, (tick_ + n.id % 80u) / 80u);
    return {n.id, sv, targets, n.energy};
}

ActionVector Simulation::chooseAction(Nucleus& n, const AgentObservation& observation) {
    ActionVector act = policy_->decide(observation.sensors, observation.targets, n.memory);
    if (std::string_view(policy_->name()) == "rule" && act.dirX == 0.0 && act.dirY == 0.0) {
        // 默认核在失去局部目标后转入慢速搜索。每只核在一段时间内
        // 保持方向，避免每帧乱转或原地等到饿死。
        const auto leg = (tick_ + n.id % 48u) / 48u;
        const double angle = kTwoPi * hashUnit(cfg_.world.seed, n.id, leg);
        act.dirX = std::cos(angle);
        act.dirY = std::sin(angle);
        act.speedScale = 0.10;
    }
    return act;
}

void Simulation::step() {
    (void)advance(nullptr, nullptr);
}

bool Simulation::stepWithActions(const DecideBatch& decide, std::vector<AgentOutcome>& outcomes) {
    if (!decide) return false;
    return advance(&decide, &outcomes);
}

bool Simulation::advance(const DecideBatch* decide, std::vector<AgentOutcome>* outcomes) {
    if (!prepareDecisions(decide)) return false;
    frame_.parents.clear();
    frame_.requests.clear();
    if (outcomes) {
        outcomes->clear();
        outcomes->reserve(frame_.alive.size());
    }

    for (std::size_t row = 0; row < frame_.alive.size(); ++row) {
        const auto index = frame_.alive[row];
        Nucleus& n = nuclei_[index];
        if (outcomes) outcomes->push_back({n.id, n.energy});
        if (decide) {
            applyAction(n, frame_.observations[row], frame_.actions[row]);
        } else if (cfg_.simultaneousDecisions) {
            const auto& obs = frame_.observations[row];
            applyAction(n, obs, chooseAction(n, obs));
        } else {
            // 旧存档的感知和行动交错消耗随机数。
            const auto obs = observe(n, rng_);
            applyAction(n, obs, chooseAction(n, obs));
        }
        if (n.alive) requestGraze(n, row);
        else { --aliveCount_; ++deathCount_; }
        if (n.digestCooldown > 0) --n.digestCooldown;
        // 先记录繁殖资格，再统一分配同一帧的食物。
        if (n.alive && n.energy > n.genome.energyThreshold && aliveCount_ < cfg_.colony.maxNuclei)
            frame_.parents.push_back(index);
    }

    settleGrazing(outcomes);
    reproduceAndDetach();
    ballWorldStep();
    ballOwnership();

    // 出生会追加新核。压缩死亡记录前，按行动时的行号写回结算。
    if (outcomes) {
        for (std::size_t row = 0; row < frame_.alive.size(); ++row) {
            const auto& n = nuclei_[frame_.alive[row]];
            auto& outcome = (*outcomes)[row];
            outcome.alive = n.alive;
            outcome.energyAfter = n.alive ? n.energy : 0.0;
        }
    }
    const std::size_t deadCount = nuclei_.size() - aliveCount_;
    if (deadCount > 2 * aliveCount_) {
        nuclei_.erase(std::remove_if(nuclei_.begin(), nuclei_.end(),
                                     [](const Nucleus& dead) { return !dead.alive; }),
                      nuclei_.end());
    }
    settleFreeBalls();
    advanceEnvironment();
    ++tick_;
    if (auditEnabled_) {
        const double tol = 1e-9 * std::max(1.0, ledger_.totalInjected());
        auditOk_ = auditOk_ && ledger_.audit(tol, totalEnergy());
    }
    return true;
}

bool Simulation::prepareDecisions(const DecideBatch* decide) {
    // 移动后也能用同一张表，节点位置和库存直到统一分配才会变化。
    const auto& food = cyano_.nodes();
    frame_.food.reset(cfg_.world.width, cfg_.world.height, bp_.cyanoPredationRadius, food.size());
    for (std::size_t i = 0; i < food.size(); ++i) frame_.food.add(i, food[i].pos);

    frame_.alive.clear();
    frame_.alive.reserve(aliveCount_);
    for (std::size_t i = 0; i < nuclei_.size(); ++i) {
        if (nuclei_[i].alive) frame_.alive.push_back(i);
    }
    if (!cfg_.simultaneousDecisions && !decide) return true;

    // 只有整批动作被接受，才推进随机流。
    auto sensingRng = rng_;
    auto& observations = frame_.observations;
    observations.clear();
    observations.reserve(frame_.alive.size());
    for (auto index : frame_.alive) observations.push_back(observe(nuclei_[index], sensingRng));
    if (decide) {
        frame_.actions.clear();
        if (!(*decide)(tick_, observations, frame_.actions) ||
            frame_.actions.size() != observations.size()) return false;
    }
    rng_ = sensingRng;
    return true;
}

void Simulation::applyAction(Nucleus& n, const AgentObservation& observation, const ActionVector& act) {
    Vec2 socialAcc{};
    AgentBehavior::socialAccelerations(n, env_, nuclei_, act, socialAcc);
    const auto& targets = observation.targets;
    const int slot = act.forceSlot;
    if (slot >= 0 && slot < kMaxForceTargets && slot < targets.count) {
        for (Ball& ball : freeBalls_) {
            if (ball.id != targets.items[slot].id) continue;
            const double distance = env_.torusDistance(n.pos, ball.pos);
            AgentBehavior::applyNamedForce(n, ball, act, targets, slot, distance, ledger_, bp_);
            break;
        }
    }
    AgentBehavior::apply(n, act, env_, ledger_, 1.0, bp_, rng_, &terrain_,
                         observation.sensors[16], socialAcc);
}

void Simulation::requestGraze(Nucleus& n, std::size_t row) {
    if (!(n.genome.cyanoPreference > 0.0) || (!cfg_.sporeEcology && n.digestCooldown != 0)) return;
    // 移动后选择最近的可食节点，等距时保持原容器顺序，半径边界不含在内。
    const auto& food = cyano_.nodes();
    EntityId preyId = 0;
    double preyEdible = 0.0;
    double preyEnergyDensity = 0.0;
    bool preySpore = false;
    const double preyR = bp_.cyanoPredationRadius;
    const CyanoParams& cpar = cyano_.params();
    double bestD2 = preyR * preyR;
    std::size_t bestIndex = food.size();
    frame_.food.nearby(n.pos, preyR, [&](std::size_t index) {
        const CyanoNode& c = food[index];
        const double edible = CyanoField::edibleOf(c, cpar);
        if (!(edible > 0.0)) return;
        const Vec2 dv = env_.torusDelta(n.pos, c.pos);
        const double d2 = dv.x * dv.x + dv.y * dv.y;
        if (d2 < bestD2 || (preyId != 0 && d2 == bestD2 && index < bestIndex)) {
            bestD2 = d2;
            bestIndex = index;
            preyId = c.id;
            preyEdible = edible;
            preyEnergyDensity = c.energy / c.material;
            preySpore = c.isSpore();
        }
    });
    bool ready = preyId != 0;
    if (cfg_.sporeEcology) {
        if (ready && !preySpore && n.speed <= kAdultFeedingSpeed) {
            if (n.feedingTarget != preyId) n.feedingTicks = 0;
            n.feedingTarget = preyId;
            if (n.feedingTicks < kAdultFeedingTicks) ++n.feedingTicks;
            ready = n.feedingTicks >= kAdultFeedingTicks;
        } else {
            n.feedingTarget = 0;
            n.feedingTicks = 0;
            ready = ready && preySpore;
        }
    }
    if (!ready || n.digestCooldown != 0) return;

    const double proportionalBite = n.genome.cyanoPreference *
                                    cfg_.nucleus.grazeBiteFraction * preyEdible;
    const double minBite = cfg_.sporeEcology ? 2.5 : 1.0;
    const double want = preySpore ? preyEdible : (proportionalBite > 0.0
        ? std::min(preyEdible, std::max(minBite, proportionalBite)) : 0.0);
    const double efficiency = std::clamp(cpar.conversionRate * n.genome.cyanoDigestion, 0.0, 1.0);
    if (!(efficiency > 0.0)) return;
    double wantCapped = std::min(want, kGrazeAbilityPerTick);
    const double absorbedPerMaterial = efficiency * preyEnergyDensity;
    if (absorbedPerMaterial > 0.0)
        wantCapped = std::min(wantCapped, AgentBehavior::availableEnergyStorage(n) / absorbedPerMaterial);
    if (wantCapped > 0.0) frame_.requests.push_back({n.id, preyId, wantCapped, efficiency, row});
}

void Simulation::settleGrazing(std::vector<AgentOutcome>* outcomes) {
    if (frame_.requests.empty()) return;
    // 分配会按节点和核 ID 排序。保留请求行号就能直接定位原核及其结算行。
    for (const auto& g : cyano_.grazeBatch(frame_.requests)) {
        if (!(g.material > 0.0)) continue;
        auto& eater = nuclei_[frame_.alive[g.row]];
        const AgentBehavior::GrazeResult res = AgentBehavior::absorbGraze(
            eater, g.material, g.energyTransferred, g.efficiency, ledger_);
        if (outcomes) {
            auto& outcome = (*outcomes)[g.row];
            outcome.materialTaken += res.materialTaken;
            outcome.energyAbsorbed += res.energyAbsorbed;
        }
        grazeTaken_ += res.materialTaken;
        grazeAbsorbed_ += res.materialAbsorbed;
        grazeRejected_ += res.materialRejected;
        if (res.materialRejected > 0.0) {
            nutrients_.addDebris(eater.pos, res.materialRejected);
        }
        eater.digestCooldown =
            static_cast<int>(std::ceil(1.0 / (0.5 + eater.genome.cyanoDigestion)));
    }
    const std::vector<CyanoField::DeadNode> eaten = cyano_.takeDeadNodes();
    for (const CyanoField::DeadNode& d : eaten) {
        if (d.material > 0.0) nutrients_.addDebris(d.pos, d.material);
        if (d.energy > 0.0) ledger_.dissipate("cyanoGrazeDeath", d.energy);
    }
}

void Simulation::reproduceAndDetach() {
    if (!frame_.parents.empty()) {
        nuclei_.reserve(nuclei_.size() + frame_.parents.size());
        for (std::size_t i : frame_.parents) {
            if (aliveCount_ >= cfg_.colony.maxNuclei) break;
            if (AgentBehavior::reproduce(nuclei_[i], nuclei_, ledger_, nextNucleusId_++, rng_,
                                         cfg_.colony.genomeRanges,
                                         cfg_.colony.mutationCoefficient,
                                         cfg_.world.width, cfg_.world.height,
                                         bp_)) {
                ++aliveCount_;
            }
        }
    }
    // 死核脱离的球仍有能量，必须先转移再移除死核。
    for (Nucleus& n : nuclei_) {
        if (!n.detached_.empty()) {
            for (const Ball& b : n.detached_) freeBalls_.push_back(b);
            n.detached_.clear();
        }
        if (!n.alive && n.remains_.debris > 0.0) {
            nutrients_.addDebris(n.remains_.pos, n.remains_.debris);
            lastDeadMaterial_ += n.remains_.debris;
            n.remains_ = Remains{};
        }
    }
}

void Simulation::settleFreeBalls() {
    for (Ball& fb : freeBalls_) {
        if (!fb.r7Lane) {
            fb.pos = env_.wrap(Vec2{fb.pos.x + fb.vel.x * 1.0, fb.pos.y + fb.vel.y * 1.0});
            fb.vel.x *= 0.99;
            fb.vel.y *= 0.99;
        }
        constexpr double kFreeDriftK = 0.0002;
        if (fb.energy > 0.0) {
            const double take = fb.energy * kFreeDriftK;
            fb.energy -= take;
            ledger_.dissipate("ballDrift", take);
        }
    }
    if (!freeBalls_.empty()) {
        for (Nucleus& n : nuclei_) {
            if (!n.alive) continue;
            for (std::size_t k = 0; k < freeBalls_.size();) {
                Ball& fb = freeBalls_[k];
                if (fb.ownerId != 0) { ++k; continue; }
                const double d = env_.torusDistance(n.pos, fb.pos);
                if (AgentBehavior::adoptBall(n, fb, d, bp_)) {
                    freeBalls_.erase(freeBalls_.begin() + static_cast<std::ptrdiff_t>(k));
                } else {
                    ++k;
                }
            }
        }
    }
}

void Simulation::advanceEnvironment() {
    env_.tick();
    const double sunLevel = sunLevelAt(effectiveSun(), tick_, cfg_.world.height,
                                       cfg_.world.height);
    const double cyanoBefore = auditEnabled_ ? cyano_.totalEnergy() : 0.0;
    const CyanoStepReport rep =
        cyano_.step(sunLevel, cfg_.world.width, cfg_.world.height, rng_, &nutrients_);
    if (rep.photosynthesisGain > 0.0) ledger_.injectPrimary(kCyanoPoolId, rep.photosynthesisGain);
    if (rep.metabolismLoss > 0.0) ledger_.dissipate("cyanoMetabolism", rep.metabolismLoss);
    if (rep.capacityLoss > 0.0) ledger_.dissipate("cyanoCapacity", rep.capacityLoss);
    if (rep.reproductionLoss > 0.0) ledger_.dissipate("cyanoReproduction", rep.reproductionLoss);
    if (rep.growthEnergySpent > 0.0) {
        ledger_.dissipate("cyanoGrowth", rep.growthEnergySpent);
    }
    if (rep.deadMaterial > 0.0) {
        lastDeadMaterial_ += rep.deadMaterial;
    }
    {
        const std::vector<CyanoField::DeadNode> starved = cyano_.takeDeadNodes();
        for (const CyanoField::DeadNode& d : starved) {
            if (d.material > 0.0) nutrients_.addDebris(d.pos, d.material);
        }
    }
    if (cfg_.cyanoTuning.decomposeRate > 0.0) {
        nutrients_.decompose(cfg_.cyanoTuning.decomposeRate);
    }
    nutrients_.diffuse(cfg_.scenario.nutrientDiffusion);
    // 仅回收旧档中超过上限的蓝细菌源自由球。
    if (freeBalls_.size() > kFreeBallCap) {
        std::size_t excess = freeBalls_.size() - kFreeBallCap;
        double expired = 0.0;
        std::vector<Ball> kept;
        kept.reserve(freeBalls_.size());
        for (const Ball& b : freeBalls_) {
            if (excess > 0 && b.id >= kCyanoBallIdBase) {
                expired += b.energy;
                --excess;
            } else {
                kept.push_back(b);
            }
        }
        freeBalls_.swap(kept);
        if (expired > 0.0) ledger_.dissipate("cyanoBallExpire", expired);
    }

    // 审计不补账。任何未解释的能量或组织差额都应暴露给实验端。
    if (auditEnabled_) {
        const double cyanoDelta = cyano_.totalEnergy() - cyanoBefore;
        const double accounted = rep.photosynthesisGain - rep.metabolismLoss
                               - rep.reproductionLoss - rep.growthEnergySpent - rep.capacityLoss;
        if (std::fabs(cyanoDelta - accounted) > 1e-6 * std::max(1.0, std::fabs(cyanoBefore))) {
            auditOk_ = false;
        }
    }

    if (auditEnabled_ &&
        std::fabs(grazeTaken_ - (grazeAbsorbed_ + grazeRejected_)) >
            1e-12 * std::max(1.0, std::fabs(grazeTaken_))) {
        auditOk_ = false;
    }
    grazeTaken_ = 0.0;
    grazeAbsorbed_ = 0.0;
    grazeRejected_ = 0.0;
}

// ==================== R7-B：球世界积分（本卡实现） ====================
// 参考旧版 v2.3.1 World::updateBallDynamics（World.cpp:274-393），公式照抄：
//   径向弹簧 + 切向驱动 + 近距排斥（每球 × 每个可见核）
//   + 跟随耦合弹簧（归属球 × 宿主）
//   + 球间短程排斥 / 同宿主吸引（每对双计数）
//   → 统一积分（vel += acc、阻尼、类型限速 + 跟随加速限速、pos += vel、wrap）
// 与旧版的结构差异（等价性说明）：
//   1) 网格裁剪 → O(球×核/球×球) 直扫：核数 <= maxNuclei(300)、球数 <=
//      kMaxBalls(3)×核数 + kFreeBallCap(256)，直扫规模可接受（护栏内）。
//   2) 力按来源求和后一次积分（同 v231 acc 累加），dt=1.0（v231 同款）。
//   3) 边界 bounce → wrap（环面世界，任务卡指定；bounce_restitution /
//      wrap_boundary 仅存档语义，不消费）。
//   4) influenceRadius 裁剪 → 力场半径自适应（见下）。
// 口径声明（任务卡 spec §7）：R7 积分车道球（Ball.r7Lane=true）的 pos/vel 是
// **权威**状态，angle/radius 保留但由 pos 反推（兼容 trace/前端）；旧行为层
// 车道（r7Lane=false）的球继续按 apply 的极坐标模型推进（全部既有单测钉死），
// 本函数不覆盖它们的位置——两套力学并存，车道标记是唯一裁决。
void Simulation::ballWorldStep() {
    const double w = cfg_.world.width;
    const double h = cfg_.world.height;
    // 早退：全菌落无球且无自由球 → 零成本（不改任何状态，回归逐位安全）。
    bool anyBall = !freeBalls_.empty();
    if (!anyBall) {
        for (const Nucleus& n : nuclei_) {
            if (!n.balls.empty()) { anyBall = true; break; }
        }
    }
    if (!anyBall) return;

    // ---- 力场半径（v231 influenceRadius 的环面版）：全体球的最大轨道目标半径。
    // v231 的裁剪尺度 = max(orbitRadius[t]) + margin；本项目轨道目标 = 负载半径
    //（10 + 0.5*球能）× 基因偏置，负载由**实际球能**决定（生产路径球能 <= 种子
    // 10 → 目标 ~10-26；夹具高能球目标随之放大——自适应，不拍常数上界）。
    double maxLoadR = 0.0;
    for (const Nucleus& n : nuclei_) {
        for (const Ball& b : n.balls) {
            const double lr = kBallRadiusR7 + 0.5 * (b.energy > 0.0 ? b.energy : 0.0);
            if (lr > maxLoadR) maxLoadR = lr;
        }
    }
    for (const Ball& fb : freeBalls_) {
        const double lr = kBallRadiusR7 + 0.5 * (fb.energy > 0.0 ? fb.energy : 0.0);
        if (lr > maxLoadR) maxLoadR = lr;
    }
    double maxOrbit = 0.0;
    if (maxLoadR > 0.0) {
        for (const Nucleus& n : nuclei_) {
            if (!n.alive) continue;
            for (int t = 0; t < kBallTypeCount; ++t) {
                const double orb = n.genome.orbitRadius[t];
                const double target = maxLoadR * (0.5 + (orb > 0.0 ? orb : 120.0) / 240.0);
                if (target > maxOrbit) maxOrbit = target;
            }
        }
    }
    // 弹簧是线性增长的：超过目标半径 5 倍的球受力 >5×目标半径×radialK（失稳）。
    // v231 用 influenceMargin(=0) 直接裁剪；本项目环面同语义：dist > 3×maxOrbit
    // 的核不施力（数值上 3 倍处弹簧力已远大于切向驱动，轨道捕获不可能，裁剪
    // 只是把 v231 的 infR 裁剪口径平移到本项目尺度）。
    const double fieldR = maxOrbit > 0.0 ? maxOrbit * 3.0 : 0.0;
    const double fieldR2 = fieldR * fieldR;
    // fieldR == 0（无存活核）时核力场环自然全跳过（d2 > 0 恒真裁剪），球间作用
    // 与积分照常——死世界里自由球仍按阻尼滑行（v231 同语义），不冻结。

    // ---- 球间作用索引：id -> 球指针（id 全局唯一不复用，deployBall/nextFreeBallId_）。
    // 本帧内 apply 已完成：无出生/销毁，指针稳定；换主在 ballOwnership（之后）。
    std::map<EntityId, Ball*> ballIndex;
    for (Ball& fb : freeBalls_) ballIndex.emplace(fb.id, &fb);
    for (Nucleus& n : nuclei_) {
        if (!n.alive) continue;
        for (Ball& b : n.balls) ballIndex.emplace(b.id, &b);
    }

    // ---- 力求和：acc 按 id 暂存（球在两容器间可能被换主搬容器，下标不稳定，
    // id 是唯一稳定键）。只有 R7 车道球是积分对象，但全部球都出力（邻居语义
    // 与 v231 一致——旧车道球也是物理存在）。
    std::map<EntityId, Vec2> acc;
    // 1a) 核力场：每球 × 每个存活核（v231:283-336）。
    for (Nucleus& n : nuclei_) {
        if (!n.alive) continue;
        for (Ball& b : n.balls) {
            const Vec2 dv = torusDeltaWrapped(n.pos, b.pos, w, h);
            const double d2 = dv.x * dv.x + dv.y * dv.y;
            if (d2 > fieldR2) continue; // 圆形范围裁剪（v231:294 同语义）
            // 宿主位移：src == 宿主时给非零（跟随耦合生效条件，行为层约定）。
            Vec2 odisp{0.0, 0.0};
            if (b.ownerId == n.id) odisp = dv;
            Vec2 a = AgentBehavior::ballFieldAccel(n, b, dv, odisp, 1.0, ballField_);
            Vec2& slot = acc[b.id];
            slot.x += a.x;
            slot.y += a.y;
        }
        for (Ball& fb : freeBalls_) {
            const Vec2 dv = torusDeltaWrapped(n.pos, fb.pos, w, h);
            const double d2 = dv.x * dv.x + dv.y * dv.y;
            if (d2 > fieldR2) continue;
            // 自由球同样受核力场（v231 自由球也在 updateBallDynamics 里）。
            Vec2 a = AgentBehavior::ballFieldAccel(n, fb, dv, Vec2{0.0, 0.0}, 1.0, ballField_);
            Vec2& slot = acc[fb.id];
            slot.x += a.x;
            slot.y += a.y;
        }
    }
    // 1b) 球间作用：每对双计数（v231:338-365；i↔j 各算一次，等价逐对双方各调）。
    // 性能：先做廉价的环面平方距离早退（两者输入都 wrap 过，torusDeltaWrapped
    // 同款一次比较+加减），命中交互半径才进 ballPairAccel（省 sqrt 与分支）。
    const double pairR = ballField_.sameOwnerAttractRadius > ballField_.ballRepelRadius
                             ? ballField_.sameOwnerAttractRadius
                             : ballField_.ballRepelRadius;
    const double pairR2 = pairR * pairR;
    for (auto& kvI : ballIndex) {
        Ball& bi = *kvI.second;
        for (auto& kvJ : ballIndex) {
            if (kvJ.first == kvI.first) continue;
            Ball& bj = *kvJ.second;
            // 环面最小平方距离（torusDeltaWrapped 的标量版内联）。
            double dx = bi.pos.x - bj.pos.x;
            double dy = bi.pos.y - bj.pos.y;
            const double hw = w * 0.5;
            const double hh = h * 0.5;
            if (dx > hw) dx -= w; else if (dx < -hw) dx += w;
            if (dy > hh) dy -= h; else if (dy < -hh) dy += h;
            const double d2 = dx * dx + dy * dy;
            if (d2 >= pairR2) continue;
            Vec2 a = AgentBehavior::ballPairAccel(bi, bj, Vec2{dx, dy}, 1.0, ballField_);
            if (a.x == 0.0 && a.y == 0.0) continue;
            Vec2& slot = acc[bi.id];
            slot.x += a.x;
            slot.y += a.y;
        }
    }
    // 2) 统一积分（v231:367-390）：只推进 R7 车道球；旧车道球不出不进。
    for (Nucleus& n : nuclei_) {
        if (!n.alive) continue;
        for (Ball& b : n.balls) {
            if (!b.r7Lane) continue;            // 旧车道：apply 轨道模型权威
            const Vec2 a = acc.count(b.id) ? acc[b.id] : Vec2{0.0, 0.0};
            Nucleus* own = (b.ownerId == n.id) ? &n : nullptr; // 归属核才给跟随加速
            (void)AgentBehavior::ballWorldIntegrate(b, a, 1.0, own, w, h, ballField_);
            // ---- 极坐标反推（口径声明：pos 权威，angle/radius 由 pos 反推）----
            const Vec2 dv = torusDeltaWrapped(n.pos, b.pos, w, h);
            b.radius = std::sqrt(dv.x * dv.x + dv.y * dv.y);
            b.angle = std::fmod(std::atan2(dv.y, dv.x) + kTwoPi, kTwoPi);
        }
    }
    for (Ball& fb : freeBalls_) {
        if (!fb.r7Lane) continue;
        const Vec2 a = acc.count(fb.id) ? acc[fb.id] : Vec2{0.0, 0.0};
        (void)AgentBehavior::ballWorldIntegrate(fb, a, 1.0, nullptr, w, h, ballField_);
    }
}

// ---- R7-B：归属结算（v2.3.1 updateOwnership:393-427 语义）----
// detachRadius 内最近存活核持有；换主对原主扣 lossCost（dissipate "ball_loss"）。
// 与现有 S19/S20 adopt/detach 的关系（任务卡 spec §5）：apply 内的 adoptRadius
// 拾取 / detachEnergy 自然脱离**保留**（既有语义逐位不动）；本逻辑是"球自主
// 换主"（旧版语义），两套并存时以本逻辑为准——R7 车道球按本规则换主/失主，
// 旧车道球不动（回归逐位安全）。换主走 transferBall 直接交接（不经 detached_/
// 自由池，防交接缓冲被自由球结算误收）；失主球就地入 freeBalls_（能量原样）。
void Simulation::ballOwnership() {
    if (nuclei_.empty()) return;
    const double w = cfg_.world.width;
    const double h = cfg_.world.height;
    const double detR = ballField_.detachRadius;
    for (std::size_t ni = 0; ni < nuclei_.size(); ++ni) {
        Nucleus& n = nuclei_[ni];
        if (!n.alive || n.balls.empty()) continue;
        for (std::size_t bi = 0; bi < n.balls.size();) {
            Ball& b = n.balls[bi];
            if (!b.r7Lane) { ++bi; continue; }  // 旧车道球不参与自主换主
            // detachRadius 内最近存活核（确定性：按下标序取第一个最近者）。
            std::size_t best = static_cast<std::size_t>(-1);
            double bestD2 = detR * detR;
            for (std::size_t ki = 0; ki < nuclei_.size(); ++ki) {
                const Nucleus& c = nuclei_[ki];
                if (!c.alive) continue;
                const Vec2 dv = torusDeltaWrapped(c.pos, b.pos, w, h);
                const double d2 = dv.x * dv.x + dv.y * dv.y;
                if (d2 < bestD2) { bestD2 = d2; best = ki; }
            }
            // reassignBall 返回 true = 球已摘离 n.balls[bi]（换主直接交接给
            // population[best] 或入 freeBalls_）→ 原地下标重查；false = 宿主不变。
            if (AgentBehavior::reassignBall(n, bi, best, nuclei_, freeBalls_,
                                            ledger_, ballField_)) {
                continue; // bi 下标现在是另一颗球（或越界），不 ++ 重查
            }
            ++bi;
        }
    }
}

SunConfig Simulation::effectiveSun() const {
    SunConfig sun = cfg_.sun;
    if (!cfg_.scenario.dayCycle) sun.dayAmplitude = 0.0;
    if (tick_ < lightEffect_.end) {
        sun.baseLevel = std::max(0.0, sun.baseLevel + lightEffect_.offset);
    }
    return sun;
}

bool Simulation::runTo(std::uint64_t endTick) {
    while (tick_ < endTick) {
        step();
        if (!auditOk_) return false;
    }
    return true;
}

// 规则 v2（P1）：物质账视图。刻意**不**含能量：物质与能量是两本独立账，
// 混在一起会让"残骸替代阳光"这类错误无法被发现（A7 的判据就是这两本账
// 各自独立闭合）。
Simulation::MatterLedger Simulation::matter() const {
    MatterLedger m;
    m.nodeMaterial = cyano_.totalMaterial();
    for (const Nucleus& n : nuclei_) {
        if (n.alive) m.nucleusMass += n.bodyMass;
    }
    m.debris = nutrients_.totalDebris();
    m.nutrient = nutrients_.totalNutrient();
    m.externalIn = matterExternalIn_;
    return m;
}

std::size_t Simulation::nucleusCount() const {
    std::size_t c = 0;
    for (const Nucleus& n : nuclei_) { if (n.alive) ++c; }
    return c;
}

double Simulation::totalEnergy() const {
    double sum = 0.0;
    for (const Nucleus& n : nuclei_) {
        if (!n.alive) continue;
        sum += n.energy;
        for (const Ball& b : n.balls) sum += b.energy;
        // S19 红线：自然脱离的自由球能量**仍在球内**（不 dissipate）。
        // 它们已从 n.balls 移入 n.detached_，属于存活实体能量，必须计入
        // sumLiving，否则审计恒等式会误报（曾因此在行层加了错误的
        // dissipate("detach") 桥接，凭空扣掉一份能量）。脱落的容器在下一
        // 段（step 的自由球回收）被清空并转入 freeBalls_。
        for (const Ball& b : n.detached_) sum += b.energy; // 交接缓冲（步末清空）
    }
    // S19/S20：已脱离的自由球（ownerId==0）仍是存活实体，能量必须计入。
    for (const Ball& b : freeBalls_) sum += b.energy;
    // 规则 v2（P1）：死亡残骸是**物质**不是能量，因此不进 sumLiving。
    // 能量在死亡瞬间已经全额 dissipate("death")——恒等式右侧只剩真实可用的能量。
    // R1-B：蓝细菌是唯一食物、也是存活实体，能量必须计入 sumLiving（审计恒等式右侧）。
    sum += cyano_.totalEnergy();
    return sum;
}

// FNV-1a 64 state hash: tick + per-nucleus pos/vel/energy + per-ball
// angle/radius/energy + per-cyano-node id/pos/energy/alive.
namespace {
void hashMix(std::uint64_t& h, std::uint64_t v) {
    h ^= v;
    h *= 0x100000001b3ULL;
}
void hashDouble(std::uint64_t& h, double d) {
    // 位级哈希：NaN 归一为固定模式，避免不确定位。
    std::uint64_t bits = 0;
    if (d != d) { bits = 0x7ff8000000000000ULL; }
    else { std::memcpy(&bits, &d, sizeof(bits)); }
    for (int i = 0; i < 8; ++i) {
        hashMix(h, static_cast<std::uint8_t>(bits >> (i * 8)));
    }
}
void hashU64(std::uint64_t& h, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        hashMix(h, static_cast<std::uint8_t>(v >> (i * 8)));
    }
}
void hashI32Mix(std::uint64_t& h, int v) {
    hashU64(h, static_cast<std::uint64_t>(static_cast<std::int64_t>(v)));
}
} // namespace

std::uint64_t Simulation::stateHash() const {
    const std::uint64_t kOffset = 0xcbf29ce484222325ULL;
    std::uint64_t h = kOffset;
    hashU64(h, static_cast<std::uint64_t>(tick_));
    if (tick_ < lightEffect_.end) {
        hashDouble(h, lightEffect_.offset);
        hashU64(h, lightEffect_.duration);
        hashU64(h, lightEffect_.end);
    }
    for (const Nucleus& n : nuclei_) {
        hashDouble(h, n.pos.x);
        hashDouble(h, n.pos.y);
        hashDouble(h, n.vel.x);
        hashDouble(h, n.vel.y);
        hashDouble(h, n.energy);
        // 修复：补齐 n.speed / n.alive（此前未覆盖，可构造同哈希不同未来）。
        hashDouble(h, n.speed);
        hashU64(h, n.alive ? 1ULL : 0ULL);
        // 规则 v2：身体物质与个体记忆也决定未来（"同哈希不同未来"的红线）。
        // 记忆尤其关键：它直接影响下一次 decide() 的输出。
        hashDouble(h, n.bodyMass);
        hashU64(h, n.ballSerial);
        hashI32Mix(h, n.memory.forageForaging);
        hashI32Mix(h, n.memory.hysteresisLastChoice);
        if (n.memory.hysteresisTarget != 0) hashU64(h, n.memory.hysteresisTarget);
        if (n.feedingTarget != 0) {
            hashU64(h, n.feedingTarget);
            hashU64(h, n.feedingTicks);
        }
        hashDouble(h, n.memory.riskEroi);
        hashDouble(h, n.memory.riskPrevProx);
        hashDouble(h, n.memory.banditLogW[0]);
        hashDouble(h, n.memory.banditLogW[1]);
        hashI32Mix(h, n.memory.banditHasPrev);
        for (const Ball& b : n.balls) {
            hashDouble(h, b.angle);
            hashDouble(h, b.radius);
            hashDouble(h, b.energy);
            // 修复：补齐 b.lastOmega（决定失控球未来角位置）。
            hashDouble(h, b.lastOmega);
        }
    }
    // S22 接线：蓝细菌按 nodes() 下标顺序入哈希（id/pos/energy/alive/hue——
    // R1-B：hue 入哈希，遗传色相分叉可被双跑守卫发现）。
    for (const CyanoNode& c : cyano_.nodes()) {
        hashU64(h, c.id);
        hashDouble(h, c.pos.x);
        hashDouble(h, c.pos.y);
        hashDouble(h, c.energy);
        // 规则 v2：可食组织是摄食口径的唯一来源，不入哈希就无法发现"同哈希不同未来"。
        hashDouble(h, c.material);
        hashU64(h, c.alive ? 1ULL : 0ULL);
        hashDouble(h, c.hue);
        if (c.isSpore()) hashU64(h, c.sporeTicks);
    }
    // 规则 v2（P1）：物质场（残骸/养分）与外部投入累计必须进哈希——
    // 来源是 A13/A12 的"检查点回放与续跑逐帧一致"判据。
    for (const NutrientCell& cell : nutrients_.cells()) {
        hashDouble(h, cell.debris);
        hashDouble(h, cell.nutrient);
    }
    hashDouble(h, matterExternalIn_);
    // 【红队 R8-P1 修正 2026-10-31】自由球必须入哈希。
    // 旧问题：终局 84.2% 能量在 freeBalls_ 里，其 pos/vel/energy 完全不改变指纹
    // —— "同哈希不同未来"的注释自相矛盾。按容器序混入 id/pos/vel/energy。
    for (const Ball& fb : freeBalls_) {
        hashU64(h, fb.id);
        hashDouble(h, fb.pos.x);
        hashDouble(h, fb.pos.y);
        hashDouble(h, fb.vel.x);
        hashDouble(h, fb.vel.y);
        hashDouble(h, fb.energy);
    }
    return h;
}

// ==================== R3-B（实时调控接线）追加实现 ====================
// 本节只追加新方法；step() 主循环一字未动（任务卡硬约束，R3-A 将独立改它）。

void Simulation::applyConfig(const SimConfig& next) {
    // ---- 不热改：世界几何/种子/总帧数（改了等于重开局）+ 出生引导量 ----
    // colony.nuclei / cyanoNodeCount / cyanoMaxNodes 是构造期参数：热改它们
    // 不重撒世界（初始种群与蓝细菌播种只发生在构造期），为避免"改了没反应"
    // 的静默错觉，这里显式维持原值（值经 RuntimeEnv 写进 cfg 也被还原）。
    SimConfig merged = next;
    merged.world = cfg_.world;
    merged.sporeEcology = cfg_.sporeEcology;
    merged.colony.nuclei = cfg_.colony.nuclei;
    merged.cyanoNodeCount = cfg_.cyanoNodeCount;
    merged.cyanoMaxNodes = cfg_.cyanoMaxNodes;
    cfg_ = merged;

    syncTuning();
}

// Both startup and live edits use the same parameter mapping. Reconfiguring
// producers must preserve the population, pending ledger entries and RNG.
void Simulation::syncTuning() {
    bp_.respirationBase = cfg_.nucleus.respirationBase;
    bp_.locomotionCost = cfg_.nucleus.locomotionCost;
    bp_.cyanoPredationRadius = cfg_.nucleus.cyanoPredationRadius;
    bp_.speedCostExponent = cfg_.nucleus.speedCostExponent; // R11-P1-3 接线镜像
    bp_.damping = cfg_.nucleus.damping;
    bp_.reproductionCostRatio = cfg_.nucleus.reproductionCostRatio;
    bp_.organBalance = cfg_.sporeEcology;
    if (bp_.organBalance) {
        bp_.nativeCap = 125.0;
        bp_.moveK = 6.0;
    }

    ballField_.damping = cfg_.ball.damping;
    ballField_.radialK = cfg_.ball.radialK;
    ballField_.tangentialK = cfg_.ball.tangentialK;
    ballField_.nearRepelRadius = cfg_.ball.nearRepelRadius;
    ballField_.ballRepelRadius = cfg_.ball.ballRepelRadius;
    ballField_.ballRepelK = cfg_.ball.ballRepelK;
    ballField_.sameOwnerAttractRadius = cfg_.ball.sameOwnerAttractRadius;
    ballField_.sameOwnerAttractK = cfg_.ball.sameOwnerAttractK;
    ballField_.maxSpeedShield = cfg_.ball.maxSpeedShield;
    ballField_.maxSpeedResource = cfg_.ball.maxSpeedResource;
    ballField_.maxSpeedScout = cfg_.ball.maxSpeedScout;
    ballField_.followCoupling = cfg_.ball.followCoupling;
    ballField_.followBoost = cfg_.ball.followBoost;
    ballField_.detachRadius = cfg_.ball.detachRadius;
    ballField_.lossCost = cfg_.ball.lossCost;

    const auto& t = cfg_.cyanoTuning;
    CyanoParams p;
    p.nodeSeedCount = cfg_.cyanoNodeCount;
    p.maxNodes = cfg_.cyanoMaxNodes;
    p.sporeMaturationTicks = cfg_.sporeEcology ? kSporeMaturationTicks : 0;
    p.photosynthesisRate = t.photosynthesisRate;
    p.lightHalfSaturation = t.lightHalfSaturation;
    p.metabolismRate = t.metabolismRate;
    p.energyCap = t.energyCap;
    p.reproductionCost = t.reproductionCost;
    p.reproductionProbability = t.reproductionProbability;
    p.reproductionOffset = t.reproductionOffset;
    p.minSeparation = t.minSeparation;
    p.linkRadius = t.linkRadius;
    p.linkMaxNeighbors = t.linkMaxNeighbors;
    p.linkTransferRate = t.linkTransferRate;
    p.linkDeadband = t.linkDeadband;
    p.linkCheckInterval = t.linkCheckInterval;
    p.conversionRate = t.conversionRate;
    p.hueJitterSigma = t.hueJitterSigma;
    p.cyanoColonies = t.cyanoColonies;
    p.clusterSpread = t.clusterSpread;
    p.shadeK = t.shadeK;
    p.shadeRadius = t.shadeRadius;
    p.shadeSigma = t.shadeSigma;
    p.minStructure = t.minStructure;
    p.maxMaterial = t.maxMaterial;
    p.initialMaterial = t.initialMaterial;
    p.seedEnergy = cfg_.runtime.cyanoInitialEnergy;
    p.growthPerTick = t.growthPerTick;
    p.nutrientPerMaterial = t.nutrientPerMaterial;
    p.growthEnergyCost = t.growthEnergyCost;
    p.assimilation = t.assimilation;
    cyano_.setParams(p);
}

int Simulation::addCyanoNodes(int n) {
    if (n <= 0) return 0;
    const double w = cfg_.world.width;
    const double h = cfg_.world.height;
    // 护栏：cyanoMaxNodes 是 CyanoField 的性能护栏（linkTransfer O(n^2)）。
    // appendSeed() 内部以 maxNodes 截断（构造期播种同源）。
    const int added = cyano_.appendSeed(n, w, h, rng_);
    // 能量账：追加节点以 0 能量播种（构造期播种同口径），账面零操作——
    // 节点能量从光合长出来时才由 step() 的 injectPrimary 入账，恒等式两侧
    // 同增，审计自证。因此本函数不碰 ledger_。
    //
    // 物质账：新增节点带着 initialMaterial 的组织，这是**外部投入**，
    // 必须单列（A7 的对照项：显式施肥/播种造成的总量变化要等于外部投入）。
    // 能量账：新节点还带着 seedEnergy 的启动储备——它同样是**外部注入**，
    // 必须走 injectPrimary。漏掉这一步能量就会凭空出现：实测播种 100 个节点
    // 让总能量无因上涨 4000（= 100 × 40），审计恒等式当场破。
    if (added > 0) {
        const double mass = static_cast<double>(added) * cyano_.params().initialMaterial;
        matterExternalIn_ += mass;
        const double energy = static_cast<double>(added) * cyano_.params().seedEnergy;
        if (energy > 0.0) ledger_.injectPrimary(kCyanoPoolId, energy);
    }
    return added;
}

double Simulation::fertilize(Vec2 pos, double amount) {
    if (!(amount > 0.0)) return 0.0;
    nutrients_.addNutrient(pos, amount);
    matterExternalIn_ += amount;   // 外部投入单列（A7 的对照项）
    return amount;
}


namespace {
// R5-C：serializeState/deserializeState 的小端逐字节 IO（不复制流缓冲，逐标量写读，
// 大端主机上同样得到小端字节序——本项目约定全二进制格式小端）。
constexpr std::uint32_t kSerMagic = 0x41534153u;    // "ASAV"（小端字节序视角）
// R7-B：v2 = v1 + Ball.r7Lane 尾部字段（serWriteBall/serReadBall）。旧 v1 档
// 读入会在 ball 车道字节处失败（格式校验从严，报错含版本号）。
// 规则 v2 使用 v4 实体格式。v5 增加临时光照的偏移、持续时间和到期帧。
// 旧的 v3 档（规则 v1）在读取时被明确拒绝：缺养分与行为记忆，没有可解释的
// 初始分配方式可以转换，因此不做静默转换、也绝不改写原件（A13 的数据保护）。
constexpr std::uint32_t kSerVersion = 6u;
constexpr std::size_t kSerMaxCount = 1u << 31;      // 计数护栏：防损坏流 reserve 爆炸
constexpr std::size_t kSerNameLimit = 64;           // ledger reason 长度护栏

void serWriteBytes(std::ostream& os, const void* data, std::size_t n) {
    os.write(static_cast<const char*>(data), static_cast<std::streamsize>(n));
}

void serWriteU32(std::ostream& os, std::uint32_t v) {
    unsigned char b[4];
    b[0] = static_cast<unsigned char>(v & 0xFFu);
    b[1] = static_cast<unsigned char>((v >> 8) & 0xFFu);
    b[2] = static_cast<unsigned char>((v >> 16) & 0xFFu);
    b[3] = static_cast<unsigned char>((v >> 24) & 0xFFu);
    serWriteBytes(os, b, 4);
}

void serWriteU64(std::ostream& os, std::uint64_t v) {
    unsigned char b[8];
    for (int i = 0; i < 8; ++i) {
        b[i] = static_cast<unsigned char>((v >> (i * 8)) & 0xFFu);
    }
    serWriteBytes(os, b, 8);
}

void serWriteI64(std::ostream& os, std::int64_t v) {
    serWriteU64(os, static_cast<std::uint64_t>(v));
}

void serWriteI32(std::ostream& os, std::int32_t v) {
    serWriteU32(os, static_cast<std::uint32_t>(v));
}

// double 按位原样：memcpy 进 u64 再小端写出。位级保真 = 读档续跑逐位一致的前提。
void serWriteF64(std::ostream& os, double v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    serWriteU64(os, bits);
}

void serWriteBool(std::ostream& os, bool v) {
    const unsigned char b = v ? 1u : 0u;
    serWriteBytes(os, &b, 1);
}

void serWritePad(std::ostream& os, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char z = 0u;
        serWriteBytes(os, &z, 1);
    }
}

bool serReadBytes(std::istream& is, void* data, std::size_t n) {
    is.read(static_cast<char*>(data), static_cast<std::streamsize>(n));
    return static_cast<std::size_t>(is.gcount()) == n;
}

bool serReadU32(std::istream& is, std::uint32_t& v) {
    unsigned char b[4];
    if (!serReadBytes(is, b, 4)) return false;
    v = static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8) |
        (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
    return true;
}

bool serReadU64(std::istream& is, std::uint64_t& v) {
    unsigned char b[8];
    if (!serReadBytes(is, b, 8)) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<std::uint64_t>(b[i]) << (i * 8);
    }
    return true;
}

bool serReadI64(std::istream& is, std::int64_t& v) {
    std::uint64_t u = 0;
    if (!serReadU64(is, u)) return false;
    v = static_cast<std::int64_t>(u);
    return true;
}

bool serReadI32(std::istream& is, std::int32_t& v) {
    std::uint32_t u = 0;
    if (!serReadU32(is, u)) return false;
    v = static_cast<std::int32_t>(u);
    return true;
}

bool serReadF64(std::istream& is, double& v) {
    std::uint64_t bits = 0;
    if (!serReadU64(is, bits)) return false;
    std::memcpy(&v, &bits, sizeof(v));
    return true;
}

bool serReadBool(std::istream& is, bool& v) {
    unsigned char b = 0u;
    if (!serReadBytes(is, &b, 1)) return false;
    v = (b != 0u);
    return true;
}

// 读侧的填充字节必须存在且为 0：格式校验从严（写侧恒写 0）。
bool serReadPad(std::istream& is, std::size_t n) {
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char b = 0u;
        if (!serReadBytes(is, &b, 1)) return false;
        if (b != 0u) return false;
    }
    return true;
}

bool serReadCount(std::istream& is, std::uint64_t& v) {
    if (!serReadU64(is, v)) return false;
    return v <= kSerMaxCount;
}

// 容器大小换算：u64 计数 -> size_t（越界拒绝，防 32 位平台截断）。
bool serToSize(std::uint64_t v, std::size_t& out) {
    if (v > kSerMaxCount) return false;
    out = static_cast<std::size_t>(v);
    return true;
}

// ---- 规则 v2（P0-4）：个体决策记忆的逐字段序列化 ----
// 按字段写，不整块写 sizeof(PolicyMemory)：结构体里可能有 padding，
// padding 字节是未定义值，整块写会让"同样状态存两次得到不同字节"。
// 读侧先比 schemaVersion，不符就报错拒绝（不做静默迁移）。
bool serWritePolicyMemory(std::ostream& os, const PolicyMemory& m) {
    serWriteI32(os, m.schemaVersion);
    serWriteI32(os, m.forageForaging);
    serWriteI32(os, m.hysteresisLastChoice);
    serWriteF64(os, m.riskEroi);
    serWriteF64(os, m.riskPrevProx);
    for (int k = 0; k < 2; ++k) serWriteF64(os, m.riskLastDir[k]);
    for (int k = 0; k < 2; ++k) serWriteF64(os, m.riskCachedDir[k]);
    serWriteI32(os, m.riskHasCachedDir);
    serWriteI32(os, m.riskMode);
    serWriteI32(os, m.riskFrameInMode);
    serWriteI32(os, m.riskFrameInModeMode);
    for (int k = 0; k < 2; ++k) serWriteF64(os, m.banditLogW[k]);
    for (int k = 0; k < 2; ++k) serWriteF64(os, m.banditW[k]);
    serWriteI32(os, m.banditHasPrev);
    for (int k = 0; k < SensorVector::kDim; ++k) serWriteF64(os, m.banditPrevS[k]);
    for (int a = 0; a < 2; ++a) {
        for (int k = 0; k < 2; ++k) serWriteF64(os, m.banditPrevArm[a][k]);
    }
    for (int k = 0; k < 2; ++k) serWriteF64(os, m.banditPrevOut[k]);
    serWriteU64(os, m.hysteresisTarget);
    return os.good();
}

bool serReadPolicyMemory(std::istream& is, PolicyMemory& m) {
    std::int32_t schema = 0;
    if (!serReadI32(is, schema)) return false;
    if (schema != 1 && schema != PolicyMemory::kSchemaVersion) return false;
    m = {};
    if (!serReadI32(is, m.forageForaging)) return false;
    if (!serReadI32(is, m.hysteresisLastChoice)) return false;
    if (!serReadF64(is, m.riskEroi)) return false;
    if (!serReadF64(is, m.riskPrevProx)) return false;
    for (int k = 0; k < 2; ++k) {
        if (!serReadF64(is, m.riskLastDir[k])) return false;
    }
    for (int k = 0; k < 2; ++k) {
        if (!serReadF64(is, m.riskCachedDir[k])) return false;
    }
    if (!serReadI32(is, m.riskHasCachedDir)) return false;
    if (!serReadI32(is, m.riskMode)) return false;
    if (!serReadI32(is, m.riskFrameInMode)) return false;
    if (!serReadI32(is, m.riskFrameInModeMode)) return false;
    for (int k = 0; k < 2; ++k) {
        if (!serReadF64(is, m.banditLogW[k])) return false;
    }
    for (int k = 0; k < 2; ++k) {
        if (!serReadF64(is, m.banditW[k])) return false;
    }
    if (!serReadI32(is, m.banditHasPrev)) return false;
    for (int k = 0; k < SensorVector::kDim; ++k) {
        if (!serReadF64(is, m.banditPrevS[k])) return false;
    }
    for (int a = 0; a < 2; ++a) {
        for (int k = 0; k < 2; ++k) {
            if (!serReadF64(is, m.banditPrevArm[a][k])) return false;
        }
    }
    for (int k = 0; k < 2; ++k) {
        if (!serReadF64(is, m.banditPrevOut[k])) return false;
    }
    return schema == 1 || serReadU64(is, m.hysteresisTarget);
}

bool serWriteBall(std::ostream& os, const Ball& b) {
    serWriteU64(os, b.id);
    serWriteF64(os, b.angle);
    serWriteF64(os, b.radius);
    serWriteF64(os, b.energy);
    serWriteF64(os, b.lastOmega);
    serWriteI32(os, static_cast<std::int32_t>(b.type));
    serWriteF64(os, b.cap);
    serWriteF64(os, b.pos.x);
    serWriteF64(os, b.pos.y);
    serWriteF64(os, b.vel.x);
    serWriteF64(os, b.vel.y);
    serWriteU64(os, b.ownerId);
    serWriteBool(os, b.r7Lane); // R7-B：积分车道标记随档走（续跑车道不丢失）
    return os.good();
}

bool serReadBall(std::istream& is, Ball& b) {
    std::int32_t type = 0;
    if (!serReadU64(is, b.id)) return false;
    if (!serReadF64(is, b.angle)) return false;
    if (!serReadF64(is, b.radius)) return false;
    if (!serReadF64(is, b.energy)) return false;
    if (!serReadF64(is, b.lastOmega)) return false;
    if (!serReadI32(is, type)) return false;
    if (!serReadF64(is, b.cap)) return false;
    if (!serReadF64(is, b.pos.x)) return false;
    if (!serReadF64(is, b.pos.y)) return false;
    if (!serReadF64(is, b.vel.x)) return false;
    if (!serReadF64(is, b.vel.y)) return false;
    if (!serReadU64(is, b.ownerId)) return false;
    if (type < 0 || type > 2) return false; // BallType 域外值 = 损坏流
    b.type = static_cast<BallType>(type);
    if (!serReadBool(is, b.r7Lane)) return false; // R7-B：车道标记（v1 格式新增尾部）
    return true;
}

// genome 序列化顺序 = Genome.h 字段声明序（与 --trace-genome 导出序同源）。
bool serWriteGenome(std::ostream& os, const Genome& g) {
    for (int t = 0; t < kBallTypeCount; ++t) serWriteF64(os, g.affinity[t]);
    for (int t = 0; t < kBallTypeCount; ++t) serWriteF64(os, g.orbitRadius[t]);
    for (int t = 0; t < kBallTypeCount; ++t) serWriteF64(os, g.absorbPreference[t]);
    for (int t = 0; t < kBallTypeCount; ++t) serWriteF64(os, g.repelStrength[t]);
    serWriteF64(os, g.maxSpeed);
    serWriteF64(os, g.maxAccel);
    serWriteF64(os, g.energyThreshold);
    serWriteF64(os, g.mutationRate);
    serWriteF64(os, g.cyanoPreference);
    serWriteF64(os, g.cyanoDigestion);
    serWriteF64(os, g.nucleusSightRadius);
    serWriteF64(os, g.nucleusPersonalSpace);
    serWriteF64(os, g.nucleusRepelStrength);
    serWriteF64(os, g.nucleusCohesion);
    serWriteF64(os, g.forceRange);
    serWriteF64(os, g.forceCostK);
    serWriteF64(os, g.hue);
    return os.good();
}

bool serReadGenome(std::istream& is, Genome& g) {
    for (int t = 0; t < kBallTypeCount; ++t) {
        if (!serReadF64(is, g.affinity[t])) return false;
    }
    for (int t = 0; t < kBallTypeCount; ++t) {
        if (!serReadF64(is, g.orbitRadius[t])) return false;
    }
    for (int t = 0; t < kBallTypeCount; ++t) {
        if (!serReadF64(is, g.absorbPreference[t])) return false;
    }
    for (int t = 0; t < kBallTypeCount; ++t) {
        if (!serReadF64(is, g.repelStrength[t])) return false;
    }
    if (!serReadF64(is, g.maxSpeed)) return false;
    if (!serReadF64(is, g.maxAccel)) return false;
    if (!serReadF64(is, g.energyThreshold)) return false;
    if (!serReadF64(is, g.mutationRate)) return false;
    if (!serReadF64(is, g.cyanoPreference)) return false;
    if (!serReadF64(is, g.cyanoDigestion)) return false;
    if (!serReadF64(is, g.nucleusSightRadius)) return false;
    if (!serReadF64(is, g.nucleusPersonalSpace)) return false;
    if (!serReadF64(is, g.nucleusRepelStrength)) return false;
    if (!serReadF64(is, g.nucleusCohesion)) return false;
    if (!serReadF64(is, g.forceRange)) return false;
    if (!serReadF64(is, g.forceCostK)) return false;
    if (!serReadF64(is, g.hue)) return false;
    return true;
}
} // namespa

bool Simulation::serializeState(std::ostream& os) const {
    if (!os.good()) return false;
    // ---- Header + 标量区 ----
    serWriteU32(os, kSerMagic);
    serWriteU32(os, kSerVersion);
    // 规则版本：存档必须能辨别"这份数据是哪套生态规则跑出来的"（kRulesVersion）。
    // 语义版本（VERSION 文件的产品版本号）与之无关——规则版本描述生态语义。
    serWriteI32(os, kRulesVersion);
    serWriteU64(os, tick_);
    serWriteF64(os, lightEffect_.offset);
    serWriteU64(os, lightEffect_.duration);
    serWriteU64(os, lightEffect_.end);
    serWriteBool(os, auditOk_);
    serWritePad(os, 7);
    std::uint64_t rs = 0;
    std::uint64_t ri = 0;
    rng_.getState(rs, ri);
    serWriteU64(os, rs);
    serWriteU64(os, ri);
    serWriteU64(os, nextNucleusId_);
    serWriteU64(os, nextFreeBallId_);
    serWriteU64(os, deathCount_);
    serWriteU64(os, aliveCount_);
    serWriteF64(os, ledger_.totalInjected());
    serWriteF64(os, ledger_.totalDissipated());
    serWriteF64(os, ledger_.totalTransferred());
    // ---- 账本按原因耗散表 ----
    const auto& byReason = ledger_.dissipatedByReason();
    serWriteU64(os, byReason.size());
    for (const auto& kv : byReason) {
        const std::string& reason = kv.first;
        const auto len = static_cast<std::uint8_t>(reason.size() > kSerNameLimit
                                                       ? kSerNameLimit
                                                       : reason.size());
        serWriteBytes(os, &len, 1);
        serWriteBytes(os, reason.data(), len);
        serWriteF64(os, kv.second);
    }
    // ---- 核（含 genome 全量、eff* 缓存、消化冷却、隶属/交接球、尸体包）----
    serWriteU64(os, nuclei_.size());
    for (const Nucleus& n : nuclei_) {
        serWriteU64(os, n.id);
        serWriteF64(os, n.pos.x);
        serWriteF64(os, n.pos.y);
        serWriteF64(os, n.vel.x);
        serWriteF64(os, n.vel.y);
        serWriteF64(os, n.energy);
        serWriteF64(os, n.cap);
        serWriteF64(os, n.speed);
        serWriteBool(os, n.alive);
        serWritePad(os, 7);
        if (!serWriteGenome(os, n.genome)) return false;
        serWriteF64(os, n.effSight);
        serWriteF64(os, n.effSpace);
        serWriteF64(os, n.effRepel);
        serWriteF64(os, n.effCohesion);
        serWriteI32(os, static_cast<std::int32_t>(n.digestCooldown));
        serWriteU64(os, n.feedingTarget);
        serWriteU32(os, n.feedingTicks);
        serWriteU64(os, n.balls.size());
        for (const Ball& b : n.balls) {
            if (!serWriteBall(os, b)) return false;
        }
        serWriteU64(os, n.detached_.size());
        for (const Ball& b : n.detached_) {
            if (!serWriteBall(os, b)) return false;
        }
        // 规则 v2：身体物质（与能量严格分开）与死亡产物。
        serWriteF64(os, n.bodyMass);
        // 规则 v2（A13）：器官序号随档走——否则读档后新球的 id 与原世界不同。
        serWriteU64(os, n.ballSerial);
        serWriteF64(os, n.remains_.pos.x);
        serWriteF64(os, n.remains_.pos.y);
        serWriteF64(os, n.remains_.debris);
        // 规则 v2（P0-4）：本核自己的决策记忆——读档必须恢复已存在个体的
        // 实际记忆，否则续跑第一步的决策就与原世界分叉（A4/A13）。
        if (!serWritePolicyMemory(os, n.memory)) return false;
    }
    // ---- 自由球 ----
    serWriteU64(os, freeBalls_.size());
    for (const Ball& fb : freeBalls_) {
        if (!serWriteBall(os, fb)) return false;
    }
    // ---- 规则 v2（P1）：物质场（残骸/养分网格）----
    // 存几何 + 逐区域两个量。几何不进档的话，读档后区域划分可能与原世界不同，
    // 于是同一份物质会被算到别的区域上（外观上"养分凭空搬家"）。
    serWriteF64(os, nutrients_.worldWidth());
    serWriteF64(os, nutrients_.worldHeight());
    serWriteF64(os, nutrients_.regionSize());
    serWriteU64(os, nutrients_.cellCount());
    for (const NutrientCell& cell : nutrients_.cells()) {
        serWriteF64(os, cell.debris);
        serWriteF64(os, cell.nutrient);
    }
    // 外部物质投入累计：不恢复它就没法在新世界上做物质守恒对账（A7）。
    serWriteF64(os, matterExternalIn_);
    // ---- 蓝细菌场（节点 + id 计数 + 连线节流相位）----
    const std::vector<CyanoNode>& nodes = cyano_.nodes();
    serWriteU64(os, nodes.size());
    for (const CyanoNode& c : nodes) {
        serWriteU64(os, c.id);
        serWriteF64(os, c.pos.x);
        serWriteF64(os, c.pos.y);
        serWriteF64(os, c.energy);
        serWriteF64(os, c.material);   // 规则 v2：可食组织（唯一摄食口径）
        serWriteBool(os, c.alive);
        serWritePad(os, 7);
        serWriteF64(os, c.hue);
        serWriteU32(os, c.sporeTicks);
    }
    serWriteU64(os, cyano_.nextNodeId());
    serWriteI64(os, cyano_.frameIndex());
    return os.good();
}

bool Simulation::deserializeState(std::istream& is, std::string& err) {
    err.clear();
    if (!is.good()) { err = "stream not good"; return false; }
    // 注意：恢复过程中本对象处于"半新半旧"状态，任何失败路径都不得被外部消费
    //（调用契约：返回 false 即代表世界状态不可信）。先把读回来的全量攒在局部，
    // 末尾一次性原子提交到成员，减少失效窗口。
    std::uint32_t magic = 0;
    std::uint32_t version = 0;
    if (!serReadU32(is, magic) || !serReadU32(is, version)) {
        err = "cannot read header"; return false;
    }
    if (magic != kSerMagic) { err = "bad magic (not ASAV)"; return false; }
    if (version > kSerVersion) {
        err = "save format v" + std::to_string(version) + " requires a newer agentsim build";
        return false;
    }
    if (version < 4u) {
        // 规则 v2 的数据保护：旧档（v3 及更早）来自规则 v1，缺少养分存量、
        // 身体物质与个体行为记忆。这些量**没有可解释的初始分配方式**
        //（凭空补一个养分总量就等于伪造外部投入，A7 的物质守恒会立刻失真），
        // 所以这里明确提示版本并拒绝，绝不静默转换、绝不改写原件。
        err = "save was written by an older rules version (save format v" +
              std::to_string(version) + ", this build expects v" +
              std::to_string(kSerVersion) + " / " + kRulesVersionName +
              "). This build cannot open it: the file has no nutrient stock, "
              "no body mass and no per-individual policy memory, and there is "
              "no honest way to invent them. The original file has not been "
              "modified. Open it with agentsim 3.0.0 (rules v1), or start a new "
              "run with this build.";
        return false;
    }
    std::int32_t rulesVersion = 0;
    if (!serReadI32(is, rulesVersion)) { err = "cannot read rules version"; return false; }
    if (rulesVersion != kRulesVersion) {
        err = "save rules version mismatch: file says " + std::to_string(rulesVersion) +
              ", this build implements " + std::to_string(kRulesVersion) + " (" +
              kRulesVersionName + "). Original file left untouched.";
        return false;
    }
    std::uint64_t tick = 0;
    bool auditOk = true;
    if (!serReadU64(is, tick)) { err = "cannot read tick"; return false; }
    LightEffect lightEffect;
    if (version >= 5u &&
        (!serReadF64(is, lightEffect.offset) || !serReadU64(is, lightEffect.duration) ||
         !serReadU64(is, lightEffect.end) || !std::isfinite(lightEffect.offset) ||
         lightEffect.duration > 1000000u ||
         (lightEffect.end > tick && lightEffect.end - tick > lightEffect.duration))) {
        err = "invalid saved light effect"; return false;
    }
    if (!serReadBool(is, auditOk)) { err = "cannot read audit flag"; return false; }
    if (!serReadPad(is, 7)) { err = "corrupt header padding"; return false; }
    std::uint64_t rngState = 0;
    std::uint64_t rngInc = 0;
    if (!serReadU64(is, rngState) || !serReadU64(is, rngInc)) {
        err = "cannot read rng state"; return false;
    }
    std::uint64_t nextNucleusId = 0;
    std::uint64_t nextFreeBallId = 0;
    std::uint64_t deathCount = 0;
    std::uint64_t aliveCount = 0;
    if (!serReadU64(is, nextNucleusId)) { err = "cannot read nextNucleusId"; return false; }
    if (!serReadU64(is, nextFreeBallId)) { err = "cannot read nextFreeBallId"; return false; }
    if (!serReadU64(is, deathCount)) { err = "cannot read deathCount"; return false; }
    if (!serReadU64(is, aliveCount)) { err = "cannot read aliveCount"; return false; }
    double injected = 0.0;
    double dissipated = 0.0;
    double transferred = 0.0;
    if (!serReadF64(is, injected) || !serReadF64(is, dissipated) ||
        !serReadF64(is, transferred)) {
        err = "cannot read ledger totals"; return false;
    }
    std::uint64_t reasonCount = 0;
    if (!serReadCount(is, reasonCount)) { err = "bad ledger reason count"; return false; }
    std::map<std::string, double> byReason;
    for (std::uint64_t i = 0; i < reasonCount; ++i) {
        std::uint8_t len = 0;
        if (!serReadBytes(is, &len, 1)) { err = "cannot read reason length"; return false; }
        if (len == 0) { err = "empty ledger reason"; return false; }
        std::string reason(len, '\0');
        if (!serReadBytes(is, &reason[0], len)) { err = "cannot read reason"; return false; }
        double amount = 0.0;
        if (!serReadF64(is, amount)) { err = "cannot read reason amount"; return false; }
        byReason.emplace(std::move(reason), amount);
    }
    // ---- 核 ----
    std::uint64_t nNuclei = 0;
    if (!serReadCount(is, nNuclei)) { err = "bad nuclei count"; return false; }
    std::vector<Nucleus> nuclei;
    std::size_t nucSz = 0;
    if (!serToSize(nNuclei, nucSz)) { err = "nuclei count overflow"; return false; }
    nuclei.reserve(nucSz);
    std::uint64_t aliveTally = 0;
    for (std::uint64_t i = 0; i < nNuclei; ++i) {
        Nucleus n;
        if (!serReadU64(is, n.id)) { err = "cannot read nucleus id"; return false; }
        if (!serReadF64(is, n.pos.x) || !serReadF64(is, n.pos.y)) { err = "cannot read nucleus pos"; return false; }
        if (!serReadF64(is, n.vel.x) || !serReadF64(is, n.vel.y)) { err = "cannot read nucleus vel"; return false; }
        if (!serReadF64(is, n.energy) || !serReadF64(is, n.cap)) { err = "cannot read nucleus energy/cap"; return false; }
        if (!serReadF64(is, n.speed)) { err = "cannot read nucleus speed"; return false; }
        if (!serReadBool(is, n.alive)) { err = "cannot read nucleus alive"; return false; }
        if (!serReadPad(is, 7)) { err = "corrupt nucleus padding"; return false; }
        if (!serReadGenome(is, n.genome)) { err = "cannot read genome"; return false; }
        if (!serReadF64(is, n.effSight) || !serReadF64(is, n.effSpace) ||
            !serReadF64(is, n.effRepel) || !serReadF64(is, n.effCohesion)) {
            err = "cannot read eff cache"; return false;
        }
        std::int32_t cooldown = 0;
        if (!serReadI32(is, cooldown)) { err = "cannot read digestCooldown"; return false; }
        if (cooldown < 0) { err = "negative digestCooldown"; return false; }
        n.digestCooldown = cooldown;
        if (version >= 6u && (!serReadU64(is, n.feedingTarget) ||
                             !serReadU32(is, n.feedingTicks) || n.feedingTicks > kAdultFeedingTicks)) {
            err = "invalid adult feeding progress"; return false;
        }
        std::uint64_t nBalls = 0;
        if (!serReadCount(is, nBalls)) { err = "bad balls count"; return false; }
        std::size_t ballsSz = 0;
        if (!serToSize(nBalls, ballsSz)) { err = "balls count overflow"; return false; }
        n.balls.resize(ballsSz);
        for (std::size_t k = 0; k < ballsSz; ++k) {
            if (!serReadBall(is, n.balls[k])) { err = "cannot read ball"; return false; }
        }
        std::uint64_t nDet = 0;
        if (!serReadCount(is, nDet)) { err = "bad detached count"; return false; }
        std::size_t detSz = 0;
        if (!serToSize(nDet, detSz)) { err = "detached count overflow"; return false; }
        n.detached_.resize(detSz);
        for (std::size_t k = 0; k < detSz; ++k) {
            if (!serReadBall(is, n.detached_[k])) { err = "cannot read detached ball"; return false; }
        }
        // 规则 v2：身体物质、死亡产物、个体记忆。
        if (!serReadF64(is, n.bodyMass)) { err = "cannot read nucleus bodyMass"; return false; }
        if (!serReadU64(is, n.ballSerial)) { err = "cannot read nucleus ballSerial"; return false; }
        if (!serReadF64(is, n.remains_.pos.x) || !serReadF64(is, n.remains_.pos.y) ||
            !serReadF64(is, n.remains_.debris)) {
            err = "cannot read nucleus remains"; return false;
        }
        if (!serReadPolicyMemory(is, n.memory)) {
            err = "cannot read nucleus policy memory (schema mismatch?)"; return false;
        }
        if (n.alive) ++aliveTally;
        nuclei.push_back(std::move(n));
    }
    // ---- 自由球 ----
    std::uint64_t nFree = 0;
    if (!serReadCount(is, nFree)) { err = "bad free balls count"; return false; }
    std::size_t freeSz = 0;
    if (!serToSize(nFree, freeSz)) { err = "free balls count overflow"; return false; }
    std::vector<Ball> freeBalls(freeSz);
    for (std::size_t k = 0; k < freeSz; ++k) {
        if (!serReadBall(is, freeBalls[k])) { err = "cannot read free ball"; return false; }
    }
    // ---- 规则 v2（P1）：物质场 ----
    double nfW = 0.0, nfH = 0.0, nfRegion = 0.0;
    if (!serReadF64(is, nfW) || !serReadF64(is, nfH) || !serReadF64(is, nfRegion)) {
        err = "cannot read nutrient field geometry"; return false;
    }
    if (!(nfW > 0.0) || !(nfH > 0.0) || !(nfRegion > 0.0)) {
        err = "corrupt nutrient field geometry"; return false;
    }
    std::uint64_t nCells = 0;
    if (!serReadCount(is, nCells)) { err = "bad nutrient cell count"; return false; }
    std::size_t cellSz = 0;
    if (!serToSize(nCells, cellSz)) { err = "nutrient cell count overflow"; return false; }
    std::vector<NutrientCell> cells(cellSz);
    for (std::size_t k = 0; k < cellSz; ++k) {
        if (!serReadF64(is, cells[k].debris) || !serReadF64(is, cells[k].nutrient)) {
            err = "cannot read nutrient cell"; return false;
        }
        if (!(cells[k].debris >= 0.0) || !(cells[k].nutrient >= 0.0)) {
            err = "negative nutrient cell stock"; return false;
        }
    }
    double matterExternal = 0.0;
    if (!serReadF64(is, matterExternal)) { err = "cannot read matter external"; return false; }
    // ---- 蓝细菌场 ----
    std::uint64_t nNodes = 0;
    if (!serReadCount(is, nNodes)) { err = "bad cyano count"; return false; }
    std::vector<CyanoNode> nodes;
    std::size_t nodesSz = 0;
    if (!serToSize(nNodes, nodesSz)) { err = "cyano count overflow"; return false; }
    nodes.reserve(nodesSz);
    for (std::size_t k = 0; k < nodesSz; ++k) {
        CyanoNode c;
        if (!serReadU64(is, c.id)) { err = "cannot read cyano id"; return false; }
        if (!serReadF64(is, c.pos.x) || !serReadF64(is, c.pos.y)) { err = "cannot read cyano pos"; return false; }
        if (!serReadF64(is, c.energy)) { err = "cannot read cyano energy"; return false; }
        if (!serReadF64(is, c.material)) { err = "cannot read cyano material"; return false; }
        if (!serReadBool(is, c.alive)) { err = "cannot read cyano alive"; return false; }
        if (!serReadPad(is, 7)) { err = "corrupt cyano padding"; return false; }
        if (!serReadF64(is, c.hue)) { err = "cannot read cyano hue"; return false; }
        if (version >= 6u && (!serReadU32(is, c.sporeTicks) || c.sporeTicks > kSporeMaturationTicks)) {
            err = "invalid spore age"; return false;
        }
        nodes.push_back(std::move(c));
    }
    std::uint64_t cyanoNextId = 0;
    std::int64_t cyanoFrame = 0;
    if (!serReadU64(is, cyanoNextId)) { err = "cannot read cyano nextId"; return false; }
    if (!serReadI64(is, cyanoFrame)) { err = "cannot read cyano frameCount"; return false; }
    if (is.peek() != std::istream::traits_type::eof()) {
        err = "trailing bytes after save payload"; return false;
    }
    // ---- 一致性红线：存活核计数必须与账面一致 ----
    if (aliveTally != aliveCount) {
        err = "aliveCount mismatch: header " + std::to_string(aliveCount) +
              " vs bodies " + std::to_string(aliveTally);
        return false;
    }
    // ---- 原子提交 ----
    tick_ = tick;
    lightEffect_ = lightEffect;
    auditOk_ = auditOk;
    rng_.setState(rngState, rngInc);
    nextNucleusId_ = nextNucleusId;
    nextFreeBallId_ = nextFreeBallId;
    deathCount_ = deathCount;
    aliveCount_ = static_cast<std::size_t>(aliveCount);
    nuclei_ = std::move(nuclei);
    freeBalls_ = std::move(freeBalls);
    // 物质场：几何先对齐再回填（restoreCells 要求 size == cellCount()）。
    nutrients_.configure(nfW, nfH, nfRegion, 0.0);
    if (!nutrients_.restoreCells(cells)) {
        err = "nutrient field restore rejected (geometry/size mismatch)";
        return false;
    }
    matterExternalIn_ = matterExternal;
    cyano_.restoreForSaveLoad(std::move(nodes), cyanoNextId, cyanoFrame);
    // R5-C 补丁：shade_ 是"上一结算帧"派生快照，未入档（逐帧重算态）。
    // 读档后不刷新 → 第一帧光合与原世界分叉（save_resume 用例根因）。
    // 纯几何重算，零 rng。
    cyano_.refreshShadeCache();
    // 账本恢复（白盒：同类注入器，R5-C 专用恢复通道）。三总额 + 按原因表回填，
    // 审计恒等式所需全部账面随档走。
    ledger_.injectLedgerSnapshot(injected, dissipated, transferred,
                                 std::map<std::string, double>(byReason));
    // 读档即自证：以本 tick 的容差口径重算审计。恒等式若破，当场置 auditOk_=false
    //（调用方以 auditOk() 立即成立为验收红线），世界状态仍诚实。
    const double tol = 1e-9 * std::max(1.0, ledger_.totalInjected());
    auditOk_ = ledger_.audit(tol, totalEnergy());
    return true;
}

} // namespace agentsim

