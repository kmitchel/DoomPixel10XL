#include "gl_level_geom.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "third_party/earcut.hpp"

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;
// Preserves full DOOM fixed_t (16.16) resolution while merging exact/near-exact split vertices.
constexpr double kKeyScale = 65536.0;
constexpr double kMaxValidCoord = 1.0e12;
constexpr double kLoopAreaEps = 1.0e-6;
constexpr double kTriAreaEps = 1.0e-9;
constexpr double kOnEdgeEps = 1.0e-5;
constexpr double kClipEps = 1.0e-6;
constexpr double kClipDupEps = 1.0e-5;
constexpr double kMinSegLen = 1.0e-6;
constexpr double kWorldBound = 32768.0;
constexpr int kMaxBspDepth = 256;

struct QuantKey {
    int64_t x;
    int64_t y;

    bool operator==(const QuantKey& other) const noexcept {
        return x == other.x && y == other.y;
    }
};

struct QuantKeyHash {
    std::size_t operator()(const QuantKey& k) const noexcept {
        uint64_t h1 = static_cast<uint64_t>(k.x);
        uint64_t h2 = static_cast<uint64_t>(k.y);
        // SplitMix64 combine
        h1 += 0x9e3779b97f4a7c15ULL;
        h1 = (h1 ^ (h1 >> 30)) * 0xbf58476d1ce4e5b9ULL;
        h1 = (h1 ^ (h1 >> 27)) * 0x94d049bb133111ebULL;
        h1 ^= (h1 >> 31);
        h2 += 0x9e3779b97f4a7c15ULL;
        h2 = (h2 ^ (h2 >> 30)) * 0xbf58476d1ce4e5b9ULL;
        h2 = (h2 ^ (h2 >> 27)) * 0x94d049bb133111ebULL;
        h2 ^= (h2 >> 31);
        return static_cast<std::size_t>(h1 ^ (h2 * 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2)));
    }
};

static inline bool isFiniteVec(const GeomVec2& p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) &&
           std::abs(p.x) <= kMaxValidCoord && std::abs(p.y) <= kMaxValidCoord;
}

static inline bool tryMakeKey(const GeomVec2& p, QuantKey& out) noexcept {
    if (!isFiniteVec(p)) {
        return false;
    }
    out.x = static_cast<int64_t>(std::llround(p.x * kKeyScale));
    out.y = static_cast<int64_t>(std::llround(p.y * kKeyScale));
    return true;
}

static inline GeomVertex makeVertex(const GeomVec2& p) noexcept {
    return GeomVertex{
        static_cast<float>(p.x),
        static_cast<float>(-p.y),
        static_cast<float>(p.x / 64.0),
        static_cast<float>(-p.y / 64.0),
    };
}

// Emits a triangle with upward (+Y) CCW winding in OpenGL (x, z = -y) space.
// Note: (p1 - p0) x (p2 - p0) in OpenGL has Y component equal to DOOM 2D cross product:
//   e1.z * e2.x - e1.x * e2.z = (-dy1)*dx2 - dx1*(-dy2) = dx1*dy2 - dy1*dx2.
static inline void emitUpwardTriangle(
    std::vector<GeomVertex>& out,
    const GeomVec2& a,
    const GeomVec2& b,
    const GeomVec2& c) {
    if (!isFiniteVec(a) || !isFiniteVec(b) || !isFiniteVec(c)) {
        return;
    }
    const double cross = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    if (std::abs(cross) <= kTriAreaEps) {
        return;
    }
    if (cross > 0.0) {
        out.push_back(makeVertex(a));
        out.push_back(makeVertex(b));
        out.push_back(makeVertex(c));
    } else {
        out.push_back(makeVertex(a));
        out.push_back(makeVertex(c));
        out.push_back(makeVertex(b));
    }
}

struct HalfEdge {
    QuantKey fromKey;
    QuantKey toKey;
    GeomVec2 fromPt;
    GeomVec2 toPt;
};

struct LoopInfo {
    std::vector<GeomVec2> pts;
    double signedArea = 0.0;
    double absArea = 0.0;
    double minX = 0.0;
    double minY = 0.0;
    double maxX = 0.0;
    double maxY = 0.0;
};

