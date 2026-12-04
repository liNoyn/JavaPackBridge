#pragma once

// Reads conditional files for Respackopts (a Java mod that adds settings to resource packs).
// Each file's .rpo condition is evaluated with the settings from the pack's respackopts.json5 (defaults or user values);
// a file that does not satisfy it is treated as missing (its fallback is used if present).

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <nlohmann/json.hpp>

namespace jpb::rpo {

using Value   = std::variant<bool, double, std::string>;
using Options = std::map<std::string, Value>; // "deco.stairs" -> true; choices hold the selected name

// Converts JSON5 (comments, unquoted keys, single-quoted strings, trailing commas) to plain JSON
std::optional<nlohmann::ordered_json> parseJson5(std::string_view text);

// Flattens the conf section of respackopts.json5 (the first choice is the default)
void flatten(nlohmann::ordered_json const& conf, std::string const& prefix, Options& out);

// Turns flat settings back into the original shape for the user's settings file (choices are name strings)
nlohmann::ordered_json unflatten(nlohmann::ordered_json const& conf, Options const& values, std::string const& prefix = "");

// Evaluates a condition (& | ! == != ?: parentheses, 'strings', setting names; "a.b.c" is true when a.b selects c)
bool        evalCondition(std::string_view expr, Options const& opts, std::string_view packId = {});
std::string evalString(std::string_view expr, Options const& opts, std::string_view packId = {});

} // namespace jpb::rpo
