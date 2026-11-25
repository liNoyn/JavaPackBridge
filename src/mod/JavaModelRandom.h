#pragma once

#include <bit>
#include <cstdint>
#include <limits>

namespace jpb {
inline uint64_t javaBlockModelSeed(int x, int y, int z) {
    // Java multiplies X as an int before promoting it. Y and Z are long here.
    auto xTerm = std::bit_cast<int32_t>(static_cast<uint32_t>(x) * 3129871u);
    uint64_t mixed = uint64_t(xTerm) ^ uint64_t(int64_t(z) * 116129781LL) ^ uint64_t(y);
    return uint64_t(std::bit_cast<int64_t>(mixed * mixed * 42317861u + mixed * 11u) >> 16);
}

class JavaModelRandom {
    static constexpr uint64_t multiplier = 0x5DEECE66DULL;
    static constexpr uint64_t mask = (1ULL << 48) - 1;
    uint64_t state;

    uint32_t next(int bits) {
        state = (state * multiplier + 11) & mask;
        return static_cast<uint32_t>(state >> (48 - bits));
    }
public:
    explicit JavaModelRandom(uint64_t seed) : state((seed ^ multiplier) & mask) {}

    uint64_t nextLong() {
        auto high = uint64_t(next(32)) << 32;
        auto low = std::bit_cast<int32_t>(next(32));
        return high + uint64_t(low);
    }

    // The caller supplies a positive Java int total weight.
    uint32_t nextIndex(uint32_t bound) {
        if ((bound & (bound - 1)) == 0) return uint32_t((uint64_t(bound) * next(31)) >> 31);
        for (;;) {
            auto bits = next(31);
            auto value = bits % bound;
            if (uint64_t(bits - value) + bound - 1 <= std::numeric_limits<int32_t>::max()) return value;
        }
    }
};
} // namespace jpb