static double computeSignedArea(const std::vector<GeomVec2>& pts) noexcept {
    const std::size_t n = pts.size();
    if (n < 3) {
        return 0.0;
    }
    double sum = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const GeomVec2& a = pts[i];
        const GeomVec2& b = pts[(i + 1) % n];
        sum += a.x * b.y - b.x * a.y;
    }
    return 0.5 * sum;
}

static bool pointOnSegment(const GeomVec2& p, const GeomVec2& a, const GeomVec2& b) noexcept {
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    const double lenSq = dx * dx + dy * dy;
    if (lenSq <= kOnEdgeEps * kOnEdgeEps) {
        const double pdx = p.x - a.x;
        const double pdy = p.y - a.y;
        return (pdx * pdx + pdy * pdy) <= kOnEdgeEps * kOnEdgeEps;
    }
    const double t = ((p.x - a.x) * dx + (p.y - a.y) * dy) / lenSq;
    if (t < -kOnEdgeEps || t > 1.0 + kOnEdgeEps) {
        return false;
    }
    const double projX = a.x + std::clamp(t, 0.0, 1.0) * dx;
    const double projY = a.y + std::clamp(t, 0.0, 1.0) * dy;
    const double ex = p.x - projX;
    const double ey = p.y - projY;
    return (ex * ex + ey * ey) <= kOnEdgeEps * kOnEdgeEps;
}

static bool pointOnRingBoundary(const GeomVec2& p, const std::vector<GeomVec2>& ring) noexcept {
    const std::size_t n = ring.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        if (pointOnSegment(p, ring[j], ring[i])) {
            return true;
        }
    }
    return false;
}

static bool pointInRing(const GeomVec2& p, const std::vector<GeomVec2>& ring) noexcept {
    bool inside = false;
    const std::size_t n = ring.size();
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = ring[i].x;
        const double yi = ring[i].y;
        const double xj = ring[j].x;
        const double yj = ring[j].y;
        if ((yi > p.y) != (yj > p.y)) {
            const double xIntersect = (xj - xi) * (p.y - yi) / (yj - yi) + xi;
            if (p.x < xIntersect) {
                inside = !inside;
            }
        }
    }
    return inside;
}

