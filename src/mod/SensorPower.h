#pragma once

#include <algorithm>
#include <array>
#include <map>

namespace jpb {
// Keeps the sensor output read after the circuit has been evaluated.
// Separated by world and dimension; output is not carried over into idle or cooldown phases.
class SensorPower {
    void const* mWorld = nullptr;
    std::map<std::array<int, 4>, int> mValues;

    void selectWorld(void const* world) {
        if (world != mWorld) {
            mValues.clear();
            mWorld = world;
        }
    }
public:
    void remember(void const* world, int dimension, int x, int y, int z, int strength) {
        selectWorld(world);
        mValues[{dimension, x, y, z}] = std::clamp(strength, 0, 15);
    }
    int get(void const* world, int dimension, int x, int y, int z, bool active) {
        selectWorld(world);
        if (!active) return 0;
        auto it = mValues.find({dimension, x, y, z});
        return it == mValues.end() ? 0 : it->second;
    }
};
} // namespace jpb
