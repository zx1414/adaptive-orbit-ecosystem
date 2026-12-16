// agentsim - core/Vec2.h
// 二维向量与 Torus（环形拓扑）几何辅助。仅依赖 <cmath>。（S1：最小环距）
#pragma once
#include <cmath>

namespace agentsim {

struct Vec2 {
    double x = 0.0;
    double y = 0.0;
};

// 把坐标卷回 [0, w) x [0, h)。w/h <= 0 时对应分量原样返回。
inline Vec2 wrap(Vec2 v, double w, double h) {
    Vec2 r = v;
    if (w > 0.0) {
        if (std::abs(v.x) >= w) r.x = std::fmod(v.x, w);
        if (r.x < 0.0) r.x += w;
        if (r.x >= w) r.x -= w; // 数值容错
    }
    if (h > 0.0) {
        if (std::abs(v.y) >= h) r.y = std::fmod(v.y, h);
        if (r.y < 0.0) r.y += h;
        if (r.y >= h) r.y -= h;
    }
    return r;
}

// 最小环距位移向量：从 a 到 b 的最短缠绕位移，分量落在 [-w/2, w/2] / [-h/2, h/2] 内。
inline Vec2 torusDelta(Vec2 a, Vec2 b, double w, double h) {
    Vec2 d;
    d.x = b.x - a.x;
    d.y = b.y - a.y;
    if (w > 0.0) {
        // For positions already inside the world, fmod would return d unchanged.
        if (std::abs(d.x) >= w) d.x = std::fmod(d.x, w);
        if (d.x > w * 0.5) d.x -= w;
        else if (d.x < -w * 0.5) d.x += w;
    }
    if (h > 0.0) {
        if (std::abs(d.y) >= h) d.y = std::fmod(d.y, h);
        if (d.y > h * 0.5) d.y -= h;
        else if (d.y < -h * 0.5) d.y += h;
    }
    return d;
}

// 仅用于调用方保证两个位置都已卷回 [0,w) x [0,h) 的热循环。
// 此时每一维都最多跨一条边界，可以省去检测多次卷绕的分支。
inline Vec2 torusDeltaWrapped(Vec2 a, Vec2 b, double w, double h) {
    Vec2 d;
    d.x = b.x - a.x;
    d.y = b.y - a.y;
    if (w > 0.0) {
        const double hw = w * 0.5;
        if (d.x > hw) d.x -= w;
        else if (d.x < -hw) d.x += w;
    }
    if (h > 0.0) {
        const double hh = h * 0.5;
        if (d.y > hh) d.y -= h;
        else if (d.y < -hh) d.y += h;
    }
    return d;
}

// 最小环距标量长度（跨边界取最短缠绕路径）。
inline double torusDistance(Vec2 a, Vec2 b, double w, double h) {
    Vec2 d = torusDelta(a, b, w, h);
    return std::sqrt(d.x * d.x + d.y * d.y);
}

inline double dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }

inline double length(Vec2 v) { return std::sqrt(dot(v, v)); }

// 归一化；零向量安全（返回 {0,0}）。
inline Vec2 normalized(Vec2 v) {
    const double len = length(v);
    if (len <= 0.0) return Vec2{0.0, 0.0};
    return Vec2{v.x / len, v.y / len};
}

} // namespace agentsim