static bool isLoopInside(const LoopInfo& inner, const LoopInfo& outer) noexcept {
    if (outer.absArea <= inner.absArea + kLoopAreaEps) {
        return false;
    }
    if (inner.minX < outer.minX - kOnEdgeEps ||
        inner.maxX > outer.maxX + kOnEdgeEps ||
        inner.minY < outer.minY - kOnEdgeEps ||
        inner.maxY > outer.maxY + kOnEdgeEps) {
        return false;
    }

    // Prefer edge midpoints first so rings touching outer vertices still resolve cleanly.
    const std::size_t n = inner.pts.size();
    for (std::size_t i = 0; i < n; ++i) {
        const GeomVec2& a = inner.pts[i];
        const GeomVec2& b = inner.pts[(i + 1) % n];
        const GeomVec2 mid{0.5 * (a.x + b.x), 0.5 * (a.y + b.y)};
        if (!pointOnRingBoundary(mid, outer.pts)) {
            return pointInRing(mid, outer.pts);
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (!pointOnRingBoundary(inner.pts[i], outer.pts)) {
            return pointInRing(inner.pts[i], outer.pts);
        }
    }
    return false;
}

// Given an incoming directed edge (u -> v), choose the unused outgoing edge (v -> w)
// with the smallest positive CCW angle measured from the backward direction (u - v).
// Because a DOOM sector's interior lies to the RIGHT of its directed half-edges, this
// corresponds to the sharpest RIGHT turn, keeping touching pillars/figure-8s separate.
static int pickBestOutgoing(
    const std::vector<std::size_t>& candidates,
    const std::vector<HalfEdge>& edges,
    const std::vector<uint8_t>& used,
    const HalfEdge& incoming) noexcept {
    const double backAngle = std::atan2(incoming.fromPt.y - incoming.toPt.y,
                                        incoming.fromPt.x - incoming.toPt.x);
    int bestIdx = -1;
    double bestTurn = std::numeric_limits<double>::infinity();

    for (std::size_t edgeIdx : candidates) {
        if (used[edgeIdx]) {
            continue;
        }
        const HalfEdge& out = edges[edgeIdx];
        const double outAngle = std::atan2(out.toPt.y - out.fromPt.y,
                                           out.toPt.x - out.fromPt.x);
        double turn = outAngle - backAngle;
        while (turn <= 0.0) {
            turn += kTwoPi;
        }
        while (turn > kTwoPi) {
            turn -= kTwoPi;
        }
        if (turn < bestTurn) {
            bestTurn = turn;
            bestIdx = static_cast<int>(edgeIdx);
        }
    }
    return bestIdx;
}

static bool triangulateSectorPrimary(
    const std::vector<HalfEdge>& edges,
    std::vector<GeomVertex>& outVerts) {
    if (edges.empty()) {
        return true;
    }

    std::unordered_map<QuantKey, std::vector<std::size_t>, QuantKeyHash> outgoing;
    outgoing.reserve(edges.size());
    for (std::size_t i = 0; i < edges.size(); ++i) {
        outgoing[edges[i].fromKey].push_back(i);
    }

    std::vector<uint8_t> used(edges.size(), 0);
    std::vector<LoopInfo> loops;
    bool hasOpenEdges = false;

    std::vector<QuantKey> walkKeys;
    std::vector<GeomVec2> walkPts;
    std::vector<std::size_t> walkEdges;
    std::unordered_map<QuantKey, std::size_t, QuantKeyHash> keyToPos;

    for (std::size_t startIdx = 0; startIdx < edges.size(); ++startIdx) {
        if (used[startIdx]) {
            continue;
        }

        walkKeys.clear();
        walkPts.clear();
        walkEdges.clear();
        keyToPos.clear();

        used[startIdx] = 1;
        const HalfEdge& e0 = edges[startIdx];
        keyToPos[e0.fromKey] = 0;
        keyToPos[e0.toKey] = 1;
        walkKeys.push_back(e0.fromKey);
        walkKeys.push_back(e0.toKey);
        walkPts.push_back(e0.fromPt);
        walkPts.push_back(e0.toPt);
        walkEdges.push_back(startIdx);

        while (!walkEdges.empty()) {
            const QuantKey curKey = walkKeys.back();
            auto outIt = outgoing.find(curKey);
            if (outIt == outgoing.end()) {
                hasOpenEdges = true;
                break;
            }
            const int nextIdx = pickBestOutgoing(outIt->second, edges, used, edges[walkEdges.back()]);
            if (nextIdx < 0) {
                hasOpenEdges = true;
                break;
            }

            used[static_cast<std::size_t>(nextIdx)] = 1;
            const HalfEdge& nextEdge = edges[static_cast<std::size_t>(nextIdx)];
            auto posIt = keyToPos.find(nextEdge.toKey);
            if (posIt != keyToPos.end()) {
                const std::size_t cycleStart = posIt->second;
                LoopInfo loop;
                loop.pts.assign(walkPts.begin() + static_cast<std::ptrdiff_t>(cycleStart), walkPts.end());
                if (loop.pts.size() >= 3) {
                    loop.signedArea = computeSignedArea(loop.pts);
                    loop.absArea = std::abs(loop.signedArea);
                    if (loop.absArea > kLoopAreaEps) {
                        loop.minX = loop.maxX = loop.pts[0].x;
                        loop.minY = loop.maxY = loop.pts[0].y;
                        for (const GeomVec2& pt : loop.pts) {
                            loop.minX = std::min(loop.minX, pt.x);
                            loop.maxX = std::max(loop.maxX, pt.x);
                            loop.minY = std::min(loop.minY, pt.y);
                            loop.maxY = std::max(loop.maxY, pt.y);
                        }
                        loops.push_back(std::move(loop));
                    }
                }

                // Pop the extracted simple cycle back to cycleStart and continue walking if open.
                for (std::size_t k = cycleStart + 1; k < walkKeys.size(); ++k) {
                    keyToPos.erase(walkKeys[k]);
                }
                walkKeys.resize(cycleStart + 1);
                walkPts.resize(cycleStart + 1);
                walkEdges.resize(cycleStart);
            } else {
                keyToPos[nextEdge.toKey] = walkKeys.size();
                walkKeys.push_back(nextEdge.toKey);
                walkPts.push_back(nextEdge.toPt);
                walkEdges.push_back(static_cast<std::size_t>(nextIdx));
            }
        }
    }

    if (hasOpenEdges || loops.empty()) {
        return false;
    }

    // Determine nesting depth for each loop via point-in-polygon enclosure.
    // Even depth (0, 2, ...) => outer ring (islands inside holes are also outer rings).
    // Odd depth (1, 3, ...)  => hole assigned to its smallest-area enclosing even-depth ring.
    const std::size_t numLoops = loops.size();
    std::vector<int> depth(numLoops, 0);
    std::vector<std::vector<uint8_t>> encloses(numLoops, std::vector<uint8_t>(numLoops, 0));

    for (std::size_t i = 0; i < numLoops; ++i) {
        for (std::size_t j = 0; j < numLoops; ++j) {
            if (i == j) {
                continue;
            }
            if (isLoopInside(loops[i], loops[j])) {
                encloses[j][i] = 1;
                depth[i]++;
            }
        }
    }

    // Group odd-depth holes with their smallest-area enclosing even-depth outer ring.
    std::vector<std::vector<std::size_t>> outerHoles(numLoops);
    for (std::size_t i = 0; i < numLoops; ++i) {
        if ((depth[i] & 1) == 0) {
            continue;
        }
        int parent = -1;
        double bestArea = std::numeric_limits<double>::infinity();
        for (std::size_t j = 0; j < numLoops; ++j) {
            if (j == i || (depth[j] & 1) != 0) {
                continue;
            }
            if (encloses[j][i] && loops[j].absArea < bestArea) {
                bestArea = loops[j].absArea;
                parent = static_cast<int>(j);
            }
        }
        if (parent >= 0) {
            outerHoles[static_cast<std::size_t>(parent)].push_back(i);
        }
    }

    using Point = std::array<double, 2>;
    std::vector<std::vector<Point>> polygon;
    std::vector<GeomVec2> flatCoords;

    const std::size_t startVertCount = outVerts.size();
    for (std::size_t i = 0; i < numLoops; ++i) {
        if ((depth[i] & 1) != 0) {
            continue;
        }

        polygon.clear();
        flatCoords.clear();

        // Outer ring.
        {
            std::vector<Point> ring;
            ring.reserve(loops[i].pts.size());
            for (const GeomVec2& p : loops[i].pts) {
                ring.push_back(Point{p.x, p.y});
                flatCoords.push_back(p);
            }
            polygon.push_back(std::move(ring));
        }

        // Assigned holes.
        for (std::size_t holeIdx : outerHoles[i]) {
            std::vector<Point> ring;
            ring.reserve(loops[holeIdx].pts.size());
            for (const GeomVec2& p : loops[holeIdx].pts) {
                ring.push_back(Point{p.x, p.y});
                flatCoords.push_back(p);
            }
            polygon.push_back(std::move(ring));
        }

        const std::vector<uint32_t> indices = mapbox::earcut<uint32_t>(polygon);
        const std::size_t triCount = indices.size() / 3;
        for (std::size_t t = 0; t < triCount; ++t) {
            const uint32_t i0 = indices[t * 3 + 0];
            const uint32_t i1 = indices[t * 3 + 1];
            const uint32_t i2 = indices[t * 3 + 2];
            if (i0 >= flatCoords.size() || i1 >= flatCoords.size() || i2 >= flatCoords.size()) {
                continue;
            }
            emitUpwardTriangle(outVerts, flatCoords[i0], flatCoords[i1], flatCoords[i2]);
        }
    }

    return outVerts.size() > startVertCount;
}

// Sutherland-Hodgman clip against a DOOM partition half-plane.
// Matches R_PointOnSide: cross = dx * (y - py) - dy * (x - px).
// Front side (child 0, right of (dx, dy)) is cross <= 0; back side (child 1) is cross >= 0.
static std::vector<GeomVec2> clipPolygonByHalfPlane(
    const std::vector<GeomVec2>& poly,
    double px,
    double py,
    double dx,
    double dy,
    bool keepFront) {
    if (poly.size() < 3) {
        return {};
    }
    if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(dx) || !std::isfinite(dy)) {
        return poly;
    }
    const double len = std::hypot(dx, dy);
    if (len < kMinSegLen || !std::isfinite(len)) {
        return poly;
    }

    const double sign = keepFront ? -1.0 : 1.0;
    const double invLen = 1.0 / len;
    auto signedDist = [&](const GeomVec2& v) noexcept {
        return sign * (dx * (v.y - py) - dy * (v.x - px)) * invLen;
    };

    std::vector<GeomVec2> out;
    out.reserve(poly.size() + 2);

    const std::size_t n = poly.size();
    for (std::size_t i = 0; i < n; ++i) {
        const GeomVec2& a = poly[i];
        const GeomVec2& b = poly[(i + 1) % n];
        const double da = signedDist(a);
        const double db = signedDist(b);
        const bool inA = (da >= -kClipEps);
        const bool inB = (db >= -kClipEps);

        if (inA && inB) {
            out.push_back(b);
        } else if (inA && !inB) {
            const double denom = da - db;
            if (std::abs(denom) > 1.0e-18) {
                const double t = std::clamp(da / denom, 0.0, 1.0);
                out.push_back(GeomVec2{a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)});
            }
        } else if (!inA && inB) {
            const double denom = da - db;
            if (std::abs(denom) > 1.0e-18) {
                const double t = std::clamp(da / denom, 0.0, 1.0);
                out.push_back(GeomVec2{a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)});
            }
            out.push_back(b);
        }
    }

    // Remove nearly duplicate consecutive vertices.
    std::vector<GeomVec2> cleaned;
    cleaned.reserve(out.size());
    for (const GeomVec2& pt : out) {
        if (!isFiniteVec(pt)) {
            continue;
        }
        if (cleaned.empty() || std::hypot(pt.x - cleaned.back().x, pt.y - cleaned.back().y) > kClipDupEps) {
            cleaned.push_back(pt);
        }
    }
    if (cleaned.size() >= 2 &&
        std::hypot(cleaned.front().x - cleaned.back().x, cleaned.front().y - cleaned.back().y) <= kClipDupEps) {
        cleaned.pop_back();
    }
    if (cleaned.size() < 3) {
        return {};
    }
    return cleaned;
}

