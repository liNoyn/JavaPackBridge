#pragma once

// Item icon rules: Java 1.21.4 item definitions (condition, select, range_dispatch) and OptiFine CIT,
// flattened by the converter into ordered cases and evaluated per item stack while drawing.

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace jpb::items {

// What the renderer knows about a stack
struct Stack {
    int                              damage = 0, maxDamage = 0, count = 1, maxCount = 64;
    bool                             hasName = false;
    std::string                      name;
    std::vector<std::pair<int, int>> enchants; // Bedrock enchantment id, level
    bool                             gui = true; // drawn in an inventory or hotbar
};

enum class Kind : int { Damage, DamageFraction, Count, CountFraction, Damaged, Broken, Enchanted, Named, Name, Enchant, Gui };

struct Pred {
    Kind                                     kind = Kind::Damaged;
    bool                                     negate = false;
    std::vector<std::pair<double, double>>   ranges; // inclusive; any range matches
    std::string                              text;   // name: exact text, or a regular expression when regex is set
    bool                                     regex = false, icase = false;
    std::vector<int>                         ids;    // enchantments (any)
    std::shared_ptr<std::regex const>        compiled;
};

struct Case {
    std::vector<Pred> when;
    std::string       icon; // atlas key; empty keeps the game's icon
};

inline bool inRanges(std::vector<std::pair<double, double>> const& ranges, double v) {
    if (ranges.empty()) return true;
    for (auto [lo, hi] : ranges)
        if (v >= lo && v <= hi) return true;
    return false;
}

inline bool test(Pred const& p, Stack const& s) {
    bool r = false;
    switch (p.kind) {
    case Kind::Damage: r = inRanges(p.ranges, s.damage); break;
    case Kind::DamageFraction: r = s.maxDamage > 0 && inRanges(p.ranges, double(s.damage) / s.maxDamage); break;
    case Kind::Count: r = inRanges(p.ranges, s.count); break;
    case Kind::CountFraction: r = s.maxCount > 0 && inRanges(p.ranges, double(s.count) / s.maxCount); break;
    case Kind::Damaged: r = s.damage > 0; break;
    case Kind::Broken: r = s.maxDamage > 0 && s.damage >= s.maxDamage - 1; break;
    case Kind::Enchanted: r = !s.enchants.empty(); break;
    case Kind::Named: r = s.hasName; break;
    case Kind::Gui: r = s.gui; break;
    case Kind::Name:
        if (!s.hasName) break;
        if (p.regex) {
            if (!p.compiled) break;
            r = std::regex_match(s.name, *p.compiled);
        } else {
            r = s.name == p.text;
        }
        break;
    case Kind::Enchant:
        for (auto [id, level] : s.enchants)
            if ((p.ids.empty() || std::find(p.ids.begin(), p.ids.end(), id) != p.ids.end()) && inRanges(p.ranges, level)) r = true;
        break;
    }
    return r != p.negate;
}

inline Case const* pick(std::vector<Case> const& cases, Stack const& s) {
    for (auto const& c : cases) {
        bool ok = true;
        for (auto const& p : c.when)
            if (!test(p, s)) {
                ok = false;
                break;
            }
        if (ok) return &c;
    }
    return nullptr;
}

// ---- JSON (models.json "items")

template <class Json>
Json toJson(Pred const& p) {
    Json j;
    j["k"] = (int)p.kind;
    if (p.negate) j["not"] = true;
    if (!p.ranges.empty()) {
        Json r = Json::array();
        for (auto [lo, hi] : p.ranges) r.push_back({std::isfinite(lo) ? lo : -1e300, std::isfinite(hi) ? hi : 1e300});
        j["r"] = std::move(r);
    }
    if (!p.text.empty()) j["t"] = p.text;
    if (p.regex) j["re"] = true;
    if (p.icase) j["ic"] = true;
    if (!p.ids.empty()) j["ids"] = p.ids;
    return j;
}

template <class Json>
Pred predFromJson(Json const& j) {
    Pred p;
    p.kind   = (Kind)j.value("k", 0);
    p.negate = j.value("not", false);
    if (j.contains("r") && j["r"].is_array())
        for (auto const& r : j["r"])
            if (r.is_array() && r.size() == 2) p.ranges.emplace_back(r[0].template get<double>(), r[1].template get<double>());
    p.text  = j.value("t", std::string{});
    p.regex = j.value("re", false);
    p.icase = j.value("ic", false);
    if (j.contains("ids") && j["ids"].is_array()) p.ids = j["ids"].template get<std::vector<int>>();
    if (p.regex) {
        try {
            auto flags = std::regex::ECMAScript | std::regex::optimize;
            if (p.icase) flags |= std::regex::icase;
            p.compiled = std::make_shared<std::regex const>(p.text, flags);
        } catch (std::regex_error const&) {
            p.compiled.reset();
        }
    }
    return p;
}

// OptiFine "pattern:" wildcards (* and ?) as a regular expression
inline std::string globToRegex(std::string const& glob) {
    std::string out;
    for (char c : glob) {
        if (c == '*') out += ".*";
        else if (c == '?') out += '.';
        else if (std::string_view("\\^$.|+()[]{}").find(c) != std::string_view::npos) {
            out += '\\';
            out += c;
        } else out += c;
    }
    return out;
}

// Java enchantment name -> Bedrock enchantment id
inline int bedrockEnchantment(std::string name) {
    if (name.starts_with("minecraft:")) name = name.substr(10);
    static constexpr char const* names[]{
        "protection", "fire_protection", "feather_falling", "blast_protection", "projectile_protection", "thorns",
        "respiration", "depth_strider", "aqua_affinity", "sharpness", "smite", "bane_of_arthropods", "knockback",
        "fire_aspect", "looting", "efficiency", "silk_touch", "unbreaking", "fortune", "power", "punch", "flame",
        "infinity", "luck_of_the_sea", "lure", "frost_walker", "mending", "binding_curse", "vanishing_curse", "impaling",
        "riptide", "loyalty", "channeling", "multishot", "piercing", "quick_charge", "soul_speed", "swift_sneak",
        "wind_burst", "density", "breach"};
    for (int i = 0; i < (int)std::size(names); ++i)
        if (name == names[i]) return i;
    return -1;
}

} // namespace jpb::items
