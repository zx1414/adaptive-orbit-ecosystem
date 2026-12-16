#include "test_framework.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "core/TorusGrid.h"
#include "environment/CyanoNode.h"
#include "perception/AgentSensors.h"

namespace {
using namespace agentsim;

TEST(torus_grid_covers_seams_without_repeating_cells) {
    PCG32 rng(91);
    TorusGrid grid;
    for (Vec2 world : {Vec2{5, 7}, Vec2{65, 130}, Vec2{1024, 512}, Vec2{931, 61}}) {
        std::vector<Vec2> points{{0, 0}, {world.x - 0.2, world.y - 0.2}};
        while (points.size() < 150)
            points.push_back({rng.nextDouble() * world.x, rng.nextDouble() * world.y});
        grid.reset(world.x, world.y, 14, points.size());
        for (std::size_t i = 0; i < points.size(); ++i) grid.add(i, points[i]);
        for (double radius : {0.0, 0.5, 14.0, 17.5, 140.0, 3000.0}) {
            for (const Vec2 center : points) {
                std::vector<int> visits(points.size());
                grid.nearby(center, radius, [&](std::size_t i) { ++visits[i]; });
                bool ok = true;
                for (std::size_t i = 0; i < points.size(); ++i) {
                    if (visits[i] > 1 || (!visits[i] &&
                        torusDistance(center, points[i], world.x, world.y) <= radius)) ok = false;
                }
                CHECK(ok);
            }
        }
    }
}

TEST(grid_sensing_matches_linear_scan_with_ties_and_overlapping_scouts) {
    SimConfig cfg;
    AgentEnvironment env(cfg);
    std::vector<CyanoNode> nodes;
    TorusGrid grid;
    for (const Vec2 pos : {Vec2{2, 0}, Vec2{0, 2}, Vec2{1022, 0}, Vec2{0, 510},
                           Vec2{1, 0}, Vec2{100, 0}, Vec2{1000, 500}}) {
        CyanoNode node;
        node.pos = pos;
        node.id = nodes.size() + 1;
        nodes.push_back(node);
    }
    nodes[4].material = 0;
    nodes[1].sporeTicks = 1;
    grid.reset(cfg.world.width, cfg.world.height, 14, nodes.size());
    for (std::size_t i = 0; i < nodes.size(); ++i) grid.add(i, nodes[i].pos);
    const std::vector<ScoutSample> scouts{{{0, 0}, 130}, {{100, 0}, 105}};
    const auto edible = [](const CyanoNode& n) { return n.material; };
    for (Vec2 pos : {Vec2{}, Vec2{999, 100}, Vec2{123, 200}}) {
        PCG32 a(41), b(41);
        const auto ref = sense(env, pos, {1, 2}, 3, cfg.policy, &a, nodes, {}, nullptr,
                               0, {}, 0.75, {}, scouts, edible);
        const auto fast = sense(env, pos, {1, 2}, 3, cfg.policy, &b, nodes, {}, nullptr,
                                0, {}, 0.75, {}, scouts, edible, &grid);
        CHECK(ref.foodIds == fast.foodIds);
        CHECK(ref.foodDistance == fast.foodDistance);
        CHECK(ref.foodIsSpore == fast.foodIsSpore);
        for (int i = 0; i < SensorVector::kDim; ++i) CHECK(ref[i] == fast[i]);
        CHECK(a.nextUint32() == b.nextUint32());
        if (pos.x == 0) {
            CHECK(fast.foodIds[0] == 1);
            CHECK(fast.foodIds[1] == 2);
            CHECK(fast.foodIds[2] == 3);
        }
    }
}

// Independent all-pairs implementation. The exact order affects both the
// rounding of the shade sum and the energy available to later neighbors.
TEST(grid_link_transfer_matches_all_pairs) {
    for (Vec2 world : {Vec2{98, 79}, Vec2{1024, 512}, Vec2{750, 69}}) {
        PCG32 rng(7722);
        CyanoParams p;
        CyanoField field(p);
        field.seed(256, world.x, world.y, rng);
        auto nodes = field.nodes();
        for (auto& node : nodes) {
            node.energy = rng.nextDouble() * 100;
            if (node.id % 5 == 0) node.sporeTicks = 25;
            if (node.id % 13 == 0) node.alive = false;
        }
        nodes[0].pos = {0, 0};
        nodes[1].pos = {1, 0};
        nodes[2].pos = {world.x - 1, 0};
        for (int cap : {0, 1, 3, 15}) {
            p.linkMaxNeighbors = cap;
            p.linkRadius = 35;
            p.shadeRadius = 60;
            field.setParams(p);
            field.restoreForSaveLoad(nodes, 257, 0);
            field.linkTransfer();
            std::vector<double> shade(nodes.size());
            std::vector<std::vector<std::pair<double, std::size_t>>> choices(nodes.size());
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                if (!nodes[i].isProducer()) continue;
                for (std::size_t j = 0; j < nodes.size(); ++j) {
                    if (i == j || !nodes[j].isProducer()) continue;
                    const auto d = torusDistance(nodes[i].pos, nodes[j].pos, world.x, world.y);
                    if (d < p.shadeRadius)
                        shade[i] += std::exp(-(d * d) / (2.0 * p.shadeSigma * p.shadeSigma));
                    if (d <= p.linkRadius) choices[i].emplace_back(d, j);
                }
                auto& list = choices[i];
                std::sort(list.begin(), list.end());
                if (list.size() > static_cast<std::size_t>(cap)) list.resize(cap);
            }
            auto expected = nodes;
            std::vector<std::pair<EntityId, EntityId>> links;
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                for (const auto& entry : choices[i]) {
                    const auto j = entry.second;
                    if (j <= i || std::none_of(choices[j].begin(), choices[j].end(),
                        [i](const auto& back) { return back.second == i; })) continue;
                    auto& a = expected[i];
                    auto& b = expected[j];
                    const double diff = a.energy - b.energy;
                    if (std::abs(diff) <= p.linkDeadband) continue;
                    a.energy -= diff * p.linkTransferRate;
                    b.energy += diff * p.linkTransferRate;
                    links.emplace_back(a.id, b.id);
                }
            }
            CHECK(field.links() == links);
            CHECK(field.shadeCache() == shade);
            for (std::size_t i = 0; i < nodes.size(); ++i)
                CHECK(field.nodes()[i].energy == expected[i].energy);
            field.refreshShadeCache();
            CHECK(field.shadeCache() == shade);
        }
    }
}
} // namespace