static void emitSubsectorFallback(
    int ssIdx,
    std::vector<GeomVec2> poly,
    const std::vector<uint8_t>& needsFallback,
    const std::vector<GeomVec2>& verts,
    const std::vector<GeomSubsector>& subsectors,
    const std::vector<GeomSeg>& segs,
    std::vector<std::vector<GeomVertex>>& fallbackVerts) {
    if (ssIdx < 0 || static_cast<std::size_t>(ssIdx) >= subsectors.size()) {
        return;
    }
    const GeomSubsector& ss = subsectors[static_cast<std::size_t>(ssIdx)];
    if (ss.sector < 0 || static_cast<std::size_t>(ss.sector) >= needsFallback.size()) {
        return;
    }
    if (!needsFallback[static_cast<std::size_t>(ss.sector)]) {
        return;
    }

    // Clip leaf polygon by each 1-sided seg inward half-plane (front side = right of v1 -> v2).
    if (ss.firstSeg >= 0 && ss.numSegs > 0) {
        const std::size_t endSeg = std::min(
            segs.size(),
            static_cast<std::size_t>(ss.firstSeg) + static_cast<std::size_t>(ss.numSegs));
        for (std::size_t sIdx = static_cast<std::size_t>(ss.firstSeg); sIdx < endSeg; ++sIdx) {
            const GeomSeg& seg = segs[sIdx];
            if (seg.backSector >= 0) {
                continue;
            }
            if (seg.v1 < 0 || seg.v2 < 0 ||
                static_cast<std::size_t>(seg.v1) >= verts.size() ||
                static_cast<std::size_t>(seg.v2) >= verts.size()) {
                continue;
            }
            const GeomVec2& v1 = verts[static_cast<std::size_t>(seg.v1)];
            const GeomVec2& v2 = verts[static_cast<std::size_t>(seg.v2)];
            if (!isFiniteVec(v1) || !isFiniteVec(v2)) {
                continue;
            }
            const double dx = v2.x - v1.x;
            const double dy = v2.y - v1.y;
            if (std::hypot(dx, dy) < kMinSegLen) {
                continue;
            }
            poly = clipPolygonByHalfPlane(poly, v1.x, v1.y, dx, dy, true);
            if (poly.size() < 3) {
                return;
            }
        }
    }

    if (poly.size() < 3 || std::abs(computeSignedArea(poly)) <= kLoopAreaEps) {
        return;
    }

    std::vector<GeomVertex>& dst = fallbackVerts[static_cast<std::size_t>(ss.sector)];
    for (std::size_t k = 1; k + 1 < poly.size(); ++k) {
        emitUpwardTriangle(dst, poly[0], poly[k], poly[k + 1]);
    }
}

