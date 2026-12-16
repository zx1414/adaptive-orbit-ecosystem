#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

#include "core/Vec2.h"

namespace agentsim {

// Broad phase only. The caller still checks the exact torus distance and
// resolves ties by the original entity index, independently of bucket order.
class TorusGrid {
public:
    void reset(double width, double height, double cellSize, std::size_t count) {
        // Bound the empty space cost even for sparse or very large worlds.
        const int limit = 1 + static_cast<int>(2.0 * std::sqrt(static_cast<double>(count)));
        x_ = Axis(width, cellSize, limit);
        y_ = Axis(height, cellSize, limit);
        heads_.assign(static_cast<std::size_t>(x_.count) * y_.count, empty);
        next_.resize(count);
    }

    void add(std::size_t i, Vec2 position) {
        auto& head = heads_[slot(x_.cell(position.x), y_.cell(position.y))];
        next_[i] = head;
        head = i;
    }

    template<class Visit>
    void nearby(Vec2 position, double radius, Visit visit) const {
        const auto xs = x_.range(position.x, radius);
        const auto ys = y_.range(position.y, radius);
        for (int y = ys.first; y < ys.end; ++y) {
            for (int x = xs.first; x < xs.end; ++x) {
                const auto head = heads_[slot(x % x_.count, y % y_.count)];
                for (auto i = head; i != empty; i = next_[i]) visit(i);
            }
        }
    }

private:
    static constexpr std::size_t empty = static_cast<std::size_t>(-1);
    struct Axis {
        int count = 1;
        double size = 1.0;

        Axis() = default;
        Axis(double extent, double target, int limit) {
            if (extent > 0 && target > 0) {
                count = static_cast<int>(std::clamp(extent / target, 1.0, static_cast<double>(limit)));
                size = extent / count;
            }
        }

        // Entity positions are already wrapped. Equal-width cells avoid a
        // narrow last cell that could hide neighbors across the seam.
        int cell(double position) const {
            const double scaled = position / size;
            if (!(scaled > 0)) return 0;
            return scaled >= count ? count - 1 : static_cast<int>(scaled);
        }

        struct Range { int first, end; };
        Range range(double position, double radius) const {
            // A large radius (or a tiny world) must visit each cell only once.
            if (count <= 3 || !(radius >= 0 && radius < size * (count / 2))) return {0, count};
            const int reach = (std::max)(1, static_cast<int>(std::ceil(radius / size)));
            if (2 * reach + 1 >= count) return {0, count};
            const int first = cell(position) + count - reach;
            return {first, first + 2 * reach + 1};
        }
    };

    std::size_t slot(int x, int y) const {
        return static_cast<std::size_t>(y) * x_.count + x;
    }

    Axis x_, y_;
    std::vector<std::size_t> heads_, next_;
};

} // namespace agentsim
