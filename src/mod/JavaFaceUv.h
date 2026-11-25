#pragma once

#include <array>
#include <cmath>

namespace jpb {
// Java face UVs are assigned directly to vertices, independent of how Bedrock maps boxes or of boxes outside 0..16.
inline std::array<float, 2> javaFaceUv(
    int facing, std::array<float, 3> const& point,
    std::array<float, 3> const& lo, std::array<float, 3> const& hi,
    std::array<float, 4> const& uv, std::array<float, 4> const& tile
) {
    static constexpr int uAxis[6]{0, 0, 0, 0, 2, 2};
    static constexpr int vAxis[6]{2, 2, 1, 1, 1, 1};
    static constexpr bool flipU[6]{false, false, true, false, false, true};
    static constexpr bool flipV[6]{true, false, true, true, true, true};
    auto fraction = [&](int axis, bool flip) {
        auto span = hi[axis] - lo[axis];
        float t = std::abs(span) < 1e-7f ? 0.0f : (point[axis] - lo[axis]) / span;
        return flip ? 1.0f - t : t;
    };
    float u = uv[0] + (uv[2] - uv[0]) * fraction(uAxis[facing], flipU[facing]);
    float v = uv[1] + (uv[3] - uv[1]) * fraction(vAxis[facing], flipV[facing]);
    return {tile[0] + (tile[2] - tile[0]) * u / 16.0f,
            tile[1] + (tile[3] - tile[1]) * v / 16.0f};
}
} // namespace jpb