static void traverseBspFallback(
    int nodeIdx,
    int depth,
    const std::vector<GeomVec2>& poly,
    const std::vector<uint8_t>& needsFallback,
    const std::vector<GeomVec2>& verts,
    const std::vector<GeomNode>& nodes,
    const std::vector<GeomSubsector>& subsectors,
    const std::vector<GeomSeg>& segs,
    std::vector<std::vector<GeomVertex>>& fallbackVerts) {
    if (depth > kMaxBspDepth || poly.size() < 3) {
        return;
    }
    if (nodeIdx < 0 || static_cast<std::size_t>(nodeIdx) >= nodes.size()) {
        return;
    }

    const GeomNode& node = nodes[static_cast<std::size_t>(nodeIdx)];
    if (!std::isfinite(node.x) || !std::isfinite(node.y) ||
        !std::isfinite(node.dx) || !std::isfinite(node.dy)) {
        return;
    }

    for (int side = 0; side < 2; ++side) {
        const bool keepFront = (side == 0);
        const std::vector<GeomVec2> childPoly =
            clipPolygonByHalfPlane(poly, node.x, node.y, node.dx, node.dy, keepFront);
        if (childPoly.size() < 3) {
            continue;
        }

        const int child = node.children[side];
        if (child < 0) {
            continue;
        }
        if ((static_cast<uint32_t>(child) & static_cast<uint32_t>(GEOM_NF_SUBSECTOR)) != 0u) {
            const int ssIdx = static_cast<int>(
                static_cast<uint32_t>(child) & ~static_cast<uint32_t>(GEOM_NF_SUBSECTOR));
            emitSubsectorFallback(ssIdx, childPoly, needsFallback, verts, subsectors, segs, fallbackVerts);
        } else {
            traverseBspFallback(child, depth + 1, childPoly, needsFallback, verts, nodes, subsectors, segs, fallbackVerts);
        }
    }
}

} // namespace

