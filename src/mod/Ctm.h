#pragma once

// OptiFine connected textures (CTM): tile choice from the neighbours of a face.
// The index tables follow Continuity (PepperCode1/Continuity, LGPL-3.0), which matches OptiFine.
// Shared by the converter (ctm_compact expansion) and the renderer (tile choice per face).

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace jpb::ctm {

enum class Method : int { Ctm = 0, Horizontal, Vertical, HorizontalVertical, VerticalHorizontal, Top, Random, Repeat, Fixed };

// Bit values (neighbours seen from outside the face, image orientation):
// 128 64  32
// 1   *   16
// 2   4   8
inline constexpr std::array<int, 256> kCtmIndex{
    0,  3,  0,  3,  12, 5,  12, 15, 0,  3,  0,  3,  12, 5,  12, 15, 1,  2,  1,  2,  4,  7,  4,  29, 1,  2,  1,  2,  13, 31, 13, 14,
    0,  3,  0,  3,  12, 5,  12, 15, 0,  3,  0,  3,  12, 5,  12, 15, 1,  2,  1,  2,  4,  7,  4,  29, 1,  2,  1,  2,  13, 31, 13, 14,
    36, 17, 36, 17, 24, 19, 24, 43, 36, 17, 36, 17, 24, 19, 24, 43, 16, 18, 16, 18, 6,  46, 6,  21, 16, 18, 16, 18, 28, 9,  28, 22,
    36, 17, 36, 17, 24, 19, 24, 43, 36, 17, 36, 17, 24, 19, 24, 43, 37, 40, 37, 40, 30, 8,  30, 34, 37, 40, 37, 40, 25, 23, 25, 45,
    0,  3,  0,  3,  12, 5,  12, 15, 0,  3,  0,  3,  12, 5,  12, 15, 1,  2,  1,  2,  4,  7,  4,  29, 1,  2,  1,  2,  13, 31, 13, 14,
    0,  3,  0,  3,  12, 5,  12, 15, 0,  3,  0,  3,  12, 5,  12, 15, 1,  2,  1,  2,  4,  7,  4,  29, 1,  2,  1,  2,  13, 31, 13, 14,
    36, 39, 36, 39, 24, 41, 24, 27, 36, 39, 36, 39, 24, 41, 24, 27, 16, 42, 16, 42, 6,  20, 6,  10, 16, 42, 16, 42, 28, 35, 28, 44,
    36, 39, 36, 39, 24, 41, 24, 27, 36, 39, 36, 39, 24, 41, 24, 27, 37, 38, 37, 38, 30, 11, 30, 32, 37, 38, 37, 38, 25, 33, 25, 26,
};

// horizontal / vertical: bit 1 = left (down), bit 2 = right (up)
inline constexpr std::array<int, 4> kLineIndex{3, 2, 0, 1};

// horizontal+vertical, used when there is no horizontal neighbour. Bits:
// 32  16  8
//     *
// 1   2   4
inline constexpr std::array<int, 64> kHorizontalVerticalIndex{
    3, 3, 6, 3, 3, 3, 3, 3, 3, 3, 6, 3, 3, 3, 3, 3, 4, 4, 5, 4, 4, 4, 4, 4, 3, 3, 6, 3, 3, 3, 3, 3,
    3, 3, 6, 3, 3, 3, 3, 3, 3, 3, 6, 3, 3, 3, 3, 3, 3, 3, 6, 3, 3, 3, 3, 3, 3, 3, 6, 3, 3, 3, 3, 3,
};
// vertical+horizontal, used when there is no vertical neighbour. Bits:
// 32     16
// 1   *   8
// 2       4
inline constexpr std::array<int, 64> kVerticalHorizontalIndex{
    3, 6, 3, 3, 3, 6, 3, 3, 4, 5, 4, 4, 3, 6, 3, 3, 3, 6, 3, 3, 3, 6, 3, 3, 3, 6, 3, 3, 3, 6, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
};

// Directions on a face in image space: left, down, right, up (world offsets).
// Faces in Bedrock order: down, up, north, south, west, east.
struct Offset {
    int x, y, z;
};
inline constexpr Offset kFaceNormal[6]{
    {0, -1, 0},
    {0, 1,  0},
    {0, 0,  -1},
    {0, 0,  1},
    {-1, 0, 0},
    {1,  0, 0}
};
inline constexpr std::array<Offset, 4> kFaceDirections[6]{
    {{{-1, 0, 0}, {0, 0, -1}, {1, 0, 0}, {0, 0, 1}}},  // down: image top is south
    {{{-1, 0, 0}, {0, 0, 1}, {1, 0, 0}, {0, 0, -1}}},  // up: image top is north
    {{{1, 0, 0}, {0, -1, 0}, {-1, 0, 0}, {0, 1, 0}}},  // north
    {{{-1, 0, 0}, {0, -1, 0}, {1, 0, 0}, {0, 1, 0}}},  // south
    {{{0, 0, -1}, {0, -1, 0}, {0, 0, 1}, {0, 1, 0}}},  // west
    {{{0, 0, 1}, {0, -1, 0}, {0, 0, -1}, {0, 1, 0}}},  // east
};

// connects(dx, dy, dz): whether the block at that offset connects to this face.
using Connects = std::function<bool(int, int, int)>;

inline bool test(Connects const& connects, Offset a, bool innerSeams, int face) {
    if (!connects(a.x, a.y, a.z)) return false;
    if (!innerSeams) return true;
    auto n = kFaceNormal[face];
    return !connects(a.x + n.x, a.y + n.y, a.z + n.z);
}
inline bool test(Connects const& connects, Offset a, Offset b, bool innerSeams, int face) {
    return test(connects, Offset{a.x + b.x, a.y + b.y, a.z + b.z}, innerSeams, face);
}

// 8-neighbour bit set for the 47-tile method
inline int connections(Connects const& connects, int face, bool innerSeams) {
    auto const& d = kFaceDirections[face];
    int         c = 0;
    for (int i = 0; i < 4; ++i)
        if (test(connects, d[i], innerSeams, face)) c |= 1 << (i * 2);
    for (int i = 0; i < 4; ++i) {
        int j = (i + 1) % 4;
        if ((c >> (i * 2) & 1) && (c >> (j * 2) & 1) && test(connects, d[i], d[j], innerSeams, face)) c |= 1 << (i * 2 + 1);
    }
    return c;
}

// Compact (5-tile) quadrant: 0 top-left, 1 bottom-left, 2 bottom-right, 3 top-right -> compact tile 0..4
inline int compactQuadrantTile(int quadrant, int connections) {
    int  index1 = quadrant, index2 = (quadrant + 3) % 4;
    bool c1 = (connections >> (index1 * 2)) & 1, c2 = (connections >> (index2 * 2)) & 1;
    if (c1 && c2) return ((connections >> (index2 * 2 + 1)) & 1) ? 1 : 4;
    if (c1) return 3 - quadrant % 2;
    if (c2) return 2 + quadrant % 2;
    return 0;
}

// For each of the 47 tiles, one connection set that selects it (used to build tiles from a compact set)
inline std::array<int, 47> representativeConnections() {
    std::array<int, 47> out{};
    out.fill(-1);
    for (int c = 0; c < 256; ++c)
        if (out[kCtmIndex[c]] < 0) out[kCtmIndex[c]] = c;
    return out;
}

inline uint32_t mix(int x, int y, int z, int face) {
    uint32_t h = uint32_t(x) * 0x9E3779B1u ^ uint32_t(y) * 0x85EBCA77u ^ uint32_t(z) * 0xC2B2AE3Du ^ uint32_t(face) * 0x27D4EB2Fu;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}

struct Rule {
    Method                method = Method::Ctm;
    std::vector<int>      tiles;   // index into the rule's tile names; -1 keeps the face texture (<default>/<skip>)
    std::vector<int>      weights; // random: per tile
    int                   width = 1, height = 1;
    bool                  innerSeams = false;
    uint8_t               faces = 0x3F; // bit per Bedrock face
};

// Tile slot for one face, or -1 to keep the original texture
inline int choose(Rule const& r, Connects const& connects, int face, int x, int y, int z) {
    if (!(r.faces >> face & 1) || r.tiles.empty()) return -1;
    auto pick = [&](int i) { return i >= 0 && i < (int)r.tiles.size() ? r.tiles[i] : -1; };
    auto const& d = kFaceDirections[face];
    switch (r.method) {
    case Method::Ctm:
        return pick(kCtmIndex[connections(connects, face, r.innerSeams)]);
    case Method::Horizontal:
    case Method::HorizontalVertical: {
        int c = (test(connects, d[0], r.innerSeams, face) ? 1 : 0) | (test(connects, d[2], r.innerSeams, face) ? 2 : 0);
        if (c || r.method == Method::Horizontal) return pick(kLineIndex[c]);
        int s = 0;
        for (int i = 0; i < 2; ++i) {
            auto dir = d[i * 2 + 1];
            if (!test(connects, dir, r.innerSeams, face)) continue;
            s |= 1 << (i * 3 + 1);
            for (int j = 0; j < 2; ++j)
                if (test(connects, dir, d[((i + j) % 2) * 2], r.innerSeams, face)) s |= 1 << (i * 3 + j * 2);
        }
        return pick(kHorizontalVerticalIndex[s]);
    }
    case Method::Vertical:
    case Method::VerticalHorizontal: {
        int c = (test(connects, d[1], r.innerSeams, face) ? 1 : 0) | (test(connects, d[3], r.innerSeams, face) ? 2 : 0);
        if (c || r.method == Method::Vertical) return pick(kLineIndex[c]);
        int s = 0;
        for (int i = 0; i < 2; ++i) {
            auto dir = d[i * 2];
            if (!test(connects, dir, r.innerSeams, face)) continue;
            s |= 1 << (i * 3);
            for (int j = 0; j < 2; ++j)
                if (test(connects, dir, d[((i + j) % 2) * 2 + 1], r.innerSeams, face)) s |= 1 << ((i * 3 + j * 2 + 5) % 6);
        }
        return pick(kVerticalHorizontalIndex[s]);
    }
    case Method::Top:
        if (face < 2) return -1;
        return test(connects, Offset{0, 1, 0}, r.innerSeams, face) ? pick(0) : -1;
    case Method::Random: {
        auto h = mix(x, y, z, face);
        if (r.weights.size() == r.tiles.size()) {
            long total = 0;
            for (int w : r.weights) total += std::max(0, w);
            if (total > 0) {
                long v = long(h % uint32_t(total));
                for (size_t i = 0; i < r.weights.size(); ++i) {
                    v -= std::max(0, r.weights[i]);
                    if (v < 0) return pick((int)i);
                }
            }
        }
        return pick(int(h % uint32_t(r.tiles.size())));
    }
    case Method::Repeat: {
        int sx = 0, sy = 0;
        switch (face) {
        case 0: sx = x; sy = -z - 1; break;
        case 1: sx = x; sy = z; break;
        case 2: sx = -x - 1; sy = -y; break;
        case 3: sx = x; sy = -y; break;
        case 4: sx = z; sy = -y; break;
        default: sx = -z - 1; sy = -y; break;
        }
        int w = std::max(1, r.width), h = std::max(1, r.height);
        sx %= w;
        if (sx < 0) sx += w;
        sy %= h;
        if (sy < 0) sy += h;
        return pick(w * sy + sx);
    }
    case Method::Fixed:
        return pick(0);
    }
    return -1;
}

} // namespace jpb::ctm
