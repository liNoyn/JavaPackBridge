#pragma once

#include <algorithm>

namespace jpb {
// Check overlap on the two axes tangent to a face. A shared edge has no area.
inline bool overlapsOnFace(
    float const (&from)[3], float const (&to)[3],
    float const (&previousFrom)[3], float const (&previousTo)[3], int normalAxis
) {
    for (int axis = 0; axis < 3; ++axis) {
        if (axis != normalAxis && std::min(to[axis], previousTo[axis]) <= std::max(from[axis], previousFrom[axis]))
            return false;
    }
    return true;
}
} // namespace jpb
