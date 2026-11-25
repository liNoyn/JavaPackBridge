#pragma once

#include <initializer_list>
#include <string>
#include <optional>
#include <unordered_map>
#include <vector>

namespace jpb {
enum class PackOrder { Unknown, LowToHigh, HighToLow };

inline PackOrder inferPackOrder(std::vector<std::string> const& ids, std::string const& winner) {
    if (ids.empty()) return PackOrder::Unknown;
    if (ids.size() == 1) return PackOrder::LowToHigh;
    if (winner.empty() || ids.front() == ids.back()) return PackOrder::Unknown;
    if (ids.front() == winner) return PackOrder::HighToLow;
    if (ids.back() == winner) return PackOrder::LowToHigh;
    return PackOrder::Unknown;
}

// Each probe uses only the packs that actually supply that resource.
// A resource with one provider proves nothing about stack direction.
inline PackOrder inferResourceOrder(std::vector<std::string> const& providers, std::string const& winner) {
    return providers.size() < 2 ? PackOrder::Unknown : inferPackOrder(providers, winner);
}

inline PackOrder combinePackOrderEvidence(std::initializer_list<PackOrder> evidence) {
    auto order = PackOrder::Unknown;
    for (auto candidate : evidence) {
        if (candidate == PackOrder::Unknown) continue;
        if (order != PackOrder::Unknown && order != candidate) return PackOrder::Unknown;
        order = candidate;
    }
    return order;
}

// Resource layers are ordered from lowest to highest priority.
using NativeBlockLayers = std::unordered_map<std::string, size_t>;

inline NativeBlockLayers nativeBlockLayers(std::vector<std::vector<std::string>> const& claims) {
    NativeBlockLayers result;
    for (size_t layer = 0; layer < claims.size(); ++layer) {
        for (auto name : claims[layer]) {
            if (name.find(':') == std::string::npos) name = "minecraft:" + name;
            result.insert_or_assign(std::move(name), layer);
        }
    }
    return result;
}

inline bool acceptsJavaState(size_t layer, bool inherited, std::optional<size_t> nativeLayer, bool hasAuthoredState) {
    // A native block definition masks lower Java models. Vanilla Java fallback
    // geometry never displaces a native definition or an authored Java state.
    if (nativeLayer && (inherited || *nativeLayer > layer)) return false;
    return !inherited || !hasAuthoredState;
}
} // namespace jpb