LevelFlatGeometry BuildLevelFlatGeometry(
    const std::vector<GeomVec2>& verts,
    const std::vector<GeomLine>& lines,
    int numSectors,
    const std::vector<GeomNode>& nodes,
    const std::vector<GeomSubsector>& subsectors,
    const std::vector<GeomSeg>& segs) {
    LevelFlatGeometry result;
    if (numSectors <= 0) {
        return result;
    }

    const std::size_t sectorCount = static_cast<std::size_t>(numSectors);
    result.sectors.resize(sectorCount, GeomSectorMesh{0u, 0u, false});

    // Bucket directed half-edges by sector, skipping self-referencing and degenerate edges.
    std::vector<std::vector<HalfEdge>> sectorEdges(sectorCount);
    for (const GeomLine& line : lines) {
        if (line.v1 < 0 || line.v2 < 0 ||
            static_cast<std::size_t>(line.v1) >= verts.size() ||
            static_cast<std::size_t>(line.v2) >= verts.size()) {
            continue;
        }
        const GeomVec2& p1 = verts[static_cast<std::size_t>(line.v1)];
        const GeomVec2& p2 = verts[static_cast<std::size_t>(line.v2)];
        QuantKey k1{};
        QuantKey k2{};
        if (!tryMakeKey(p1, k1) || !tryMakeKey(p2, k2) || k1 == k2) {
            continue;
        }

        const bool validFront = (line.frontSector >= 0 && line.frontSector < numSectors);
        const bool validBack = (line.backSector >= 0 && line.backSector < numSectors);

        // Skip self-referencing lines (frontSector == backSector).
        if (validFront && validBack && line.frontSector == line.backSector) {
            continue;
        }

        if (validFront) {
            sectorEdges[static_cast<std::size_t>(line.frontSector)].push_back(
                HalfEdge{k1, k2, p1, p2});
        }
        if (validBack) {
            sectorEdges[static_cast<std::size_t>(line.backSector)].push_back(
                HalfEdge{k2, k1, p2, p1});
        }
    }

    // Primary pass: per-sector loop stitching + earcut.
    std::vector<std::vector<GeomVertex>> primaryVerts(sectorCount);
    std::vector<uint8_t> needsFallback(sectorCount, 0);
    bool anyFallback = false;

    for (std::size_t s = 0; s < sectorCount; ++s) {
        if (sectorEdges[s].empty()) {
            continue;
        }
        if (!triangulateSectorPrimary(sectorEdges[s], primaryVerts[s]) || primaryVerts[s].empty()) {
            primaryVerts[s].clear();
            needsFallback[s] = 1;
            anyFallback = true;
        }
    }

    // Fallback pass: single BSP half-plane clipping traversal for any sector that needed it.
    std::vector<std::vector<GeomVertex>> fallbackVerts(sectorCount);
    if (anyFallback && !subsectors.empty()) {
        const std::vector<GeomVec2> initialBox = {
            GeomVec2{-kWorldBound, -kWorldBound},
            GeomVec2{ kWorldBound, -kWorldBound},
            GeomVec2{ kWorldBound,  kWorldBound},
            GeomVec2{-kWorldBound,  kWorldBound},
        };
        if (nodes.empty()) {
            if (subsectors.size() == 1) {
                emitSubsectorFallback(0, initialBox, needsFallback, verts, subsectors, segs, fallbackVerts);
            }
        } else {
            traverseBspFallback(
                static_cast<int>(nodes.size()) - 1,
                0,
                initialBox,
                needsFallback,
                verts,
                nodes,
                subsectors,
                segs,
                fallbackVerts);
        }
    }

    // Pack all sectors contiguously into result.vertices.
    std::size_t totalVerts = 0;
    for (std::size_t s = 0; s < sectorCount; ++s) {
        totalVerts += needsFallback[s] ? fallbackVerts[s].size() : primaryVerts[s].size();
    }
    result.vertices.reserve(totalVerts);

    for (std::size_t s = 0; s < sectorCount; ++s) {
        const uint32_t firstVertex = static_cast<uint32_t>(result.vertices.size());
        const bool usedFallback = (needsFallback[s] != 0);
        const std::vector<GeomVertex>& src = usedFallback ? fallbackVerts[s] : primaryVerts[s];

        // Ensure GL_TRIANGLES multiple-of-3 invariant.
        const std::size_t alignedCount = (src.size() / 3) * 3;
        if (alignedCount > 0) {
            result.vertices.insert(
                result.vertices.end(),
                src.begin(),
                src.begin() + static_cast<std::ptrdiff_t>(alignedCount));
        }

        result.sectors[s] = GeomSectorMesh{
            firstVertex,
            static_cast<uint32_t>(alignedCount),
            usedFallback,
        };
        if (usedFallback) {
            result.fallbackCount++;
        }
    }

    return result;
}
