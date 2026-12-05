#include "mod/Converter.h"
#include "mod/Respackopts.h"
#include "mod/Ctm.h"
#include "mod/ItemRules.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <fstream>
#include <climits>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

#include <miniz.h>
#include <windows.h>
#undef near
#include <nlohmann/json.hpp>

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_TGA
#include <stb_image.h>
#include <stb_image_write.h>

namespace jpb {

namespace fs = std::filesystem;
using ojson  = nlohmann::ordered_json;

namespace {

// ------------------------------------------------------------------ input sources

std::optional<std::string> readFile(fs::path const& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return std::nullopt;
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool writeFile(fs::path const& pIn, std::string_view data) {
    auto const      p = longPath(pIn);
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), (std::streamsize)data.size());
    return (bool)out;
}

class Source {
public:
    virtual ~Source()                                                  = default;
    virtual std::optional<std::string> read(std::string const& path)   = 0;
    virtual std::vector<std::string>   list(std::string const& prefix) = 0;
};

class ZipSource final : public Source {
    std::string                               mData; // miniz reads the zip from memory (so paths with non-ASCII characters can be opened)
    mz_zip_archive                            mZip{};
    bool                                      mOk = false;
    std::unordered_map<std::string, unsigned> mIndex;
    std::string mRootPrefix;

public:
    explicit ZipSource(fs::path const& path) {
        auto data = readFile(path);
        if (!data) return;
        mData = std::move(*data);
        if (!mz_zip_reader_init_mem(&mZip, mData.data(), mData.size(), 0)) return;
        mOk    = true;
        auto n = mz_zip_reader_get_num_files(&mZip);
        for (unsigned i = 0; i < n; ++i) {
            auto length = mz_zip_reader_get_filename(&mZip, i, nullptr, 0);
            if (length <= 1) continue;
            std::string name(length, '\0');
            if (mz_zip_reader_get_filename(&mZip, i, name.data(), length) != length) continue;
            name.pop_back();
            mIndex.emplace(std::move(name), i);
        }
    }
    ~ZipSource() override {
        if (mOk) mz_zip_reader_end(&mZip);
    }
    bool ok() const { return mOk; }

    bool mountPackRoot(std::string& error) {
        // Root metadata takes precedence. Some older packs ship only assets/.
        if (mIndex.contains("pack.mcmeta") || std::ranges::any_of(mIndex, [](auto const& file) {
                return file.first.starts_with("assets/") && !file.first.ends_with("/");
            })) return true;

        constexpr std::string_view suffix = "/pack.mcmeta";
        for (auto const& [name, _] : mIndex) {
            if (!name.ends_with(suffix) || name.starts_with("__MACOSX/")) continue;
            std::string prefix = name.substr(0, name.size() - suffix.size() + 1);
            if (!mRootPrefix.empty()) {
                error = "The ZIP contains several resource packs; pick a single pack";
                return false;
            }
            mRootPrefix = std::move(prefix);
        }
        if (!mRootPrefix.empty()) return true;
        error = "No pack.mcmeta or assets folder found in the ZIP";
        return false;
    }

    std::optional<std::string> read(std::string const& path) override {
        auto it = mIndex.find(mRootPrefix.empty() ? path : mRootPrefix + path);
        if (it == mIndex.end()) return std::nullopt;
        size_t size = 0;
        void*  p    = mz_zip_reader_extract_to_heap(&mZip, it->second, &size, 0);
        if (!p) return std::nullopt;
        std::string out(static_cast<char*>(p), size);
        mz_free(p);
        return out;
    }
    std::vector<std::string> list(std::string const& prefix) override {
        std::vector<std::string> out;
        auto full = mRootPrefix + prefix;
        for (auto& [name, _] : mIndex)
            if (name.starts_with(full) && !name.ends_with("/")) out.push_back(name.substr(mRootPrefix.size()));
        return out;
    }
};

bool safePackPath(std::string_view path) {
    if (path.empty() || path.find_first_of("\\:") != path.npos) return false;
    if (std::ranges::any_of(path, [](unsigned char c) { return c < 32 || c == 127; })) return false;
    while (true) {
        auto end = path.find('/');
        auto part = path.substr(0, end);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == path.npos) return true;
        path.remove_prefix(end + 1);
    }
}

class DirSource final : public Source {
    fs::path mRoot;
    bool mConfineReads;

public:
    explicit DirSource(fs::path root, bool confineReads) : mRoot(std::move(root)), mConfineReads(confineReads) {}
    std::optional<std::string> read(std::string const& path) override {
        if (!mConfineReads) return readFile(mRoot / fs::u8path(path));
        if (!safePackPath(path)) return std::nullopt;
        std::error_code error;
        auto root = fs::canonical(mRoot, error);
        if (error) return std::nullopt;
        auto file = fs::canonical(root / fs::u8path(path), error);
        auto relative = file.lexically_relative(root);
        if (error || relative.empty() || *relative.begin() == "..") return std::nullopt;
        return readFile(file);
    }
    std::vector<std::string>   list(std::string const& prefix) override {
        std::vector<std::string> out;
        std::error_code          ec;
        auto                     base = mRoot / fs::u8path(prefix);
        if (!fs::is_directory(base, ec)) return out;
        for (auto& e : fs::recursive_directory_iterator(base, ec)) {
            if (!e.is_regular_file()) continue;
            auto rel = fs::relative(e.path(), mRoot, ec).generic_u8string();
            out.emplace_back(reinterpret_cast<char const*>(rel.c_str()));
        }
        return out;
    }
};

std::unique_ptr<Source> openSource(fs::path const& p, std::string* packError = nullptr, bool confineReads = false) {
    std::error_code ec;
    if (fs::is_directory(p, ec)) return std::make_unique<DirSource>(p, confineReads);
    auto z = std::make_unique<ZipSource>(p);
    if (!z->ok() || (packError && !z->mountPackRoot(*packError))) return nullptr;
    return z;
}

// Reading with Respackopts conditional files applied (a file whose condition fails is treated as missing)
class RpoSource final : public Source {
    std::unique_ptr<Source>                                     mInner;
    rpo::Options                                                mOpts;
    std::string                                                 mPackId;
    std::unordered_map<std::string, std::optional<std::string>> mResolved;

    std::optional<ojson> rpoOf(std::string const& path) {
        auto r = mInner->read(path + ".rpo");
        if (!r) return std::nullopt;
        return rpo::parseJson5(*r);
    }
    // The file actually read (nullopt when the condition fails and there is no fallback)
    std::optional<std::string> resolve(std::string const& path) {
        if (auto it = mResolved.find(path); it != mResolved.end()) return it->second;
        std::optional<std::string> out = path;
        if (!path.ends_with(".rpo")) {
            if (auto j = rpoOf(path); j && j->is_object() && j->contains("condition") && (*j)["condition"].is_string()) {
                if (!rpo::evalCondition((*j)["condition"].get<std::string>(), mOpts, mPackId)) {
                    out = std::nullopt;
                    std::vector<std::string> fallbacks;
                    for (auto field : {"fallback", "fallbacks"}) {
                        auto value = j->find(field);
                        if (value == j->end()) continue;
                        if (value->is_string()) fallbacks.push_back(value->get<std::string>());
                        else if (value->is_array())
                            for (auto const& candidate : *value)
                                if (candidate.is_string()) fallbacks.push_back(candidate.get<std::string>());
                    }
                    for (auto& f : fallbacks)
                        if (mInner->read(f)) {
                            out = f;
                            break;
                        }
                }
            }
        }
        mResolved[path] = out;
        return out;
    }

public:
    RpoSource(std::unique_ptr<Source> inner, rpo::Options opts, std::string packId)
        : mInner(std::move(inner)), mOpts(std::move(opts)), mPackId(std::move(packId)) {}

    std::optional<std::string> read(std::string const& path) override {
        auto real = resolve(path);
        if (!real) return std::nullopt;
        auto data = mInner->read(*real);
        if (!data) return data;
        // String expansion (${name})
        if (auto j = rpoOf(path); j && j->is_object() && j->contains("expansions") && (*j)["expansions"].is_object()) {
            for (auto& [k, v] : (*j)["expansions"].items()) {
                if (!v.is_string()) continue;
                auto        val = rpo::evalString(v.get<std::string>(), mOpts, mPackId);
                std::string key = "${" + k + "}";
                for (size_t i = 0; (i = data->find(key, i)) != std::string::npos; i += val.size())
                    data->replace(i, key.size(), val);
            }
        }
        return data;
    }
    std::vector<std::string> list(std::string const& prefix) override {
        std::vector<std::string> out;
        for (auto& n : mInner->list(prefix))
            if (!n.ends_with(".rpo") && resolve(n)) out.push_back(n);
        return out;
    }
};

// Read from the pack first, then fall back to the Java client jar (vanilla)
struct ResourceFilter {
    struct Rule {
        std::optional<std::regex> nameSpace;
        std::optional<std::regex> path;
    };
    std::vector<Rule> rules;

    bool blocks(std::string_view file) const {
        if (rules.empty() || !file.starts_with("assets/")) return false;
        file.remove_prefix(sizeof("assets/") - 1);
        auto sep = file.find('/');
        if (sep == file.npos) return false;
        auto nameSpace = file.substr(0, sep);
        auto path = file.substr(sep + 1);
        auto matches = [](std::optional<std::regex> const& pattern, std::string_view value) {
            return !pattern || std::regex_search(value.begin(), value.end(), *pattern);
        };
        // Java's resource manager checks the namespace and path lists independently.
        return std::ranges::any_of(rules, [&](Rule const& rule) { return matches(rule.nameSpace, nameSpace); })
            && std::ranges::any_of(rules, [&](Rule const& rule) { return matches(rule.path, path); });
    }
};

struct Layered {
    struct Pack {
        std::unique_ptr<Source> source;
        ResourceFilter filter;
    };
    std::vector<Pack> packs;
    std::unique_ptr<Source> base;

    bool inPack(std::string const& path) {
        for (auto pack = packs.rbegin(); pack != packs.rend(); ++pack) {
            if (pack->source->read(path)) return true;
            if (pack->filter.blocks(path)) break;
        }
        return false;
    }

    std::optional<std::string> read(std::string const& path, std::optional<std::string>* metadata = nullptr,
                                   bool* filtered = nullptr) {
        auto metadataPath = metadata ? path + ".mcmeta" : std::string{};
        for (auto pack = packs.rbegin(); pack != packs.rend(); ++pack) {
            if (metadata && !*metadata) *metadata = pack->source->read(metadataPath);
            if (auto data = pack->source->read(path)) return data;
            if (pack->filter.blocks(path)) {
                if (filtered) *filtered = true;
                return std::nullopt;
            }
            if (metadata && pack->filter.blocks(metadataPath)) metadata = nullptr;
        }
        if (!base) return std::nullopt;
        if (metadata && !*metadata) *metadata = base->read(metadataPath);
        return base->read(path);
    }

    // Blockstate files merge by state. Model JSON and images still use the first provider.
    std::vector<std::pair<std::string, bool>> blockstateStack(std::string const& path) {
        std::vector<std::pair<std::string, bool>> result;
        for (auto pack = packs.rbegin(); pack != packs.rend(); ++pack) {
            if (auto text = pack->source->read(path)) result.emplace_back(std::move(*text), true);
            if (pack->filter.blocks(path)) return result;
        }
        if (base)
            if (auto text = base->read(path)) result.emplace_back(std::move(*text), false);
        return result;
    }

    // Legacy spellings are fallbacks within the same pack. Pack order is checked first.
    std::pair<size_t, std::string> textureOverride(std::vector<std::string> const& candidates) {
        std::vector<std::string> paths;
        for (auto const& candidate : candidates) paths.push_back("assets/minecraft/textures/" + candidate + ".png");
        for (auto pack = packs.rbegin(); pack != packs.rend(); ++pack) {
            for (size_t i = 0; i < paths.size(); ++i) {
                if (paths[i].empty()) continue;
                if (auto png = pack->source->read(paths[i])) return {i, std::move(*png)};
                if (pack->filter.blocks(paths[i])) paths[i].clear();
            }
        }
        return {candidates.size(), {}};
    }

    std::vector<std::string> list(std::string const& prefix) {
        std::set<std::string> names;
        if (base)
            for (auto& n : base->list(prefix)) names.insert(n);
        for (auto const& pack : packs) {
            if (!pack.filter.rules.empty())
                std::erase_if(names, [&](auto const& path) { return pack.filter.blocks(path); });
            for (auto& n : pack.source->list(prefix)) names.insert(n);
        }
        return {names.begin(), names.end()};
    }
};

std::optional<ojson> parseJson(std::string_view text) {
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    auto j = ojson::parse(text, nullptr, false, true);
    if (j.is_discarded()) return std::nullopt;
    return j;
}

ResourceFilter readResourceFilter(Source& pack, std::vector<std::string>& notes) {
    auto text = pack.read("pack.mcmeta");
    auto metadata = text ? parseJson(*text) : std::nullopt;
    if (!metadata || !metadata->is_object() || !metadata->contains("filter")) return {};
    try {
        auto const& rules = metadata->at("filter").at("block");
        if (!rules.is_array()) throw std::invalid_argument("filter.block must be an array");
        ResourceFilter filter;
        for (auto const& entry : rules) {
            if (!entry.is_object()) throw std::invalid_argument("filter rule must be an object");
            ResourceFilter::Rule rule;
            if (entry.contains("namespace")) rule.nameSpace.emplace(entry["namespace"].get<std::string>());
            if (entry.contains("path")) rule.path.emplace(entry["path"].get<std::string>());
            filter.rules.push_back(std::move(rule));
        }
        return filter;
    } catch (std::exception const& ex) {
        notes.push_back("Cannot apply filter.block from pack.mcmeta: " + std::string(ex.what()));
        return {};
    }
}

using PackFormat = std::pair<int, int>;

std::optional<int> formatNumber(ojson const& value) {
    if (!value.is_number_integer() || value < 0 || value > INT_MAX) return std::nullopt;
    return value.get<int>();
}

std::optional<PackFormat> formatBound(ojson const& value, int defaultMinor) {
    if (!value.is_array()) {
        if (auto major = formatNumber(value)) return PackFormat{*major, defaultMinor};
        return std::nullopt;
    }
    if (value.empty() || value.size() > 2) return std::nullopt;
    auto major = formatNumber(value[0]);
    auto minor = value.size() == 2 ? formatNumber(value[1]) : std::optional<int>{defaultMinor};
    if (!major || !minor) return std::nullopt;
    return PackFormat{*major, *minor};
}

std::optional<PackFormat> resourceFormat(Source* vanilla) {
    if (!vanilla) return std::nullopt;
    auto version = vanilla->read("version.json");
    auto metadata = version ? parseJson(*version) : std::nullopt;
    if (!metadata || !metadata->is_object()) return std::nullopt;
    auto pack = metadata->find("pack_version");
    if (pack == metadata->end() || !pack->is_object()) return std::nullopt;
    if (pack->contains("resource_major") && pack->contains("resource_minor")) {
        auto major = formatNumber((*pack)["resource_major"]);
        auto minor = formatNumber((*pack)["resource_minor"]);
        if (major && minor) return PackFormat{*major, *minor};
    }
    if (pack->contains("resource")) return formatBound((*pack)["resource"], 0);
    return std::nullopt;
}

std::optional<PackFormat> declaredPackFormat(ojson const& meta) {
    auto pack = meta.find("pack");
    if (pack == meta.end() || !pack->is_object()) return std::nullopt;
    if (pack->contains("pack_format")) return formatBound((*pack)["pack_format"], 0);
    if (pack->contains("min_format")) return formatBound((*pack)["min_format"], 0);
    return std::nullopt;
}

std::optional<std::pair<PackFormat, PackFormat>> overlayRange(ojson const& entry, PackFormat format) {
    if (format.first >= 65 && (entry.contains("min_format") || entry.contains("max_format"))) {
        if (!entry.contains("min_format") || !entry.contains("max_format")) return std::nullopt;
        auto low = formatBound(entry["min_format"], 0);
        auto high = formatBound(entry["max_format"], INT_MAX);
        if (low && high && *low <= *high) return std::pair{*low, *high};
        return std::nullopt;
    }
    if (!entry.contains("formats")) return std::nullopt;
    auto const& legacy = entry["formats"];
    auto low = formatNumber(legacy);
    auto high = low;
    if (legacy.is_array() && legacy.size() == 2) {
        low = formatNumber(legacy[0]);
        high = formatNumber(legacy[1]);
    } else if (legacy.is_object() && legacy.contains("min_inclusive") && legacy.contains("max_inclusive")) {
        low = formatNumber(legacy["min_inclusive"]);
        high = formatNumber(legacy["max_inclusive"]);
    }
    if (!low || !high || *low > *high) return std::nullopt;
    return std::pair{PackFormat{*low, 0}, PackFormat{*high, INT_MAX}};
}

class OverlaySource final : public Source {
    std::unique_ptr<Source> mBase;
    std::vector<std::string> mPrefixes;

public:
    OverlaySource(std::unique_ptr<Source> base, std::vector<std::string> prefixes)
        : mBase(std::move(base)), mPrefixes(std::move(prefixes)) {}

    std::optional<std::string> read(std::string const& path) override {
        if (path.starts_with("assets/") || path.starts_with("data/")) {
            for (auto it = mPrefixes.rbegin(); it != mPrefixes.rend(); ++it) {
                if (auto data = mBase->read(*it + path)) return data;
            }
        }
        return mBase->read(path);
    }

    std::vector<std::string> list(std::string const& prefix) override {
        auto baseEntries = mBase->list(prefix);
        std::set<std::string> entries(baseEntries.begin(), baseEntries.end());
        for (auto const& directory : mPrefixes)
            for (auto const& path : mBase->list(directory + prefix))
                entries.insert(path.substr(directory.size()));
        return {entries.begin(), entries.end()};
    }
};

void applyOverlays(std::unique_ptr<Source>& pack, std::optional<PackFormat> format, std::vector<std::string>& notes) {
    auto text = pack->read("pack.mcmeta");
    auto metadata = text ? parseJson(*text) : std::nullopt;
    if (!metadata || !metadata->is_object() || !metadata->contains("overlays")) return;
    auto const& overlays = (*metadata)["overlays"];
    if (!overlays.is_object() || !overlays.contains("entries") || !overlays["entries"].is_array()) {
        notes.push_back("Invalid overlays.entries in pack.mcmeta");
        return;
    }
    if (!format) {
        notes.push_back("Overlays not applied: the Java resource format of the client jar is unknown");
        return;
    }
    if (format->first < 18) return;

    std::vector<std::string> layers;
    for (auto const& entry : overlays["entries"]) {
        if (!entry.is_object() || !entry.contains("directory") || !entry["directory"].is_string()) {
            notes.push_back("pack.mcmeta contains an invalid overlay entry");
            continue;
        }
        auto directory = entry["directory"].get<std::string>();
        auto range = overlayRange(entry, *format);
        constexpr std::string_view allowed = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-";
        if (!range || directory.empty() || directory == "." || directory == ".."
            || directory.find_first_not_of(allowed) != std::string::npos) {
            notes.push_back("Invalid overlay directory or format range: " + directory);
            continue;
        }
        if (*format < range->first || *format > range->second) continue;
        layers.push_back(directory + "/");
    }
    if (layers.empty()) return;
    notes.push_back("Applied overlays for Java resource format " + std::to_string(format->first) + "." + std::to_string(format->second)
        + ": " + std::to_string(layers.size()));
    pack = std::make_unique<OverlaySource>(std::move(pack), std::move(layers));
}

void applyPackOptions(std::unique_ptr<Source>& pack, fs::path const& settings, std::vector<std::string>& notes) {
    auto text = pack->read("respackopts.json5");
    if (!text) text = pack->read("assets/respackopts/conf.json");
    if (text) {
        if (auto j = rpo::parseJson5(*text); j && j->is_object() && j->contains("conf")) {
            auto const&  conf = (*j)["conf"];
            rpo::Options opts;
            rpo::flatten(conf, "", opts);
            bool wrote = false;
            if (!settings.empty()) {
                if (auto user = readFile(settings)) {
                    if (auto u = rpo::parseJson5(*user)) {
                        rpo::Options uv;
                        rpo::flatten(*u, "", uv);
                        for (auto& [k, v] : uv)
                            if (opts.count(k)) opts[k] = v;
                    }
                } else {
                    writeFile(settings, rpo::unflatten(conf, opts).dump(2));
                    wrote = true;
                }
            }
            notes.push_back(
                "Using " + std::to_string(opts.size()) + " Respackopts settings"
                + (settings.empty() ? std::string{} : (wrote ? " (wrote the defaults to: " : " (") + pathUtf8(settings) + ")")
            );
            std::string packId;
            if (auto id = j->find("id"); id != j->end() && id->is_string()) packId = id->get<std::string>();
            pack = std::make_unique<RpoSource>(std::move(pack), std::move(opts), std::move(packId));
        }
    }
}

std::string javaPackDescription(Source& source) {
    std::string description;
    if (auto meta = source.read("pack.mcmeta")) {
        if (auto j = parseJson(*meta); j && j->is_object() && j->contains("pack")) {
            // The description is a string or text components ({"text": ...} or an array)
            std::function<void(ojson const&)> flat = [&](ojson const& t) {
                if (t.is_string()) description += t.get<std::string>();
                else if (t.is_array())
                    for (auto& x : t) flat(x);
                else if (t.is_object()) {
                    if (t.contains("text")) flat(t["text"]);
                    if (t.contains("extra")) flat(t["extra"]);
                }
            };
            if ((*j)["pack"].contains("description")) flat((*j)["pack"]["description"]);
        }
    }
    // strip color codes
    for (size_t i; (i = description.find("\xC2\xA7")) != std::string::npos;)
        description.erase(i, std::min<size_t>(3, description.size() - i));
    return description;
}

std::pair<std::string, std::string> splitId(std::string const& rid) {
    auto p = rid.find(':');
    if (p == std::string::npos) return {"minecraft", rid};
    return {rid.substr(0, p), rid.substr(p + 1)};
}

bool isBareNumericSlot(std::string const& texture, ojson const& slots) {
    return !texture.empty() && std::ranges::all_of(texture, [](char c) { return c >= '0' && c <= '9'; })
        && slots.contains(texture) && slots[texture].is_string();
}

void normalizeExportTextureSlots(std::string& data, Layered& pack, Source* vanilla) {
    auto model = parseJson(data);
    if (!model || !model->is_object()) return;
    auto slots = model->find("textures");
    auto elements = model->find("elements");
    if (slots == model->end() || !slots->is_object() || elements == model->end() || !elements->is_array()) return;

    bool changed = false;
    for (auto& element : *elements) {
        auto faces = element.find("faces");
        if (faces == element.end() || !faces->is_object()) continue;
        for (auto& face : *faces) {
            auto value = face.find("texture");
            if (value == face.end() || !value->is_string()) continue;
            auto const& texture = value->get_ref<std::string const&>();
            if (!isBareNumericSlot(texture, *slots)) continue;
            auto literal = "assets/minecraft/textures/" + texture + ".png";
            bool filtered = false;
            if (pack.read(literal, nullptr, &filtered) || (!filtered && vanilla && vanilla->read(literal))) continue;
            *value = "#" + texture;
            changed = true;
        }
    }
    if (changed) data = model->dump();
}

// ------------------------------------------------------------------ models

constexpr std::array<std::string_view, 6> kFaces{"down", "up", "north", "south", "west", "east"};

bool isFace(std::string const& f) { return std::find(kFaces.begin(), kFaces.end(), f) != kFaces.end(); }
std::string alias(std::string const& f) {
    if (f == "top") return "up";
    if (f == "bottom") return "down";
    return f;
}

struct Face {
    std::string tex;
    std::string jtex;
    float       uv[4]{};
    int         rot = 0;
    std::string cull; // empty means none
    int         tint = -1;
    bool        noShade = false; // element "shade": false (no directional shading)
    bool        blend  = false; // uses translucent pixels (Bedrock draws it in a layer that supports blending)
    bool        cutout = false; // uses transparent pixels (Bedrock draws it in an alpha-tested layer)
};

constexpr uint32_t whiteItemTint = 0xffffff;
struct ItemLayer {
    std::string texture;
    uint32_t tint = whiteItemTint;
};

std::optional<uint32_t> constantItemTint(ojson const& tint) {
    if (!tint.is_object() || !tint.contains("type") || !tint["type"].is_string() || !tint.contains("value"))
        return std::nullopt;
    auto const& type = tint["type"].get_ref<std::string const&>();
    if (type != "minecraft:constant" && type != "constant") return std::nullopt;
    auto const& value = tint["value"];
    if (value.is_number_integer()) {
        if (value.is_number_unsigned() && value.get<uint64_t>() > INT32_MAX) return std::nullopt;
        auto packed = value.get<int64_t>();
        if (packed < INT32_MIN || packed > INT32_MAX) return std::nullopt;
        return uint32_t(packed) & whiteItemTint;
    }
    if (!value.is_array() || value.size() != 3) return std::nullopt;
    uint32_t packed = 0;
    for (auto const& component : value) {
        if (!component.is_number()) return std::nullopt;
        auto channel = component.get<double>();
        if (!std::isfinite(channel) || channel < 0 || channel > 1) return std::nullopt;
        packed = (packed << 8) | uint32_t(channel * 255);
    }
    return packed;
}
// Rotate a crop in the full texture, preserving directed endpoints for mirrored UVs.
void rotateTextureCrop(float (&uv)[4], int degrees) {
    auto [u1, v1, u2, v2] = uv;
    std::array<float, 4> crop;
    switch (degrees) {
    case 90:  crop = {16 - v2, u1, 16 - v1, u2}; break;
    case 180: crop = {16 - u2, 16 - v2, 16 - u1, 16 - v1}; break;
    case 270: crop = {v1, 16 - u2, v2, 16 - u1}; break;
    default: return;
    }
    std::copy(crop.begin(), crop.end(), uv);
}

struct El {
    float                       from[3]{}, to[3]{};
    std::map<std::string, Face> faces;
    // Rotated element (Java "rotation"): axis 0=x 1=y 2=z, angle, origin, rescale
    bool  rotated = false;
    int   axis    = 1;
    float angle   = 0;
    float origin[3]{8, 8, 8};
    bool  rescale = false;
    std::optional<std::array<float, 9>> rotationMatrix; // row-major
};

std::array<float, 9> eulerElementMatrix(std::array<float, 3> const& angles, bool rescale) {
    std::array<float, 3> c, s;
    for (int axis = 0; axis < 3; ++axis) {
        float radians = angles[axis] * 0.017453292f;
        c[axis] = std::cos(radians);
        s[axis] = std::sin(radians);
    }
    auto [cx, cy, cz] = c;
    auto [sx, sy, sz] = s;
    // Rz * Ry * Rx, applying X, then Y, then Z to column vectors.
    std::array<float, 9> matrix{
        cz * cy, cz * sy * sx - sz * cx, cz * sy * cx + sz * sx,
        sz * cy, sz * sy * sx + cz * cx, sz * sy * cx - cz * sx,
        -sy, cy * sx, cy * cx
    };
    if (rescale) {
        // Java scales the input axes so that the largest component of each rotated axis vector becomes 1.
        for (int col = 0; col < 3; ++col) {
            float extent = std::max({std::abs(matrix[col]), std::abs(matrix[3 + col]), std::abs(matrix[6 + col])});
            for (int row = 0; row < 3; ++row) matrix[row * 3 + col] /= extent;
        }
    }
    return matrix;
}
struct Model {
    int             weight = 1;
    std::vector<El> elements;
    bool fromPack = false;
};
using Variants = std::vector<std::pair<std::string, std::vector<Model>>>; // normalized variant key -> candidates

// Multipart part: a condition (always when null) and the model candidates
struct Part {
    ojson              when;
    std::vector<Model> options;
};

// One Java block
struct BlockDef {
    Variants          variants;
    std::vector<Part> parts;
    bool              multipart = false;
    bool fromPack = false;
};

std::string propValue(ojson const& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
    return v.dump();
}

// Evaluates a multipart "when" against Java properties ("a|b" means either; OR and AND are read too)
bool whenMatches(ojson const& when, std::map<std::string, std::string> const& props, bool perTermNegation) {
    if (when.is_null()) return true;
    if (!when.is_object()) return false;
    for (auto op : {"OR", "AND"}) {
        if (!when.contains(op)) continue;
        auto const& terms = when[op];
        if (when.size() != 1 || !terms.is_array()) return false;
        bool all = op[0] == 'A';
        auto match = [&](ojson const& term) { return whenMatches(term, props, perTermNegation); };
        return all ? std::all_of(terms.begin(), terms.end(), match) : std::any_of(terms.begin(), terms.end(), match);
    }
    for (auto& [k, v] : when.items()) {
        auto it = props.find(k);
        if (it == props.end() || !(v.is_string() || v.is_boolean() || v.is_number_integer())) return false;
        auto alternatives = propValue(v);
        std::string_view alt = alternatives;
        // Java through 1.21.4 negates the entire list. The newer format
        // recognizes each alternative's negation marker separately.
        bool negateList = !perTermNegation && alt.starts_with('!');
        if (negateList) alt.remove_prefix(1);
        bool any = false;
        size_t start = 0;
        while (true) {
            auto bar = alt.find('|', start);
            auto term = alt.substr(start, bar == std::string_view::npos ? std::string_view::npos : bar - start);
            bool negateTerm = perTermNegation && term.starts_with('!');
            if (negateTerm) term.remove_prefix(1);
            if (term.empty() || term.starts_with('!')) return false;
            any |= (it->second == term) != negateTerm;
            if (bar == std::string::npos) break;
            start = bar + 1;
        }
        if (any == negateList) return false;
    }
    return true;
}

struct Resolved {
    ojson textures = ojson::object();
    ojson elements;
    bool generatedItem = false;
};

std::array<float, 4> autoUv(std::string const& face, float const* f, float const* t) {
    if (face == "down") return {f[0], 16 - t[2], t[0], 16 - f[2]};
    if (face == "up") return {f[0], f[2], t[0], t[2]};
    if (face == "north") return {16 - t[0], 16 - t[1], 16 - f[0], 16 - f[1]};
    if (face == "south") return {f[0], 16 - t[1], t[0], 16 - f[1]};
    if (face == "west") return {f[2], 16 - t[1], t[2], 16 - f[1]};
    return {16 - t[2], 16 - t[1], 16 - f[2], 16 - f[1]}; // east
}

std::string normalizeKey(std::string const& key) {
    std::vector<std::string> parts;
    std::string              cur;
    for (char c : key) {
        if (c == ',') {
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else cur += c;
    }
    if (!cur.empty()) parts.push_back(cur);
    std::sort(parts.begin(), parts.end());
    std::string out;
    for (auto& p : parts) {
        if (!out.empty()) out += ',';
        out += p;
    }
    return out;
}

std::map<std::string, std::string> parseProps(std::string const& s) {
    std::map<std::string, std::string> props;
    std::string                        cur;
    auto                               flush = [&] {
        auto eq = cur.find('=');
        if (eq != std::string::npos) props[cur.substr(0, eq)] = cur.substr(eq + 1);
        cur.clear();
    };
    for (char c : s) {
        if (c == ',') flush();
        else cur += c;
    }
    flush();
    return props;
}

// "minecraft:x[a=1,b=c]" -> name and properties
std::pair<std::string, std::map<std::string, std::string>> parseState(std::string const& s) {
    auto b = s.find('[');
    if (b == std::string::npos) return {s, {}};
    auto rest = s.substr(b + 1);
    if (!rest.empty() && rest.back() == ']') rest.pop_back();
    return {s.substr(0, b), parseProps(rest)};
}

// Vanilla textures whose file names differ between Java and Bedrock (common ones only)
std::unordered_map<std::string, std::string> const kJavaToBedrockFile{
    {"stone_bricks",           "stonebrick"           },
    {"mossy_stone_bricks",     "stonebrick_mossy"     },
    {"cracked_stone_bricks",   "stonebrick_cracked"   },
    {"chiseled_stone_bricks",  "stonebrick_carved"    },
    {"oak_planks",             "planks_oak"           },
    {"spruce_planks",          "planks_spruce"        },
    {"birch_planks",           "planks_birch"         },
    {"jungle_planks",          "planks_jungle"        },
    {"acacia_planks",          "planks_acacia"        },
    {"dark_oak_planks",        "planks_big_oak"       },
    {"bricks",                 "brick"                },
    {"andesite",               "stone_andesite"       },
    {"polished_andesite",      "stone_andesite_smooth"},
    {"diorite",                "stone_diorite"        },
    {"polished_diorite",       "stone_diorite_smooth" },
    {"granite",                "stone_granite"        },
    {"polished_granite",       "stone_granite_smooth" },
    {"mossy_cobblestone",      "cobblestone_mossy"    },
    {"smooth_stone",           "stone_slab_top"       },
    {"smooth_stone_slab_side", "stone_slab_side"      },
    {"sandstone",              "sandstone_normal"     },
    {"sandstone_bottom",       "sandstone_bottom"     },
    {"cut_sandstone",          "sandstone_smooth"     },
    {"chiseled_sandstone",     "sandstone_carved"     },
    {"red_sandstone",          "red_sandstone_normal" },
    {"cut_red_sandstone",      "red_sandstone_smooth" },
    {"chiseled_red_sandstone", "red_sandstone_carved" },
    {"nether_bricks",          "nether_brick"         },
    {"red_nether_bricks",      "red_nether_brick"     },
    {"prismarine",             "prismarine_rough"     },
    {"prismarine_bricks",      "prismarine_bricks"    },
    {"dark_prismarine",        "prismarine_dark"      },
    {"end_stone_bricks",       "end_bricks"           },
    {"purpur_block",           "purpur_block"         },
    {"quartz_block_side",      "quartz_block_side"    },
    {"quartz_block_top",       "quartz_block_top"     },
    {"quartz_block_bottom",    "quartz_block_bottom"  },
    {"terracotta",             "hardened_clay"        },
    {"snow",                   "snow"                 },
    {"glass",                  "glass"                },
};

constexpr size_t maxStripHeight = 16384;
constexpr size_t maxStripPixels = 16 * 1024 * 1024;

struct FrameLayout {
    struct Sample {
        int from, to, elapsed, duration;
    };
    int width;
    int height;
    int side;
    int ticks = 1;
    bool blend = false;
    std::vector<int> order;
    std::vector<Sample> samples;
};

#include "mod/BuiltinModels.inc"

class Converter {
public:
    Layered&                     src;
    std::vector<std::string>     notes;
    std::unordered_set<std::string> noteSet;
    std::set<std::string>        missing;
    std::map<std::string, std::string> textures; // Java texture "ns:path" -> jpb key
    std::map<std::string, std::pair<std::string, int>> rotated; // rotated image key -> (Java texture, angle)
    std::map<std::string, FrameLayout> frameLayouts;
    std::unordered_map<std::string, int> frameCache;
    std::unordered_map<std::string, std::pair<std::optional<Resolved>, bool>> modelCache;
    bool hit         = false; // whether the current block used a model from the pack
    bool fromPack    = false;
    bool stateInPack = false;

    std::string tag;
    Converter(Layered& s, std::string t) : src(s), tag(std::move(t)) {}

    void note(std::string msg) {
        if (noteSet.insert(msg).second) notes.push_back(std::move(msg));
    }

    std::optional<ojson> rawModel(std::string const& rid) {
        auto [ns, path] = splitId(rid);
        auto file       = "assets/" + ns + "/models/" + path + ".json";
        auto data       = src.read(file);
        if (!data && ns == "minecraft") {
            // Without the Java jar, common vanilla parents come from Kiln's own stand-ins
            if (auto it = kBuiltinModels.find(path); it != kBuiltinModels.end()) return parseJson(it->second);
        }
        if (!data) return std::nullopt;
        if (src.inPack(file)) fromPack = true;
        auto j = parseJson(*data);
        if (!j) note("Cannot read model: " + rid);
        return j;
    }

    std::optional<Resolved> const& resolveModel(std::string const& rid) {
        if (auto it = modelCache.find(rid); it != modelCache.end()) {
            hit |= it->second.second;
            return it->second.first;
        }
        fromPack = false;
        Resolved                r;
        bool                    haveEl = false;
        std::string             cur    = rid;
        std::unordered_set<std::string> seen;
        while (!cur.empty() && seen.insert(cur).second) {
            auto [nameSpace, path] = splitId(cur);
            if (nameSpace == "minecraft" && path.starts_with("builtin/")) {
                r.generatedItem = !haveEl && path == "builtin/generated";
                break;
            }
            auto m = rawModel(cur);
            if (!m || !m->is_object()) {
                // This built-in sprite parent declares no extra texture layers or block geometry.
                if (!src.base && !m && nameSpace == "minecraft" && path == "item/generated" && !haveEl) {
                    r.generatedItem = true;
                    break;
                }
                if (!haveEl) missing.insert(cur);
                break;
            }
            if (m->contains("textures") && (*m)["textures"].is_object())
                for (auto& [k, v] : (*m)["textures"].items())
                    if (!r.textures.contains(k)) r.textures[k] = v;
            if (!haveEl && m->contains("elements")) {
                r.elements = (*m)["elements"];
                haveEl     = true;
            }
            cur = m->contains("parent") && (*m)["parent"].is_string() ? (*m)["parent"].get<std::string>() : "";
        }
        std::optional<Resolved> out;
        if (haveEl || r.generatedItem) out = std::move(r);
        auto& slot = modelCache[rid];
        slot       = {std::move(out), fromPack};
        hit |= fromPack;
        return slot.first;
    }

    static std::optional<std::string> resolveTex(std::string ref, ojson const& tex) {
        std::unordered_set<std::string> seen;
        while (ref.starts_with("#")) {
            auto key = ref.substr(1);
            if (seen.count(key) || !tex.contains(key) || !tex[key].is_string()) return std::nullopt;
            seen.insert(key);
            ref = tex[key].get<std::string>();
        }
        return ref;
    }

    bool appendGeneratedLayers(
        std::string const& rid, ojson const* tints, std::vector<ItemLayer>& layers, bool& fromPack
    ) {
        auto const& model = resolveModel(rid);
        if (!model || !model->generatedItem || (tints && !tints->is_array())) return false;
        fromPack |= modelCache.at(rid).second;
        auto before = layers.size();
        for (int i = 0; i < 5; ++i) {
            auto key = "layer" + std::to_string(i);
            if (!model->textures.contains(key)) break;
            auto texture = resolveTex("#" + key, model->textures);
            if (!texture || texture->empty() || layers.size() == 32) return false;
            auto color = tints && size_t(i) < tints->size()
                ? constantItemTint((*tints)[i]) : std::optional<uint32_t>{whiteItemTint};
            if (!color) return false;
            auto [nameSpace, path] = splitId(*texture);
            layers.push_back({nameSpace + ":" + path, *color});
        }
        return layers.size() != before;
    }

    bool collectItemLayers(ojson const& node, std::vector<ItemLayer>& layers, bool& fromPack, int depth = 0) {
        if (depth == 16 || !node.is_object() || node.contains("transformation")
            || !node.contains("type") || !node["type"].is_string()) return false;
        auto const& type = node["type"].get_ref<std::string const&>();
        if (type == "minecraft:empty" || type == "empty") return true;
        if (type == "minecraft:composite" || type == "composite") {
            auto children = node.find("models");
            if (children == node.end() || !children->is_array()) return false;
            for (auto const& child : *children)
                if (!collectItemLayers(child, layers, fromPack, depth + 1)) return false;
            return true;
        }
        if ((type != "minecraft:model" && type != "model") || !node.contains("model") || !node["model"].is_string())
            return false;
        auto [nameSpace, path] = splitId(node["model"].get<std::string>());
        auto tints = node.find("tints");
        return appendGeneratedLayers(nameSpace + ":" + path, tints == node.end() ? nullptr : &*tints, layers, fromPack);
    }

    std::vector<ItemLayer> generatedItemLayers(std::string const& candidate, bool legacyItems) {
        if (!candidate.starts_with("item/")) return {};
        auto file = "assets/minecraft/items/" + candidate.substr(5) + ".json";
        auto id = "minecraft:" + candidate;
        bool fromPack = false;
        std::vector<ItemLayer> layers;
        if (auto text = src.read(file)) {
            auto definition = parseJson(*text);
            if (!definition || !definition->is_object() || !definition->contains("model")) return {};
            fromPack = src.inPack(file);
            if (!collectItemLayers(definition->at("model"), layers, fromPack)) return {};
        } else if (!legacyItems || !appendGeneratedLayers(id, nullptr, layers, fromPack)) {
            return {};
        }

        if (!fromPack) return {};
        // The ordinary name mapping already represents an unchanged one-layer sprite.
        if (layers.size() == 1 && layers.front().texture == id && layers.front().tint == whiteItemTint) return {};
        return layers;
    }

    std::string texKey(std::string const& tid) {
        auto [ns, path] = splitId(tid);
        auto full       = ns + ":" + path;
        if (auto it = textures.find(full); it != textures.end()) return it->second;
        std::string safe = "jpb" + tag + "_"; // Names are per pack (so several enabled packs never collide)
        for (char c : ns + "_" + path) {
            char l = (char)std::tolower((unsigned char)c);
            safe += ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9') || l == '_') ? l : '_';
        }
        // Merely folding '/' and '_' into one character would map different images to the same key.
        safe += "_" + sha1Hex(full);
        textures[full] = safe;
        return safe;
    }

    void configureTimeline(FrameLayout& layout, ojson const& metadata, int originalCount, std::string const& full) {
        if (metadata.contains("frametime")) {
            if (auto ticks = formatNumber(metadata["frametime"]); ticks && *ticks > 0) layout.ticks = *ticks;
            else note("Invalid animation frametime: " + full);
        }
        layout.blend = metadata.contains("interpolate") && metadata["interpolate"] == true;
        if (!metadata.contains("frames") || !metadata["frames"].is_array()) return;

        std::vector<std::pair<int, int>> frames;
        int step = 0;
        for (auto const& frame : metadata["frames"]) {
            auto index = formatNumber(frame.is_object() && frame.contains("index") ? frame["index"] : frame);
            auto duration = frame.is_object() && frame.contains("time") ? formatNumber(frame["time"]) : std::optional<int>{layout.ticks};
            if (!index || *index >= originalCount || !duration || *duration == 0) {
                note("Animation contains an invalid frame: " + full);
                continue;
            }
            frames.emplace_back(*index, *duration);
            step = std::gcd(step, *duration);
        }
        if (frames.empty()) return;

        constexpr size_t maxTimelineFrames = 16384;
        size_t count = 0;
        for (auto const& [_, duration] : frames) {
            count += duration / step;
            if (count > maxTimelineFrames) {
                note("Animation exceeds the frame limit; playing at even intervals: " + full);
                for (auto const& [index, time] : frames) layout.order.push_back(index);
                return;
            }
        }
        layout.ticks = step;
        size_t capacity = std::min(maxStripHeight / layout.side, maxStripPixels / (size_t(layout.side) * layout.side));
        if (layout.blend && count - frames.size() > capacity - originalCount) {
            layout.blend = false;
            note("Skipping interpolation: the animation image exceeds the conversion size limit: " + full);
        }
        for (size_t i = 0; i < frames.size(); ++i) {
            auto [index, duration] = frames[i];
            int next = frames[(i + 1) % frames.size()].first;
            layout.order.push_back(index);
            for (int elapsed = step; elapsed < duration; elapsed += step) {
                if (!layout.blend || index == next) {
                    layout.order.push_back(index);
                } else {
                    layout.order.push_back(originalCount + int(layout.samples.size()));
                    layout.samples.push_back({index, next, elapsed, duration});
                }
            }
        }
    }

    // Frame count of an animated texture (.mcmeta contains "animation")
    int frames(std::string const& tid) {
        auto [ns, path] = splitId(tid);
        auto full       = ns + ":" + path;
        if (auto it = frameCache.find(full); it != frameCache.end()) return it->second;
        int  n    = 1;
        std::optional<std::string> meta;
        auto png = src.read("assets/" + ns + "/textures/" + path + ".png", &meta);
        if (meta && png && png->size() >= 24 && png->compare(12, 4, "IHDR") == 0) {
            auto j = parseJson(*meta);
            if (j && j->is_object() && j->contains("animation") && (*j)["animation"].is_object()) {
                auto&    a  = (*j)["animation"];
                auto     be = [&](size_t o) {
                    auto b = reinterpret_cast<unsigned char const*>(png->data()) + o;
                    return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | uint32_t(b[3]);
                };
                auto w = be(16), h = be(20);
                if (w > 0 && h > 0 && w <= INT_MAX && h <= INT_MAX) {
                    auto width = a.contains("width") ? formatNumber(a["width"]) : std::optional<int>{int(a.contains("height") ? w : std::min(w, h))};
                    auto height = a.contains("height") ? formatNumber(a["height"]) : std::optional<int>{int(a.contains("width") ? h : std::min(w, h))};
                    if (!width || !height || *width <= 0 || *height <= 0 || w % *width || h % *height) {
                        note("Animation frame size does not match the image: " + full);
                    } else if (auto count = uint64_t(w / *width) * (h / *height); count > 1 && count <= INT_MAX) {
                        // Each axis must enlarge by an integer factor to keep
                        // the original pixel boundaries at the same UVs.
                        auto side = uint64_t(*width / std::gcd(*width, *height)) * *height;
                        if (side > maxStripHeight / count || side * side > maxStripPixels / count) {
                            note("Vertical animation strip exceeds the conversion size limit: " + full);
                        } else {
                            n = int(count);
                            FrameLayout layout{*width, *height, int(side)};
                            configureTimeline(layout, a, n, full);
                            frameLayouts.emplace(full, std::move(layout));
                        }
                    }
                }
            }
        }
        frameCache[full] = n;
        return n;
    }

    FrameLayout const* frameLayout(std::string const& tid) {
        auto [ns, path] = splitId(tid);
        auto full = ns + ":" + path;
        frames(full);
        auto it = frameLayouts.find(full);
        return it == frameLayouts.end() ? nullptr : &it->second;
    }

    // Whether the texture's uv range contains translucent pixels (alpha between 0 and 255)
    std::unordered_map<std::string, std::pair<int, std::vector<unsigned char>>> alphaCache; // width, and transparent/translucent flags for all frames
    // Returns: (has transparent pixels, has translucent pixels)
    std::pair<bool, bool> alphaKinds(std::string const& tid, float const* uv) {
        auto [ns, path] = splitId(tid);
        auto key        = ns + ":" + path;
        auto it         = alphaCache.find(key);
        if (it == alphaCache.end()) {
            std::pair<int, std::vector<unsigned char>> entry{0, {}};
            if (auto png = src.read("assets/" + ns + "/textures/" + path + ".png")) {
                int  w = 0, h = 0, ch = 0;
                auto px = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png->data()), (int)png->size(), &w, &h, &ch, 4);
                if (px) {
                    auto layout = frameLayout(key);
                    int fw = layout ? layout->width : w;
                    int fh = layout ? layout->height : h;
                    entry.first = fw;
                    entry.second.resize((size_t)fw * fh);
                    std::vector<bool> selected;
                    if (layout && !layout->order.empty()) {
                        selected.resize(size_t(w / fw) * (h / fh));
                        for (int frame : layout->order)
                            if (size_t(frame) < selected.size()) selected[frame] = true;
                    }
                    for (int y = 0; y < h; ++y)
                        for (int x = 0; x < w; ++x) {
                            if (!selected.empty() && !selected[size_t(y / fh) * (w / fw) + x / fw]) continue;
                            auto& alpha = entry.second[(size_t)(y % fh) * fw + x % fw];
                            auto sample = px[((size_t)y * w + x) * 4 + 3];
                            if (sample == 0) alpha |= 1;
                            else if (sample < 255) alpha |= 2;
                            else alpha |= 4;
                        }
                    if (layout && layout->blend) {
                        // Interpolating between a clear and an opaque pixel creates partial alpha.
                        for (auto& alpha : entry.second)
                            if ((alpha & 5) == 5) alpha |= 2;
                    }
                    stbi_image_free(px);
                }
            }
            it = alphaCache.emplace(key, std::move(entry)).first;
        }
        int w = it->second.first;
        if (w <= 0) return {false, false};
        int   h  = (int)(it->second.second.size() / w);
        float k  = w / 16.0f, kv = h / 16.0f;
        int   x0 = (int)std::floor(std::min(uv[0], uv[2]) * k), x1 = (int)std::ceil(std::max(uv[0], uv[2]) * k);
        int   y0 = (int)std::floor(std::min(uv[1], uv[3]) * kv), y1 = (int)std::ceil(std::max(uv[1], uv[3]) * kv);
        bool clear = false, partial = false;
        for (int y = std::max(0, y0); y < std::min(h, y1); ++y)
            for (int x = std::max(0, x0); x < std::min(w, x1); ++x) {
                auto a = it->second.second[(size_t)y * w + x];
                clear |= (a & 1) != 0;
                partial |= (a & 2) != 0;
            }
        return {clear, partial};
    }

    // Elements with the Java rotation baked in (x first, then y); nullopt when the model cannot be drawn
    std::optional<std::vector<El>> bake(std::string const& rid, int xrot, int yrot, int zrot, bool uvlock) {
        auto const& res = resolveModel(rid);
        if (!res || !res->elements.is_array()) return std::nullopt;
        std::vector<El> out;
        for (auto const& e : res->elements) {
            if (!e.is_object() || !e.contains("from") || !e.contains("to")) continue;
            auto vector3 = [](ojson const& value) {
                return value.is_array() && value.size() == 3
                    && std::all_of(value.begin(), value.end(), [](ojson const& v) {
                        return v.is_number() && std::isfinite(v.get<double>());
                    });
            };
            if (!vector3(e["from"]) || !vector3(e["to"])) {
                note("Model from/to must each be an array of 3 numbers: " + rid);
                return std::nullopt;
            }
            El el;
            if (e.contains("rotation") && e["rotation"].is_object()) {
                auto const& r = e["rotation"];
                if (r.contains("axis") || r.contains("angle")) {
                    auto a = r.value("axis", std::string("y"));
                    el.axis = a == "x" ? 0 : a == "z" ? 2 : 1;
                    el.angle = r.value("angle", 0.0f);
                    el.rescale = r.value("rescale", false);
                    el.rotated = el.angle != 0.0f;
                } else if (r.contains("x") || r.contains("y") || r.contains("z")) {
                    std::array<float, 3> angles{r.value("x", 0.0f), r.value("y", 0.0f), r.value("z", 0.0f)};
                    if (!std::ranges::all_of(angles, [](float angle) { return std::isfinite(angle); })
                        || !r.contains("origin") || !vector3(r["origin"])) {
                        note("A 3-axis model rotation needs finite angles and an origin of 3 numbers: " + rid);
                        return std::nullopt;
                    }
                    el.rotated = angles != std::array<float, 3>{};
                    if (el.rotated) el.rotationMatrix = eulerElementMatrix(angles, r.value("rescale", false));
                }
                if (el.rotated && r.contains("origin") && vector3(r["origin"]))
                    for (int i = 0; i < 3; ++i) el.origin[i] = r["origin"][i].get<float>();
            }
            for (int i = 0; i < 3; ++i) {
                el.from[i] = e["from"][i].get<float>();
                el.to[i]   = e["to"][i].get<float>();
            }
            if (e.contains("faces") && e["faces"].is_object()) {
                for (auto& [rawName, f] : e["faces"].items()) {
                    auto fname = alias(rawName);
                    if (!isFace(fname) || !f.is_object()) continue;
                    auto texture = f.value("texture", std::string{});
                    // Some packs omit the '#' on numbered texture slots.
                    if (isBareNumericSlot(texture, res->textures)
                        && !src.read("assets/minecraft/textures/" + texture + ".png")) {
                        texture.insert(texture.begin(), '#');
                    }
                    auto tid = resolveTex(std::move(texture), res->textures);
                    if (!tid) continue;
                    Face face;
                    if (f.contains("uv") && f["uv"].is_array() && f["uv"].size() == 4)
                        for (int i = 0; i < 4; ++i) face.uv[i] = f["uv"][i].get<float>();
                    else {
                        auto a = autoUv(fname, el.from, el.to);
                        std::copy(a.begin(), a.end(), face.uv);
                    }
                    if (std::ranges::any_of(face.uv, [](float uv) { return !std::isfinite(uv); })) {
                        note("Invalid face UV: " + rid);
                        continue;
                    }
                    if (std::ranges::any_of(face.uv, [](float uv) { return uv < 0 || uv > 16; })) {
                        note("Clipped an out-of-tile face UV: " + rid);
                        for (auto& uv : face.uv) uv = std::clamp(uv, 0.0f, 16.0f);
                    }
                    face.rot = ((f.value("rotation", 0) % 360) + 360) % 360;
                    frames(*tid); // remember whether the texture is animated
                    face.tex  = texKey(*tid);
                    face.jtex = *tid;
                    if (f.contains("cullface") && f["cullface"].is_string()) {
                        auto c = alias(f["cullface"].get<std::string>());
                        if (isFace(c)) face.cull = c;
                    }
                    face.tint         = f.value("tintindex", -1);
                    face.noShade      = !e.value("shade", true);
                    el.faces[fname] = face;
                }
            }
            // Elements with from > to on some axis (such as RT's glowing boxes). In Java the faces flip and only the inward sides are visible.
            // With an odd number of inverted axes, each face is re-placed as a face of the opposite direction where Java puts it (negative faces at "from", positive at "to")
            std::vector<El> parts;
            {
                int inverted = 0;
                for (int i = 0; i < 3; ++i) inverted += el.from[i] > el.to[i];
                if (inverted % 2 == 1) {
                    static std::map<std::string, std::pair<int, bool>> const axisOf{
                        {"down",  {1, false}},
                        {"up",    {1, true} },
                        {"north", {2, false}},
                        {"south", {2, true} },
                        {"west",  {0, false}},
                        {"east",  {0, true} }
                    };
                    static std::map<std::string, std::string> const opposite{
                        {"down",  "up"   },
                        {"up",    "down" },
                        {"north", "south"},
                        {"south", "north"},
                        {"west",  "east" },
                        {"east",  "west" }
                    };
                    for (auto& [fname, f] : el.faces) {
                        auto [a, positive] = axisOf.at(fname);
                        El one             = el;
                        one.faces.clear();
                        for (int i = 0; i < 3; ++i) {
                            one.from[i] = std::min(el.from[i], el.to[i]);
                            one.to[i]   = std::max(el.from[i], el.to[i]);
                        }
                        // Faces on an inverted axis keep their direction but swap places. Faces on other axes stay in place but flip direction
                        bool  flippedAxis = el.from[a] > el.to[a];
                        float plane       = positive ? el.to[a] : el.from[a];
                        one.from[a] = one.to[a] = plane;
                        Face g                  = f;
                        g.cull.clear();
                        one.faces[flippedAxis ? fname : opposite.at(fname)] = g;
                        parts.push_back(std::move(one));
                    }
                } else {
                    for (int i = 0; i < 3; ++i) {
                        float lo = std::min(el.from[i], el.to[i]), hi = std::max(el.from[i], el.to[i]);
                        el.from[i] = lo, el.to[i] = hi;
                    }
                    parts.push_back(std::move(el));
                }
            }
            for (auto& el : parts) {
            // Rotate (same order as Java: x then y)
            static std::map<std::string, std::string> const faceY{
                {"north", "east" },
                {"east",  "south"},
                {"south", "west" },
                {"west",  "north"},
                {"up",    "up"   },
                {"down",  "down" }
            };
            // Java x rotation (-90 degree steps): y' = z, z' = 16 - y. north->down, down->south, south->up, up->north
            static std::map<std::string, std::string> const faceX{
                {"north", "down" },
                {"down",  "south"},
                {"south", "up"   },
                {"up",    "north"},
                {"east",  "east" },
                {"west",  "west" }
            };
            // Java z rotation: east->down, down->west, west->up, up->east.
            static std::map<std::string, std::string> const faceZ{
                {"east", "down"}, {"down", "west"}, {"west", "up"},
                {"up", "east"}, {"north", "north"}, {"south", "south"}
            };
            for (int pass = 0; pass < 3; ++pass) {
                bool  isY   = pass == 1;
                bool  isZ   = pass == 2;
                int   deg   = isZ ? zrot : (isY ? yrot : xrot);
                auto& fmap  = isZ ? faceZ : (isY ? faceY : faceX);
                int   steps = ((deg / 90) % 4 + 4) % 4;
                for (int s = 0; s < steps; ++s) {
                    auto rp = [&](float const* p, float* o) {
                        if (isZ) o[0] = p[1], o[1] = 16 - p[0], o[2] = p[2];
                        else if (isY) o[0] = 16 - p[2], o[1] = p[1], o[2] = p[0];
                        else o[0] = p[0], o[1] = p[2], o[2] = 16 - p[1];
                    };
                    float a[3], b[3];
                    rp(el.from, a);
                    rp(el.to, b);
                    for (int i = 0; i < 3; ++i) {
                        el.from[i] = std::min(a[i], b[i]);
                        el.to[i]   = std::max(a[i], b[i]);
                    }
                    if (el.rotated) {
                        // Rotate the element rotation origin and axis too (y: x axis->z, z axis->-x. x: y axis->-z, z axis->y)
                        float o[3];
                        rp(el.origin, o);
                        std::copy(o, o + 3, el.origin);
                        if (el.rotationMatrix) {
                            // Move the element transform M to T * M * T^-1 to follow the variant rotation T.
                            auto const sourceAxis = isZ ? std::array{1, 0, 2} : isY ? std::array{2, 1, 0} : std::array{0, 2, 1};
                            auto const sign = isY ? std::array{-1, 1, 1} : isZ ? std::array{1, -1, 1} : std::array{1, 1, -1};
                            auto const matrix = *el.rotationMatrix;
                            for (int row = 0; row < 3; ++row)
                                for (int col = 0; col < 3; ++col)
                                    (*el.rotationMatrix)[row * 3 + col] =
                                        sign[row] * sign[col] * matrix[sourceAxis[row] * 3 + sourceAxis[col]];
                        } else if (isZ) {
                            if (el.axis == 0) el.axis = 1, el.angle = -el.angle;
                            else if (el.axis == 1) el.axis = 0;
                        } else if (isY) {
                            if (el.axis == 0) el.axis = 2;
                            else if (el.axis == 2) el.axis = 0, el.angle = -el.angle;
                        } else {
                            if (el.axis == 1) el.axis = 2, el.angle = -el.angle;
                            else if (el.axis == 2) el.axis = 1;
                        }
                    }
                    std::map<std::string, Face> nf;
                    for (auto& [fname, f] : el.faces) {
                        Face g = f;
                        if (!g.cull.empty()) g.cull = fmap.at(g.cull);
                        int faceTurn = 0;
                        if (isZ) faceTurn = fname == "north" ? 270 : 90;
                        else if (isY) {
                            if (fname == "up") faceTurn = 90;
                            else if (fname == "down") faceTurn = 270;
                        } else {
                            if (fname == "east") faceTurn = 90;
                            else if (fname == "west") faceTurn = 270;
                            else if (fname == "north" || fname == "up") faceTurn = 180;
                        }
                        // UV lock rotates the sampled crop around the sprite center,
                        // canceling the turn of the face while retaining any authored face rotation.
                        if (uvlock) rotateTextureCrop(g.uv, faceTurn);
                        else g.rot = (g.rot + faceTurn) % 360;
                        nf[fmap.at(fname)] = g;
                    }
                    el.faces = std::move(nf);
                }
            }
            for (auto& [fname, f] : el.faces) {
                auto alpha = alphaKinds(f.jtex, f.uv);
                f.cutout = alpha.first;
                f.blend = alpha.second;
                // 180 degrees can be expressed by swapping uv
                if (f.rot == 180) {
                    std::swap(f.uv[0], f.uv[2]);
                    std::swap(f.uv[1], f.uv[3]);
                    f.rot = 0;
                }
                                // Bedrock face rotation (Flip) rotates around the block center, so faces smaller than the block land somewhere else.
                // Create a rotated image for every face and use it
                if (f.rot == 90 || f.rot == 270) {
                    rotateTextureCrop(f.uv, f.rot);
                    auto key     = f.tex + "_r" + std::to_string(f.rot);
                    rotated[key] = {f.jtex, f.rot};
                    f.tex        = key;
                    f.rot        = 0;
                }
            }
            out.push_back(std::move(el));
            }
        }
        return out;
    }

    std::optional<std::vector<Model>> bakeEntries(ojson const& v) {
        std::vector<ojson> entries;
        if (v.is_array())
            for (auto& x : v) entries.push_back(x);
        else entries.push_back(v);
        std::vector<Model> models;
        for (auto& e : entries) {
            if (!e.is_object() || !e.contains("model") || !e["model"].is_string()) return std::nullopt;
            auto rid = e["model"].get<std::string>();
            if (rid.find(':') == std::string::npos) rid = "minecraft:" + rid;
            int x = e.value("x", 0), y = e.value("y", 0), z = e.value("z", 0);
            if (x % 90 || y % 90 || z % 90) return std::nullopt;
            auto baked = bake(rid, x, y, z, e.value("uvlock", false));
            if (!baked) return std::nullopt; // Dropping only some weighted candidates would change the original selection probabilities.
            models.push_back({e.value("weight", 1), std::move(*baked), modelCache.at(rid).second});
        }
        return models;
    }

    std::optional<BlockDef> blockstate(
        std::string const& name, std::string_view data, std::set<std::string> const& coveredSelectors
    ) {
        auto bs = parseJson(data);
        if (!bs || !bs->is_object()) return std::nullopt;
        auto bakeForState = [&](ojson const& entries, std::string const& state) {
            try {
                if (auto models = bakeEntries(entries); models && !models->empty()) return std::move(*models);
            } catch (ojson::exception const& ex) {
                note("Cannot read the model for a state: minecraft:" + name + " (" + state + "): " + ex.what());
                return std::vector<Model>{};
            }
            if (stateInPack || hit)
                note("Cannot convert the model for a state: minecraft:" + name + " (" + state + ")");
            return std::vector<Model>{};
        };
        BlockDef out;
        if (bs->contains("multipart") && (*bs)["multipart"].is_array()) {
            // Parts with their own conditions (fences, walls, glass panes, redstone, etc.)
            out.multipart = true;
            for (auto& part : (*bs)["multipart"]) {
                if (!part.is_object()) return std::nullopt;
                auto when = part.value("when", ojson());
                auto models = bakeForState(part.value("apply", ojson()), "multipart " + when.dump());
                out.parts.push_back({std::move(when), std::move(models)});
            }
        }
        if (bs->contains("variants") && (*bs)["variants"].is_object()) {
            for (auto& [key, v] : (*bs)["variants"].items()) {
                auto selector = normalizeKey(key);
                if (!coveredSelectors.contains(selector))
                    out.variants.emplace_back(std::move(selector), bakeForState(v, key));
            }
        }
        if (out.parts.empty() && out.variants.empty()) return std::nullopt;
        return out;
    }
};

using TileIndex = std::pair<std::string, int>;
struct NativeTile {
    ojson fields;
    bool originalFlipbookSource = false;
};
using NativeFlipbooks = std::map<std::string, std::map<TileIndex, NativeTile>>;

// From Bedrock terrain_texture.json: file name -> key (#index)
std::unordered_map<std::string, std::string> loadBedrockTerrain(fs::path const& dir, NativeFlipbooks& byPath) {
    std::unordered_map<std::string, std::string> result;
    std::error_code                              ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return result;
    std::vector<fs::path> files, flipFiles;
    for (auto& e : fs::directory_iterator(dir, ec)) {
        if (!pathUtf8(e.path().filename()).starts_with("vanilla")) continue;
        auto textures = e.path() / "textures";
        if (fs::is_regular_file(textures / "terrain_texture.json", ec)) files.push_back(textures / "terrain_texture.json");
        if (fs::is_regular_file(textures / "flipbook_textures.json", ec)) flipFiles.push_back(textures / "flipbook_textures.json");
    }
    std::sort(files.begin(), files.end());
    std::sort(flipFiles.begin(), flipFiles.end());
    std::map<TileIndex, ojson> existing;
    for (auto const& file : flipFiles) {
        auto text = readFile(file);
        auto entries = text ? parseJson(*text) : std::nullopt;
        if (!entries || !entries->is_array()) continue;
        for (auto& e : *entries) {
            if (!e.is_object() || !e.contains("flipbook_texture") || !e["flipbook_texture"].is_string()
                || !e.contains("atlas_tile") || !e["atlas_tile"].is_string()) continue;
            auto const* index = e.contains("atlas_tile_variant") ? &e["atlas_tile_variant"]
                              : e.contains("atlas_index") ? &e["atlas_index"] : nullptr;
            auto variant = index ? formatNumber(*index) : std::optional<int>{0};
            if (!variant) continue;
            TileIndex tile{e["atlas_tile"].get<std::string>(), *variant};
            existing[std::move(tile)] = std::move(e);
        }
    }
    ojson merged = ojson::object();
    for (auto& f : files) {
        auto t = readFile(f);
        if (!t) continue;
        auto j = parseJson(*t);
        if (!j || !j->is_object() || !j->contains("texture_data")) continue;
        for (auto& [k, v] : (*j)["texture_data"].items()) merged[k] = v;
    }
    std::unordered_map<std::string, std::pair<std::tuple<int, int, size_t>, std::string>> byFile;
    for (auto& [key, v] : merged.items()) {
        if (!v.is_object() || !v.contains("textures")) continue;
        auto const&        tex = v["textures"];
        std::vector<ojson> items;
        if (tex.is_array())
            for (auto& x : tex) items.push_back(x);
        else items.push_back(tex);
        for (size_t i = 0; i < items.size(); ++i) {
            auto t = items[i];
            if (t.is_object()) t = t.value("path", ojson{});
            if (!t.is_string()) continue;
            auto s    = t.get<std::string>();
            auto base = s.substr(s.rfind('/') == std::string::npos ? 0 : s.rfind('/') + 1);
            auto ref  = items.size() == 1 ? key : key + "#" + std::to_string(i);
            ojson target{{"atlas_tile", key}};
            if (items.size() > 1) {
                target["atlas_index"] = i;
                target["atlas_tile_variant"] = i;
            }
            auto tile = TileIndex{key, int(i)};
            if (auto prior = existing.find(tile); prior != existing.end() && prior->second.contains("replicate"))
                target["replicate"] = prior->second["replicate"];
            byPath[s][tile] = {std::move(target), false};
            std::tuple<int, int, size_t> rank{base.starts_with(key) ? 0 : 1, items.size() == 1 ? 0 : 1, items.size()};
            auto it = byFile.find(base);
            if (it == byFile.end() || rank < it->second.first) byFile[base] = {rank, ref};
        }
    }
    for (auto const& [tile, entry] : existing) {
        // Some existing flipbooks refer to another path than the terrain tile.
        if (!merged.contains(tile.first)) continue;
        ojson target{{"atlas_tile", tile.first}};
        for (auto field : {"atlas_index", "atlas_tile_variant", "replicate"})
            if (entry.contains(field)) target[field] = entry[field];
        byPath[entry["flipbook_texture"].get<std::string>()][tile] = {std::move(target), true};
    }
    for (auto& [k, v] : byFile) result[k] = v.second;
    return result;
}

// Java flow textures (water_flow, lava_flow) and Bedrock's differ in layout. Each Bedrock frame repeats one tile
// 2x2; that tile is the middle half of the Java frame with its halves swapped (found by Tessera, LGPL-3.0, and checked
// against the vanilla images). The input is a vertical strip of square frames.
std::string javaFlowToBedrock(std::string const& png) {
    int  w = 0, h = 0, ch = 0;
    auto px = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png.data()), (int)png.size(), &w, &h, &ch, 4);
    if (!px) return {};
    if (w < 4 || w % 4 || h % w) {
        stbi_image_free(px);
        return {};
    }
    int const half = w / 2, quarter = w / 4;
    std::vector<unsigned char> out(size_t(w) * h * 4);
    for (int k = 0; k < h / w; ++k)
        for (int y = 0; y < w; ++y)
            for (int x = 0; x < w; ++x) {
                int const sx = quarter + (x % half + quarter) % half;
                int const sy = quarter + (y % half + quarter) % half;
                std::memcpy(&out[((size_t(k) * w + y) * w + x) * 4], &px[((size_t(k) * w + sy) * w + sx) * 4], 4);
            }
    stbi_image_free(px);
    std::string result;
    stbi_write_png_to_func(
        [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
        &result, w, h, 4, out.data(), w * 4
    );
    return result;
}

std::string layoutPng(std::string const& png, int deg, FrameLayout const* layout) {
    int  w = 0, h = 0, ch = 0;
    auto px = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png.data()), (int)png.size(), &w, &h, &ch, 4);
    if (!px) return {};
    int fw = layout ? layout->width : w, fh = layout ? layout->height : h;
    if (w % fw || h % fh) {
        stbi_image_free(px);
        return {};
    }
    int columns = w / fw, count = columns * (h / fh);
    size_t samples = layout ? layout->samples.size() : 0;
    if (deg == 0 && columns == 1 && (!layout || fw == fh) && samples == 0) {
        stbi_image_free(px);
        return png;
    }
    int ow = layout ? layout->side : (deg == 0 ? fw : fh);
    int oh = layout ? layout->side : (deg == 0 ? fh : fw);
    size_t stride = size_t(ow) * oh * 4;
    std::vector<unsigned char> out(stride * (count + samples));
    int rotatedWidth = deg == 0 ? fw : fh;
    int rotatedHeight = deg == 0 ? fh : fw;
    int scaleX = ow / rotatedWidth, scaleY = oh / rotatedHeight;
    for (int k = 0; k < count; ++k)
        for (int y = 0; y < oh; ++y)
            for (int x = 0; x < ow; ++x) {
                int col = x / scaleX, row = y / scaleY;
                int sourceX = deg == 90 ? row : (deg == 270 ? fw - 1 - row : col);
                int sourceY = deg == 90 ? fh - 1 - col : (deg == 270 ? col : row);
                std::memcpy(
                    &out[(((size_t)k * oh + y) * ow + x) * 4],
                    &px[(((size_t)(k / columns) * fh + sourceY) * w + (k % columns) * fw + sourceX) * 4],
                    4
                );
            }
    stbi_image_free(px);
    for (size_t i = 0; i < samples; ++i) {
        auto const& sample = layout->samples[i];
        auto const* first = out.data() + size_t(sample.from) * stride;
        auto const* next = out.data() + size_t(sample.to) * stride;
        auto* dest = out.data() + (count + i) * stride;
        uint64_t after = sample.elapsed, before = sample.duration - sample.elapsed;
        for (size_t channel = 0; channel < stride; ++channel)
            dest[channel] = (first[channel] * before + next[channel] * after + sample.duration / 2) / sample.duration;
    }
    std::string result;
    stbi_write_png_to_func(
        [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
        &result,
        ow,
        oh * int(count + samples),
        4,
        out.data(),
        ow * 4
    );
    return result;
}

std::optional<std::string> generatedItemIcon(Converter& conv, std::vector<ItemLayer> const& layers) {
    if (layers.empty()) return std::nullopt;
    struct Image {
        std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels{nullptr, stbi_image_free};
        int width = 0, height = 0;
        std::array<unsigned, 3> tint{};
    };
    std::vector<Image> images;
    int width = 1, height = 1;
    constexpr int maxDimension = 16384;
    constexpr int maxPixels = 16 * 1024 * 1024;
    int64_t decodedPixels = 0;
    for (auto const& layer : layers) {
        auto [nameSpace, path] = splitId(layer.texture);
        std::optional<std::string> metadata;
        auto png = conv.src.read("assets/" + nameSpace + "/textures/" + path + ".png", &metadata);
        if (!png || png->size() > INT_MAX) return std::nullopt;
        if (metadata) {
            auto sprite = parseJson(*metadata);
            if (!sprite || sprite->contains("animation")) return std::nullopt;
        }
        Image image;
        int channels = 0;
        if (!stbi_info_from_memory(reinterpret_cast<stbi_uc const*>(png->data()), int(png->size()),
                                   &image.width, &image.height, &channels)
            || image.width <= 0 || image.height <= 0 || int64_t(image.width) * image.height > maxPixels)
            return std::nullopt;
        auto nextWidth = std::lcm(int64_t(width), int64_t(image.width));
        auto nextHeight = std::lcm(int64_t(height), int64_t(image.height));
        if (nextWidth > maxDimension || nextHeight > maxDimension || nextHeight > maxPixels / nextWidth)
            return std::nullopt;
        if (layers.size() == 1 && layer.tint == whiteItemTint) return png;
        decodedPixels += int64_t(image.width) * image.height;
        if (decodedPixels > 5LL * maxPixels) return std::nullopt;
        width = int(nextWidth);
        height = int(nextHeight);
        image.tint = {(layer.tint >> 16) & 255, (layer.tint >> 8) & 255, layer.tint & 255};
        image.pixels.reset(stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png->data()), int(png->size()),
                                                &image.width, &image.height, &channels, 4));
        if (!image.pixels) return std::nullopt;
        images.push_back(std::move(image));
    }

    std::vector<stbi_uc> sprite(size_t(width) * height * 4);
    for (auto const& image : images) {
        int sx = width / image.width, sy = height / image.height;
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                auto source = image.pixels.get() + (size_t(y / sy) * image.width + x / sx) * 4;
                auto dest = sprite.data() + (size_t(y) * width + x) * 4;
                unsigned over = source[3] * 255u;
                unsigned under = dest[3] * (255u - source[3]);
                unsigned alpha = over + under;
                if (!alpha) continue;
                for (int rgb = 0; rgb < 3; ++rgb) {
                    auto tinted = (source[rgb] * image.tint[rgb] + 127) / 255;
                    dest[rgb] = (tinted * over + dest[rgb] * under + alpha / 2) / alpha;
                }
                dest[3] = (alpha + 127) / 255;
            }
        }
    }
    std::string png;
    if (!stbi_write_png_to_func(
            [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
            &png, width, height, 4, sprite.data(), width * 4))
        return std::nullopt;
    return png;
}

ojson faceJson(Face const& f) {
    ojson j;
    j["tex"]  = f.tex;
    // UV locking and plane merging can derive new endpoints after baking.
    j["uv"]   = ojson::array();
    for (auto uv : f.uv) j["uv"].push_back(std::clamp(uv, 0.0f, 16.0f));
    j["rot"]  = f.rot;
    j["cull"] = f.cull.empty() ? ojson(nullptr) : ojson(f.cull);
    j["tint"] = f.tint;
    if (f.noShade) j["noshade"] = true;
    if (f.blend) j["blend"] = true;
    if (f.cutout) j["cutout"] = true;
    return j;
}


// ------------------------------------------------------------------ merge overlapping thin planes into one
//
// Java draws later planes on top, but in Bedrock planes at the same height flicker (redstone dust, for example).
// When horizontal zero-thickness planes overlap at the same height, composite their textures in Java's order into one image.

struct Rgba {
    int                        w = 0, h = 0; // h is the height of one frame
    std::vector<unsigned char> px;
};

class PlaneMerger {
public:
    Converter&                          conv;
    std::string                         tag;
    std::map<std::string, std::string>  keyToJava; // jpb key -> Java texture "ns:path"
    std::map<std::string, int>          keyToRot;  // angle of rotated images
    std::map<std::string, std::string>  merged;    // signature of a merged image -> key
    std::map<std::string, std::string>  pngs;      // new key -> PNG
    std::map<std::string, std::optional<Rgba>> cache;

    PlaneMerger(Converter& c, std::string t) : conv(c), tag(std::move(t)) {
        for (auto& [full, key] : conv.textures) keyToJava[key] = full;
        for (auto& [key, rt] : conv.rotated) {
            auto [ns, path] = splitId(rt.first);
            keyToJava[key]  = ns + ":" + path;
            keyToRot[key]   = rt.second;
        }
    }

    Rgba const* image(std::string const& key) {
        if (auto it = cache.find(key); it != cache.end()) return it->second ? &*it->second : nullptr;
        std::optional<Rgba> out;
        if (auto jt = keyToJava.find(key); jt != keyToJava.end() && conv.frames(jt->second) == 1) {
            auto [ns, path] = splitId(jt->second);
            if (auto png = conv.src.read("assets/" + ns + "/textures/" + path + ".png")) {
                int  w = 0, h = 0, ch = 0;
                auto p = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png->data()), (int)png->size(), &w, &h, &ch, 4);
                if (p) {
                    Rgba img{w, h, std::vector<unsigned char>(p, p + (size_t)w * h * 4)};
                    stbi_image_free(p);
                    int deg = keyToRot.count(key) ? keyToRot[key] : 0;
                    if (deg == 90 || deg == 270) {
                        Rgba r{h, w, std::vector<unsigned char>(img.px.size())};
                        for (int y = 0; y < h; ++y)
                            for (int x = 0; x < w; ++x) {
                                int nr = deg == 90 ? x : w - 1 - x, nc = deg == 90 ? h - 1 - y : y;
                                std::memcpy(&r.px[((size_t)nr * r.w + nc) * 4], &img.px[((size_t)y * w + x) * 4], 4);
                            }
                        img = std::move(r);
                    }
                    out = std::move(img);
                }
            }
        }
        auto& slot = cache[key];
        slot       = std::move(out);
        return slot ? &*slot : nullptr;
    }

    // Composite one face onto the canvas in block-face coordinates (0..16). For "down", v is 16 - z
    void paint(std::vector<unsigned char>& canvas, int R, El const& el, Face const& f, bool down, Rgba const& img) {
        float x0 = el.from[0], x1 = el.to[0], z0 = el.from[2], z1 = el.to[2];
        for (int cy = 0; cy < R; ++cy)
            for (int cx = 0; cx < R; ++cx) {
                float bx = (cx + 0.5f) * 16.0f / R;
                float bz = down ? 16.0f - (cy + 0.5f) * 16.0f / R : (cy + 0.5f) * 16.0f / R;
                if (bx < x0 || bx > x1 || bz < z0 || bz > z1) continue;
                float tu = (bx - x0) / std::max(1e-4f, x1 - x0);
                float tv = down ? (z1 - bz) / std::max(1e-4f, z1 - z0) : (bz - z0) / std::max(1e-4f, z1 - z0);
                float u  = f.uv[0] + tu * (f.uv[2] - f.uv[0]);
                float v  = f.uv[1] + tv * (f.uv[3] - f.uv[1]);
                int   sx = std::clamp((int)std::floor(u / 16.0f * img.w), 0, img.w - 1);
                int   sy = std::clamp((int)std::floor(v / 16.0f * img.h), 0, img.h - 1);
                auto  s  = &img.px[((size_t)sy * img.w + sx) * 4];
                auto  d  = &canvas[((size_t)cy * R + cx) * 4];
                float a  = s[3] / 255.0f;
                if (a <= 0) continue;
                // later planes go on top (alpha blending)
                float da = d[3] / 255.0f, oa = a + da * (1 - a);
                for (int c = 0; c < 3; ++c) d[c] = (unsigned char)std::round((s[c] * a + d[c] * da * (1 - a)) / std::max(oa, 1e-4f));
                d[3] = (unsigned char)std::round(oa * 255);
            }
    }

    std::string store(std::vector<unsigned char> const& canvas, int R) {
        std::string raw(reinterpret_cast<char const*>(canvas.data()), canvas.size());
        auto        hash = sha1Hex(raw + std::to_string(R)).substr(0, 16);
        if (auto it = merged.find(hash); it != merged.end()) return it->second;
        std::string out;
        stbi_write_png_to_func(
            [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
            &out, R, R, 4, canvas.data(), R * 4
        );
        auto key     = "jpb" + tag + "_merged_" + hash;
        pngs[key]    = std::move(out);
        merged[hash] = key;
        return key;
    }

    void apply(Model& m) {
        // Mergeable plane: not rotated, horizontal (zero thickness in y), only up/down faces, not animated
        std::map<std::pair<float, int>, std::vector<size_t>> groups; // (height, tint) -> element indices
        for (size_t i = 0; i < m.elements.size(); ++i) {
            auto const& el = m.elements[i];
            if (el.rotated || !std::isfinite(el.from[1]) || el.to[1] != el.from[1]) continue;
            bool ok   = !el.faces.empty();
            int  tint = INT_MIN;
            for (auto& [fname, f] : el.faces) {
                if ((fname != "up" && fname != "down") || !image(f.tex)) ok = false;
                if (tint == INT_MIN) tint = f.tint;
                else if (tint != f.tint) ok = false;
            }
            if (!ok) continue;
            groups[{el.from[1], tint}].push_back(i);
        }
        // Even at the same height, planes that do not overlap are not merged (the transparent gap would be drawn). Split into groups connected by overlap
        std::vector<std::pair<std::pair<float, int>, std::vector<size_t>>> comps;
        for (auto& [key, all] : groups) {
            std::vector<bool> seen(all.size(), false);
            for (size_t s0 = 0; s0 < all.size(); ++s0) {
                if (seen[s0]) continue;
                std::vector<size_t> comp{all[s0]}, stack{s0};
                seen[s0] = true;
                while (!stack.empty()) {
                    auto a = stack.back();
                    stack.pop_back();
                    for (size_t b = 0; b < all.size(); ++b) {
                        if (seen[b]) continue;
                        auto const& ea = m.elements[all[a]];
                        auto const& eb = m.elements[all[b]];
                        bool overlap   = ea.from[0] < eb.to[0] && eb.from[0] < ea.to[0] && ea.from[2] < eb.to[2] && eb.from[2] < ea.to[2];
                        if (!overlap) continue;
                        seen[b] = true;
                        stack.push_back(b);
                        comp.push_back(all[b]);
                    }
                }
                std::sort(comp.begin(), comp.end()); // Java draw order
                comps.emplace_back(key, std::move(comp));
            }
        }
        std::vector<bool> drop(m.elements.size(), false);
        for (auto& [key, idx] : comps) {
            if (idx.size() < 2) continue;
            // The canvas only covers one block. Merging an overhang would
            // replace the pixels outside that area with the atlas border.
            std::map<std::string, std::string> cullByFace;
            bool canMerge = true;
            Face const* shading = nullptr; // merged faces must agree on shading
            for (auto i : idx) {
                auto const& el = m.elements[i];
                for (int a : {0, 2})
                    if (el.from[a] < 0 || el.from[a] >= el.to[a] || el.to[a] > 16) canMerge = false;
                for (auto const& [name, face] : el.faces) {
                    auto [entry, inserted] = cullByFace.try_emplace(name, face.cull);
                    if (!inserted && entry->second != face.cull) canMerge = false;
                    if (!shading) shading = &face;
                    else if (face.noShade != shading->noShade) canMerge = false;
                }
            }
            if (!canMerge) continue;
            int R = 16;
            for (auto i : idx)
                for (auto& [_, f] : m.elements[i].faces) R = std::max(R, image(f.tex)->w);
            std::vector<unsigned char> up((size_t)R * R * 4, 0), down((size_t)R * R * 4, 0);
            bool                       hasUp = false, hasDown = false;
            El                         out   = m.elements[idx.front()];
            for (auto i : idx) {
                auto const& el = m.elements[i];
                for (int a : {0, 2}) {
                    out.from[a] = std::min(out.from[a], el.from[a]);
                    out.to[a]   = std::max(out.to[a], el.to[a]);
                }
                if (auto it = el.faces.find("up"); it != el.faces.end()) paint(up, R, el, it->second, false, *image(it->second.tex)), hasUp = true;
                if (auto it = el.faces.find("down"); it != el.faces.end()) paint(down, R, el, it->second, true, *image(it->second.tex)), hasDown = true;
            }
            int  tint = key.second;
            auto make = [&](std::vector<unsigned char> const& canvas, bool isDown) {
                Face f;
                f.tex  = store(canvas, R);
                f.tint = tint;
                f.cull = cullByFace.at(isDown ? "down" : "up");
                f.noShade = shading && shading->noShade;
                if (isDown) f.uv[0] = out.from[0], f.uv[1] = 16 - out.to[2], f.uv[2] = out.to[0], f.uv[3] = 16 - out.from[2];
                else f.uv[0] = out.from[0], f.uv[1] = out.from[2], f.uv[2] = out.to[0], f.uv[3] = out.to[2];
                for (size_t p = 3; p < canvas.size(); p += 4) {
                    if (canvas[p] == 0) f.cutout = true;
                    else if (canvas[p] < 255) f.blend = true;
                }
                return f;
            };
            // Faces that became fully transparent are not drawn (overpaint planes etc.)
            auto empty = [](std::vector<unsigned char> const& c) {
                for (size_t p = 3; p < c.size(); p += 4)
                    if (c[p]) return false;
                return true;
            };
            out.faces.clear();
            if (hasUp && !empty(up)) out.faces["up"] = make(up, false);
            if (hasDown && !empty(down)) out.faces["down"] = make(down, true);
            if (out.faces.empty()) drop[idx.front()] = true;
            m.elements[idx.front()] = std::move(out);
            for (size_t k = 1; k < idx.size(); ++k) drop[idx[k]] = true;
        }
        std::vector<El> kept;
        for (size_t i = 0; i < m.elements.size(); ++i)
            if (!drop[i]) kept.push_back(std::move(m.elements[i]));
        m.elements = std::move(kept);
    }
};

} // namespace

namespace {
std::string contentStamp(fs::path const& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "unreadable";
    std::array<char, 65536> buffer;
    std::string chunks;
    do {
        in.read(buffer.data(), buffer.size());
        if (auto count = in.gcount(); count > 0) chunks += sha1Hex({buffer.data(), size_t(count)});
    } while (in);
    if (!in.eof() || in.bad()) return "unreadable";
    return sha1Hex(chunks);
}
}

std::string fileStamp(fs::path const& p) {
    std::error_code ec;
    if (fs::is_directory(p, ec)) {
        // The newest timestamp and a count alone would miss an update to another file.
        // Some implementations have a negative file_clock, so 0 is not used as the initial time.
        std::vector<std::string> entries;
        for (auto& e : fs::recursive_directory_iterator(p, ec)) {
            if (!e.is_regular_file()) continue;
            auto rel = e.path().lexically_relative(p).generic_u8string();
            auto size = e.file_size(ec);
            auto time = e.last_write_time(ec).time_since_epoch().count();
            entries.push_back(std::to_string(rel.size()) + ":" + std::string(rel.begin(), rel.end()) + "|"
                + std::to_string(size) + "|" + std::to_string(time) + "|" + contentStamp(e.path()));
        }
        std::sort(entries.begin(), entries.end());
        std::string manifest;
        for (auto const& entry : entries) manifest += entry + "\n";
        return sha1Hex(manifest);
    }
    auto size = fs::file_size(p, ec);
    auto time = fs::last_write_time(p, ec).time_since_epoch().count();
    return std::to_string(size) + "/" + std::to_string(time) + "/" + contentStamp(p);
}

std::string textureMapInputStamp(fs::path const& java, fs::path const& bedrock) {
    std::vector<std::string> entries;
    auto add = [&](fs::path const& file) {
        auto name = file.lexically_relative(bedrock).generic_u8string();
        entries.push_back(std::to_string(name.size()) + ":" + std::string(name.begin(), name.end()) + "|" + fileStamp(file));
    };
    std::error_code ec;
    for (auto const& entry : fs::directory_iterator(bedrock, ec)) {
        if (!pathUtf8(entry.path().filename()).starts_with("vanilla") || !entry.is_directory(ec)) continue;
        auto record = [&](char const* directory, auto const& matches) {
            for (auto const& file : fs::recursive_directory_iterator(entry.path() / directory, ec)) {
                if (file.is_regular_file(ec) && matches(file.path())) add(file.path());
            }
        };
        record("textures", [](fs::path const& path) {
            return path.extension() == ".png" || path.extension() == ".tga" || path.filename() == "terrain_texture.json";
        });
        auto archives = entry.path() / "__brarchive";
        record("__brarchive", [&](fs::path const& path) {
            return path.extension() == ".brarchive" && pathUtf8(path.lexically_relative(archives)).starts_with("textures");
        });
    }
    std::sort(entries.begin(), entries.end());
    std::string manifest = "texture-map-v4|" + fileStamp(java);
    for (auto const& entry : entries) manifest += "\n" + entry;
    return sha1Hex(manifest);
}

// ------------------------------------------------------------------ connected textures (OptiFine CTM)

namespace {
struct CtmSource {
    std::string              file; // properties path
    ctm::Rule                rule;
    std::vector<std::string> images; // tile image paths in the pack; empty keeps the face texture
    std::vector<std::string> generated; // PNG data for tiles built here (ctm_compact)
    std::set<std::string>    blocks;  // Java block names without namespace
    std::set<std::string>    tiles;   // Java texture ids
    bool                     connectTile = true;
    int                      weight = 0;
};

std::string trimText(std::string s) {
    auto ws = [](unsigned char c) { return std::isspace(c) != 0; };
    while (!s.empty() && ws(s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && ws(s[i])) ++i;
    return s.substr(i);
}

std::vector<std::string> splitWords(std::string const& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    for (std::string w; in >> w;) out.push_back(w);
    return out;
}

std::map<std::string, std::string> readProperties(std::string const& text) {
    std::map<std::string, std::string> out;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        line = trimText(line);
        if (line.empty() || line[0] == '#' || line[0] == '!') continue;
        auto eq = line.find_first_of("=:");
        if (eq == std::string::npos) continue;
        auto key = trimText(line.substr(0, eq)), value = trimText(line.substr(eq + 1));
        std::string unescaped;
        for (size_t i = 0; i < value.size(); ++i) {
            if (value[i] == '\\' && i + 1 < value.size()) ++i;
            unescaped += value[i];
        }
        out[key] = unescaped;
    }
    return out;
}

// Tile name -> image path in the pack (empty for <default>/<skip>)
std::vector<std::string> ctmTilePaths(std::string const& list, std::string const& dir) {
    std::vector<std::string> out;
    for (auto const& token : splitWords(list)) {
        if (token == "<skip>" || token == "<default>") {
            out.emplace_back();
            continue;
        }
        if (auto dash = token.find('-'); dash != std::string::npos && dash > 0
            && std::all_of(token.begin(), token.end(), [](char c) { return std::isdigit((unsigned char)c) || c == '-'; })) {
            int from = std::atoi(token.c_str()), to = std::atoi(token.c_str() + dash + 1);
            for (int i = from; i <= to && i - from < 256; ++i) out.push_back(dir + std::to_string(i) + ".png");
            continue;
        }
        auto name = token;
        if (name.ends_with(".png")) name.resize(name.size() - 4);
        if (name.starts_with("~/")) out.push_back("assets/minecraft/optifine/" + name.substr(2) + ".png");
        else if (auto colon = name.find(':'); colon != std::string::npos)
            out.push_back("assets/" + name.substr(0, colon) + "/" + name.substr(colon + 1) + ".png");
        else if (name.find('/') != std::string::npos) out.push_back("assets/minecraft/" + name + ".png");
        else out.push_back(dir + name + ".png");
    }
    return out;
}

// Builds the 47 tiles from a 5-tile compact set (quadrants of the compact tiles)
std::vector<std::string> expandCompact(std::vector<std::optional<std::string>> const& pngs) {
    struct Image {
        int w = 0, h = 0;
        std::vector<unsigned char> px;
    };
    std::vector<Image> images;
    for (auto const& png : pngs) {
        if (!png) return {};
        Image img;
        int   ch = 0;
        auto* data = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png->data()), (int)png->size(), &img.w, &img.h, &ch, 4);
        if (!data) return {};
        img.h = std::min(img.h, img.w); // first frame of an animated tile
        img.px.assign(data, data + size_t(img.w) * img.h * 4);
        stbi_image_free(data);
        images.push_back(std::move(img));
    }
    int w = images[0].w, h = images[0].h;
    for (auto const& img : images)
        if (img.w != w || img.h != h) return {};
    auto reps = ctm::representativeConnections();
    std::vector<std::string> out;
    for (int tile = 0; tile < 47; ++tile) {
        std::vector<unsigned char> px(size_t(w) * h * 4);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                bool left = x < w / 2, top = y < h / 2;
                int  quadrant = left ? (top ? 0 : 1) : (top ? 3 : 2);
                auto const& src = images[ctm::compactQuadrantTile(quadrant, reps[tile])];
                std::memcpy(&px[(size_t(y) * w + x) * 4], &src.px[(size_t(y) * w + x) * 4], 4);
            }
        std::string result;
        stbi_write_png_to_func(
            [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
            &result, w, h, 4, px.data(), w * 4
        );
        out.push_back(std::move(result));
    }
    return out;
}

std::vector<CtmSource> readCtmRules(Layered& src, std::vector<std::string>& notes) {
    std::vector<CtmSource> rules;
    std::vector<std::string> files;
    for (auto const* root : {"assets/minecraft/optifine/ctm/", "assets/minecraft/mcpatcher/ctm/"})
        for (auto& p : src.list(root))
            if (p.ends_with(".properties")) files.push_back(p);
    for (auto const& file : files) {
        auto text = src.read(file);
        if (!text) continue;
        auto props = readProperties(*text);
        CtmSource rule;
        rule.file = file;
        auto dir  = file.substr(0, file.rfind('/') + 1);
        auto base = file.substr(dir.size());
        base.resize(base.size() - std::string(".properties").size());
        auto get = [&](char const* key) {
            auto it = props.find(key);
            return it == props.end() ? std::string{} : it->second;
        };
        auto method = get("method");
        if (method.empty()) method = "ctm";
        bool compact = false;
        if (method == "ctm" || method == "glass") rule.rule.method = ctm::Method::Ctm;
        else if (method == "ctm_compact") rule.rule.method = ctm::Method::Ctm, compact = true;
        else if (method == "horizontal" || method == "bookshelf") rule.rule.method = ctm::Method::Horizontal;
        else if (method == "vertical") rule.rule.method = ctm::Method::Vertical;
        else if (method == "horizontal+vertical" || method == "h+v") rule.rule.method = ctm::Method::HorizontalVertical;
        else if (method == "vertical+horizontal" || method == "v+h") rule.rule.method = ctm::Method::VerticalHorizontal;
        else if (method == "top" || method == "sandstone") rule.rule.method = ctm::Method::Top;
        else if (method == "random") rule.rule.method = ctm::Method::Random;
        else if (method == "repeat" || method == "pattern") rule.rule.method = ctm::Method::Repeat;
        else if (method == "fixed" || method == "static") rule.rule.method = ctm::Method::Fixed;
        else {
            notes.push_back("Connected textures: method " + method + " is not supported: " + file);
            continue;
        }
        for (auto const& name : splitWords(get("matchBlocks"))) {
            std::vector<std::string> parts;
            std::string part;
            std::istringstream in(name);
            while (std::getline(in, part, ':'))
                if (part.find('=') == std::string::npos) parts.push_back(part);
            if (parts.size() == 2 && parts[0] != "minecraft") continue;
            if (!parts.empty()) rule.blocks.insert(parts.back());
        }
        for (auto name : splitWords(get("matchTiles"))) {
            if (name.starts_with("minecraft:")) name = name.substr(10);
            if (name.find(':') != std::string::npos) {
                rule.tiles.insert(name);
                continue;
            }
            if (name.find('/') == std::string::npos) name = "block/" + name;
            if (name.starts_with("blocks/")) name = "block/" + name.substr(7);
            if (name.starts_with("textures/")) name = name.substr(9);
            rule.tiles.insert("minecraft:" + name);
        }
        if (rule.blocks.empty() && rule.tiles.empty()) {
            if (base.starts_with("block_")) rule.blocks.insert(base.substr(6));
            else rule.tiles.insert("minecraft:block/" + base);
        }
        rule.images = ctmTilePaths(get("tiles"), dir);
        if (auto faces = get("faces"); !faces.empty()) {
            rule.rule.faces = 0;
            for (auto const& f : splitWords(faces)) {
                if (f == "bottom" || f == "down") rule.rule.faces |= 1;
                else if (f == "top" || f == "up") rule.rule.faces |= 2;
                else if (f == "north") rule.rule.faces |= 4;
                else if (f == "south") rule.rule.faces |= 8;
                else if (f == "west") rule.rule.faces |= 16;
                else if (f == "east") rule.rule.faces |= 32;
                else if (f == "sides") rule.rule.faces |= 60;
                else if (f == "all") rule.rule.faces |= 63;
            }
        }
        auto connect = get("connect");
        rule.connectTile = connect.empty() ? !rule.tiles.empty() && rule.blocks.empty() : connect == "tile";
        rule.rule.innerSeams = get("innerSeams") == "true";
        rule.weight = std::atoi(get("weight").c_str());
        rule.rule.width = std::max(1, std::atoi(get("width").c_str()));
        rule.rule.height = std::max(1, std::atoi(get("height").c_str()));
        for (auto const& w : splitWords(get("weights"))) rule.rule.weights.push_back(std::atoi(w.c_str()));
        if (compact) {
            if (rule.images.size() < 5) {
                notes.push_back("Connected textures: ctm_compact needs 5 tiles: " + file);
                continue;
            }
            std::vector<std::optional<std::string>> pngs;
            for (int i = 0; i < 5; ++i) pngs.push_back(rule.images[i].empty() ? std::nullopt : src.read(rule.images[i]));
            rule.generated = expandCompact(pngs);
            if (rule.generated.size() != 47) {
                notes.push_back("Connected textures: cannot read the compact tiles: " + file);
                continue;
            }
            rule.images.assign(47, std::string{});
        }
        size_t need = rule.rule.method == ctm::Method::Ctm ? 47
                    : rule.rule.method == ctm::Method::Horizontal || rule.rule.method == ctm::Method::Vertical ? 4
                    : rule.rule.method == ctm::Method::HorizontalVertical || rule.rule.method == ctm::Method::VerticalHorizontal ? 7
                    : rule.rule.method == ctm::Method::Repeat ? size_t(rule.rule.width * rule.rule.height)
                    : 1;
        size_t have = compact ? 47 : rule.images.size();
        if (have < need) {
            notes.push_back("Connected textures: not enough tiles (" + std::to_string(have) + " of " + std::to_string(need) + "): " + file);
            continue;
        }
        rules.push_back(std::move(rule));
    }
    // Higher weight first, then by file name (OptiFine order)
    std::stable_sort(rules.begin(), rules.end(), [](auto const& a, auto const& b) { return a.weight > b.weight; });
    return rules;
}
} // namespace

// ------------------------------------------------------------------ item icon rules (1.21.4 definitions, OptiFine CIT)

namespace {
struct ItemCase {
    std::vector<items::Pred> when;
    std::vector<ItemLayer>   layers; // empty keeps the game's icon
    std::string              png;    // a CIT image (used instead of layers)
};

std::string stripMinecraft(std::string s) { return s.starts_with("minecraft:") ? s.substr(10) : s; }

void flattenItem(Converter& conv, ojson const& node, std::vector<items::Pred> const& preds, std::vector<ItemCase>& out, int depth = 0) {
    if (out.size() >= 256 || depth > 24) return;
    auto keep = [&] { out.push_back({preds, {}, {}}); };
    if (!node.is_object() || !node.contains("type") || !node["type"].is_string()) return keep();
    auto type = stripMinecraft(node["type"].get<std::string>());
    auto with = [&](items::Pred p) {
        auto next = preds;
        next.push_back(std::move(p));
        return next;
    };
    auto fallback = [&](char const* key) {
        if (node.contains(key)) flattenItem(conv, node[key], preds, out, depth + 1);
        else keep();
    };
    if (type == "model" || type == "composite" || type == "empty") {
        std::vector<ItemLayer> layers;
        bool fromPack = false;
        if (!conv.collectItemLayers(node, layers, fromPack) || layers.empty()) return keep();
        out.push_back({preds, std::move(layers), {}});
        return;
    }
    auto property = node.contains("property") && node["property"].is_string() ? stripMinecraft(node["property"].get<std::string>()) : "";
    if (type == "condition") {
        std::optional<items::Kind> kind;
        if (property == "damaged") kind = items::Kind::Damaged;
        else if (property == "broken") kind = items::Kind::Broken;
        else if (property == "has_component" && node.contains("component") && node["component"].is_string()) {
            auto component = stripMinecraft(node["component"].get<std::string>());
            if (component == "enchantments") kind = items::Kind::Enchanted;
            else if (component == "custom_name") kind = items::Kind::Named;
        }
        if (!kind) return fallback("on_false");
        items::Pred yes{.kind = *kind}, no{.kind = *kind, .negate = true};
        if (node.contains("on_true")) flattenItem(conv, node["on_true"], with(yes), out, depth + 1);
        if (node.contains("on_false")) flattenItem(conv, node["on_false"], with(no), out, depth + 1);
        return;
    }
    if (type == "select") {
        auto cases = node.find("cases");
        bool name = property == "component" && node.contains("component") && node["component"].is_string()
                 && stripMinecraft(node["component"].get<std::string>()) == "custom_name";
        bool context = property == "display_context";
        if ((name || context) && cases != node.end() && cases->is_array()) {
            for (auto const& c : *cases) {
                if (!c.is_object() || !c.contains("model")) continue;
                std::vector<ojson> whens;
                if (c.contains("when") && c["when"].is_array()) whens.assign(c["when"].begin(), c["when"].end());
                else if (c.contains("when")) whens.push_back(c["when"]);
                if (name) {
                    for (auto const& w : whens) {
                        std::string text = w.is_string() ? w.get<std::string>()
                                         : w.is_object() && w.contains("text") && w["text"].is_string() ? w["text"].get<std::string>() : "";
                        if (!text.empty()) flattenItem(conv, c["model"], with({.kind = items::Kind::Name, .text = text}), out, depth + 1);
                    }
                } else {
                    bool gui = false, hand = false;
                    for (auto const& w : whens) {
                        if (!w.is_string()) continue;
                        auto v = w.get<std::string>();
                        gui |= v == "gui";
                        hand |= v.starts_with("firstperson") || v.starts_with("thirdperson");
                    }
                    if (gui) flattenItem(conv, c["model"], with({.kind = items::Kind::Gui}), out, depth + 1);
                    else if (hand) flattenItem(conv, c["model"], with({.kind = items::Kind::Gui, .negate = true}), out, depth + 1);
                }
            }
        }
        return fallback("fallback");
    }
    if (type == "range_dispatch") {
        bool normalize = node.value("normalize", true);
        std::optional<items::Kind> kind;
        if (property == "damage") kind = normalize ? items::Kind::DamageFraction : items::Kind::Damage;
        else if (property == "count") kind = normalize ? items::Kind::CountFraction : items::Kind::Count;
        auto entries = node.find("entries");
        if (kind && entries != node.end() && entries->is_array()) {
            double scale = node.value("scale", 1.0);
            std::vector<std::pair<double, ojson const*>> sorted;
            for (auto const& e : *entries)
                if (e.is_object() && e.contains("threshold") && e["threshold"].is_number() && e.contains("model"))
                    sorted.emplace_back(e["threshold"].get<double>(), &e["model"]);
            std::stable_sort(sorted.begin(), sorted.end(), [](auto const& a, auto const& b) { return a.first > b.first; });
            for (auto const& [threshold, model] : sorted) {
                if (scale == 0) continue;
                double lo = threshold / scale, hi = std::numeric_limits<double>::infinity();
                if (scale < 0) std::swap(lo, hi), lo = -std::numeric_limits<double>::infinity(), hi = threshold / scale;
                flattenItem(conv, *model, with({.kind = *kind, .ranges = {{lo, hi}}}), out, depth + 1);
            }
        }
        return fallback("fallback");
    }
    keep(); // special, bundle/selected_item and other runtime-only types
}

// "1-5 7 10-" style ranges; percentages become fractions
std::vector<std::pair<double, double>> parseRanges(std::string const& text, bool& percent) {
    std::vector<std::pair<double, double>> out;
    percent = text.find('%') != std::string::npos;
    for (auto token : splitWords(text)) {
        std::erase(token, '%');
        double scale = percent ? 0.01 : 1.0;
        auto dash = token.find('-', 1);
        try {
            if (dash == std::string::npos) {
                double v = std::stod(token) * scale;
                out.emplace_back(v, v);
            } else {
                auto a = token.substr(0, dash), b = token.substr(dash + 1);
                out.emplace_back(a.empty() ? -std::numeric_limits<double>::infinity() : std::stod(a) * scale,
                                 b.empty() ? std::numeric_limits<double>::infinity() : std::stod(b) * scale);
            }
        } catch (std::exception const&) {
        }
    }
    return out;
}

struct CitRule {
    std::vector<std::string> items;
    ItemCase                 itemCase;
    int                      weight = 0;
};

std::vector<CitRule> readCitRules(Layered& src, std::vector<std::string>& notes) {
    std::vector<CitRule> rules;
    for (auto const* root : {"assets/minecraft/optifine/cit/", "assets/minecraft/mcpatcher/cit/"}) {
        for (auto const& file : src.list(root)) {
            if (!file.ends_with(".properties")) continue;
            auto text = src.read(file);
            if (!text) continue;
            auto props = readProperties(*text);
            auto get   = [&](char const* key) {
                auto it = props.find(key);
                return it == props.end() ? std::string{} : it->second;
            };
            auto type = get("type");
            if (!type.empty() && type != "item") {
                notes.push_back("Item textures: CIT type " + type + " is not supported: " + file);
                continue;
            }
            auto dir  = file.substr(0, file.rfind('/') + 1);
            auto base = file.substr(dir.size(), file.size() - dir.size() - std::string(".properties").size());
            CitRule rule;
            auto itemList = get("items");
            if (itemList.empty()) itemList = get("matchItems");
            for (auto const& item : splitWords(itemList))
                if (!std::isdigit((unsigned char)item[0])) rule.items.push_back("minecraft:" + stripMinecraft(item));
            if (rule.items.empty()) continue;
            if (!get("model").empty()) notes.push_back("Item textures: CIT models are drawn as their texture only: " + file);
            auto texture = get("texture");
            if (texture.empty()) texture = get("tile");
            if (texture.empty()) texture = base;
            auto paths = ctmTilePaths(texture, dir);
            auto png   = paths.empty() || paths[0].empty() ? std::nullopt : src.read(paths[0]);
            if (!png) {
                notes.push_back("Item textures: CIT texture not found: " + file);
                continue;
            }
            rule.itemCase.png = std::move(*png);
            bool percent = false;
            if (auto damage = get("damage"); !damage.empty()) {
                auto ranges = parseRanges(damage, percent);
                rule.itemCase.when.push_back({.kind = percent ? items::Kind::DamageFraction : items::Kind::Damage, .ranges = ranges});
            }
            if (auto count = get("stackSize"); !count.empty())
                rule.itemCase.when.push_back({.kind = items::Kind::Count, .ranges = parseRanges(count, percent)});
            auto ids = get("enchantmentIDs"), levels = get("enchantmentLevels");
            if (!ids.empty() || !levels.empty()) {
                items::Pred p{.kind = items::Kind::Enchant};
                for (auto const& id : splitWords(ids)) {
                    int bedrock = std::isdigit((unsigned char)id[0]) ? -1 : items::bedrockEnchantment(id);
                    if (bedrock >= 0) p.ids.push_back(bedrock);
                }
                if (!ids.empty() && p.ids.empty()) continue; // only unknown enchantments
                if (!levels.empty()) p.ranges = parseRanges(levels, percent);
                rule.itemCase.when.push_back(std::move(p));
            }
            if (auto name = get("nbt.display.Name"); !name.empty()) {
                items::Pred p{.kind = items::Kind::Name};
                auto take = [&](char const* prefix) {
                    if (!name.starts_with(prefix)) return false;
                    name = name.substr(std::strlen(prefix));
                    return true;
                };
                if (take("ipattern:")) p.regex = p.icase = true, p.text = items::globToRegex(name);
                else if (take("pattern:")) p.regex = true, p.text = items::globToRegex(name);
                else if (take("iregex:")) p.regex = p.icase = true, p.text = name;
                else if (take("regex:")) p.regex = true, p.text = name;
                else p.text = name;
                rule.itemCase.when.push_back(std::move(p));
            }
            rule.weight = std::atoi(get("weight").c_str());
            rules.push_back(std::move(rule));
        }
    }
    std::stable_sort(rules.begin(), rules.end(), [](auto const& a, auto const& b) { return a.weight > b.weight; });
    return rules;
}
} // namespace

// ------------------------------------------------------------------ 3D held items (Bedrock attachables)

namespace {
// Java display transform for one context
struct Display {
    std::array<double, 3> rotation{0, 0, 0}, translation{0, 0, 0}, scale{1, 1, 1};
};

std::optional<Display> readDisplay(Converter& conv, std::string const& rid, char const* context) {
    std::string cur = rid;
    std::unordered_set<std::string> seen;
    while (!cur.empty() && seen.insert(cur).second) {
        auto m = conv.rawModel(cur);
        if (!m || !m->is_object()) break;
        if (m->contains("display") && (*m)["display"].is_object() && (*m)["display"].contains(context)) {
            auto const& d = (*m)["display"][context];
            Display out;
            auto read = [&](char const* key, std::array<double, 3>& v) {
                if (d.contains(key) && d[key].is_array() && d[key].size() == 3)
                    for (int i = 0; i < 3; ++i)
                        if (d[key][i].is_number()) v[i] = d[key][i].get<double>();
            };
            read("rotation", out.rotation);
            read("translation", out.translation);
            read("scale", out.scale);
            return out;
        }
        cur = m->contains("parent") && (*m)["parent"].is_string() ? (*m)["parent"].get<std::string>() : "";
    }
    return std::nullopt;
}

// Writes an attachable that draws the item's Java model in hand. Returns false when the model has no elements.
bool writeAttachable(Converter& conv, ConvertOptions const& opt, std::string const& item, std::string const& rid) {
    auto const& model = conv.resolveModel(rid);
    if (!model || !model->elements.is_array() || model->elements.empty()) return false;
    // Texture strip: every texture the faces use, scaled to one square size
    std::vector<std::string> order;
    std::map<std::string, int> slot;
    for (auto const& e : model->elements)
        if (e.contains("faces") && e["faces"].is_object())
            for (auto const& [_, f] : e["faces"].items())
                if (f.is_object() && f.contains("texture") && f["texture"].is_string())
                    if (auto t = Converter::resolveTex(f["texture"].get<std::string>(), model->textures)) {
                        auto [ns, path] = splitId(*t);
                        auto id = ns + ":" + path;
                        if (slot.try_emplace(id, (int)order.size()).second) order.push_back(id);
                    }
    if (order.empty() || order.size() > 16) return false;
    struct Image {
        int w = 0, h = 0;
        std::vector<unsigned char> px;
    };
    std::vector<Image> images;
    int side = 16;
    for (auto const& id : order) {
        auto [ns, path] = splitId(id);
        auto png = conv.src.read("assets/" + ns + "/textures/" + path + ".png");
        Image img;
        int ch = 0;
        auto* data = png ? stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png->data()), (int)png->size(), &img.w, &img.h, &ch, 4) : nullptr;
        if (!data) {
            img.w = img.h = 1;
            img.px = {255, 0, 255, 255};
        } else {
            img.h = std::min(img.h, img.w); // first frame
            img.px.assign(data, data + size_t(img.w) * img.h * 4);
            stbi_image_free(data);
        }
        side = std::clamp(std::max(side, img.w), 16, 512);
        images.push_back(std::move(img));
    }
    int width = side * (int)images.size(), height = side;
    std::vector<unsigned char> strip(size_t(width) * height * 4);
    for (size_t i = 0; i < images.size(); ++i)
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x) {
                auto const& img = images[i];
                std::memcpy(&strip[(size_t(y) * width + i * side + x) * 4], &img.px[(size_t(y * img.h / side) * img.w + x * img.w / side) * 4], 4);
            }
    std::string png;
    stbi_write_png_to_func(
        [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
        &png, width, height, 4, strip.data(), width * 4
    );
    auto [_, name] = splitId(item);
    auto safe = "jpb" + opt.keyTag + "_" + name;
    auto texRel = "textures/jpb/" + opt.keyTag + "/attachables/" + name;
    writeFile(opt.outPack / fs::u8path(texRel + ".png"), png);

    // Java x runs the other way in Bedrock geometry, so east and west trade places
    static std::map<std::string, std::string> const faceName{
        {"north", "north"}, {"south", "south"}, {"east", "west"}, {"west", "east"}, {"up", "up"}, {"down", "down"}};
    double s = side / 16.0;
    ojson cubes = ojson::array();
    for (auto const& e : model->elements) {
        if (!e.contains("from") || !e.contains("to")) continue;
        std::array<double, 3> from{}, to{};
        for (int i = 0; i < 3; ++i) {
            from[i] = e["from"][i].get<double>();
            to[i]   = e["to"][i].get<double>();
        }
        ojson cube;
        cube["origin"] = {8 - to[0], from[1], from[2] - 8};
        cube["size"]   = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
        if (e.contains("rotation") && e["rotation"].is_object()) {
            auto const& r = e["rotation"];
            double angle  = r.value("angle", 0.0);
            auto axis     = r.value("axis", std::string("y"));
            std::array<double, 3> origin{8, 8, 8};
            if (r.contains("origin") && r["origin"].is_array() && r["origin"].size() == 3)
                for (int i = 0; i < 3; ++i) origin[i] = r["origin"][i].get<double>();
            cube["pivot"]    = {8 - origin[0], origin[1], origin[2] - 8};
            cube["rotation"] = {axis == "x" ? -angle : 0.0, axis == "y" ? -angle : 0.0, axis == "z" ? angle : 0.0};
        }
        ojson faces = ojson::object();
        if (e.contains("faces") && e["faces"].is_object())
            for (auto const& [fname, f] : e["faces"].items()) {
                if (!f.is_object() || !faceName.contains(fname) || !f.contains("texture") || !f["texture"].is_string()) continue;
                auto t = Converter::resolveTex(f["texture"].get<std::string>(), model->textures);
                if (!t) continue;
                auto [ns, path] = splitId(*t);
                int index = slot[ns + ":" + path];
                std::array<float, 4> uv;
                if (f.contains("uv") && f["uv"].is_array() && f["uv"].size() == 4) {
                    for (int i = 0; i < 4; ++i) uv[i] = f["uv"][i].get<float>();
                } else {
                    float ff[3]{(float)from[0], (float)from[1], (float)from[2]}, tt[3]{(float)to[0], (float)to[1], (float)to[2]};
                    uv = autoUv(fname, ff, tt);
                }
                faces[faceName.at(fname)] = {
                    {"uv",      {index * side + uv[0] * s, uv[1] * s}},
                    {"uv_size", {(uv[2] - uv[0]) * s, (uv[3] - uv[1]) * s}}
                };
            }
        cube["uv"] = std::move(faces);
        cubes.push_back(std::move(cube));
    }
    ojson geometry;
    geometry["format_version"] = "1.16.0";
    geometry["minecraft:geometry"] = ojson::array({{
        {"description", {{"identifier", "geometry." + safe}, {"texture_width", width}, {"texture_height", height}}},
        {"bones", ojson::array({
            {{"name", "jpb_root"}, {"pivot", {0, 0, 0}}, {"binding", "q.item_slot_to_bone_name(c.item_slot)"}},
            {{"name", "jpb_display"}, {"parent", "jpb_root"}, {"pivot", {0, 8, 0}}},
            {{"name", "jpb_model"}, {"parent", "jpb_display"}, {"pivot", {0, 8, 0}}, {"cubes", std::move(cubes)}}
        })}
    }});
    writeFile(opt.outPack / "models" / "entity" / fs::u8path(safe + ".geo.json"), geometry.dump(1));

    // Java display transforms on the display bone; Bedrock's hand bones need a fixed turn first
    auto animation = [&](char const* context, std::array<double, 3> baseRotation, std::array<double, 3> basePosition) {
        auto d = readDisplay(conv, rid, context).value_or(Display{});
        ojson bones;
        bones["jpb_root"] = {{"rotation", baseRotation}, {"position", basePosition}};
        bones["jpb_display"] = {
            {"rotation", {-d.rotation[0], -d.rotation[1], d.rotation[2]}},
            {"position", {-d.translation[0], d.translation[1], d.translation[2]}},
            {"scale",    d.scale}
        };
        return ojson{{"loop", true}, {"bones", std::move(bones)}};
    };
    ojson animations;
    animations["format_version"] = "1.8.0";
    animations["animations"] = {
        {"animation." + safe + ".first_person", animation("firstperson_righthand", {90, 60, -40}, {4, 3, 4})},
        {"animation." + safe + ".third_person", animation("thirdperson_righthand", {90, 0, 0}, {0, 13, -3})}
    };
    writeFile(opt.outPack / "animations" / fs::u8path(safe + ".animation.json"), animations.dump(1));

    ojson attachable;
    attachable["format_version"] = "1.10.0";
    attachable["minecraft:attachable"]["description"] = {
        {"identifier", item},
        {"materials", {{"default", "entity_alphatest"}, {"enchanted", "entity_alphatest_glint"}}},
        {"textures", {{"default", texRel}, {"enchanted", "textures/misc/enchanted_item_glint"}}},
        {"geometry", {{"default", "geometry." + safe}}},
        {"animations", {{"first_person", "animation." + safe + ".first_person"}, {"third_person", "animation." + safe + ".third_person"}}},
        {"scripts", {{"animate", ojson::array({{{"first_person", "c.is_first_person"}}, {{"third_person", "!c.is_first_person"}}})}}},
        {"render_controllers", ojson::array({"controller.render.item_default"})}
    };
    writeFile(opt.outPack / "attachables" / fs::u8path(safe + ".json"), attachable.dump(1));
    return true;
}
} // namespace

// ------------------------------------------------------------------ labPBR -> Bedrock texture sets

namespace {
// Java texture "ns:path" with labPBR companions (path_n.png, path_s.png) -> Bedrock normal and MER images and a
// texture_set.json next to the colour image at `out` (path without extension). Returns false when there are none.
bool writeLabPbr(Layered& src, std::string const& full, fs::path const& out) {
    auto [ns, path] = splitId(full);
    auto base = "assets/" + ns + "/textures/" + path;
    auto normal = src.read(base + "_n.png"), specular = src.read(base + "_s.png");
    if (!normal && !specular) return false;
    auto load = [](std::string const& png, int& w, int& h) {
        int ch = 0;
        auto* px = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(png.data()), (int)png.size(), &w, &h, &ch, 4);
        std::vector<unsigned char> v;
        if (px) {
            h = std::min(h, w); // first frame
            v.assign(px, px + size_t(w) * h * 4);
            stbi_image_free(px);
        }
        return v;
    };
    auto save = [](fs::path const& file, std::vector<unsigned char> const& px, int w, int h) {
        std::string png;
        stbi_write_png_to_func(
            [](void* ctx, void* data, int size) { static_cast<std::string*>(ctx)->append(static_cast<char*>(data), size); },
            &png, w, h, 4, px.data(), w * 4
        );
        return writeFile(file, png);
    };
    auto stem = pathUtf8(out.filename());
    ojson set;
    set["color"] = stem;
    if (normal) {
        int w = 0, h = 0;
        auto px = load(*normal, w, h);
        if (!px.empty()) {
            // labPBR keeps X and Y; Z is rebuilt. Blue (ambient occlusion) and alpha (height) are not used by Bedrock.
            for (size_t i = 0; i < px.size(); i += 4) {
                double x = px[i] / 127.5 - 1, y = px[i + 1] / 127.5 - 1;
                double z = std::sqrt(std::max(0.0, 1 - x * x - y * y));
                px[i + 2] = (unsigned char)std::lround((z + 1) * 127.5);
                px[i + 3] = 255;
            }
            if (save(fs::path(out).concat("_normal.png"), px, w, h)) set["normal"] = stem + "_normal";
        }
    }
    if (specular) {
        int w = 0, h = 0;
        auto px = load(*specular, w, h);
        if (!px.empty()) {
            // labPBR: R perceptual smoothness, G F0 (230+ metal), A emission (255 none). Bedrock MER: metal, emissive, roughness.
            for (size_t i = 0; i < px.size(); i += 4) {
                double smooth = px[i] / 255.0;
                int    f0 = px[i + 1], emission = px[i + 3];
                px[i]     = f0 >= 230 ? 255 : 0;
                px[i + 1] = emission == 255 ? 0 : (unsigned char)std::min(255, emission * 255 / 254);
                px[i + 2] = (unsigned char)std::lround(std::pow(1 - smooth, 2) * 255);
                px[i + 3] = 255;
            }
            if (save(fs::path(out).concat("_mer.png"), px, w, h)) set["metalness_emissive_roughness"] = stem + "_mer";
        }
    }
    if (set.size() == 1) return false;
    ojson file;
    file["format_version"] = "1.16.100";
    file["minecraft:texture_set"] = std::move(set);
    return writeFile(fs::path(out).concat(".texture_set.json"), file.dump(1));
}
} // namespace

ConvertResult convertPack(ConvertOptions const& opt) {
    ConvertResult r;
    Layered       src;
    if (!opt.vanillaJar.empty()) {
        src.base = openSource(opt.vanillaJar);
        if (!src.base) r.notes.push_back("Cannot open the Java client jar (continuing without vanilla models): " + pathUtf8(opt.vanillaJar));
    }
    auto javaFormat = resourceFormat(src.base.get());
    // Java 1.21.5 (resource format 55) introduced negation per term.
    bool perTermNegation = !javaFormat || javaFormat->first >= 55;
    auto inputs = opt.lowerPacks;
    inputs.push_back({opt.pack, opt.packOptions});
    for (auto const& input : inputs) {
        std::string packError;
        auto pack = openSource(input.path, &packError);
        if (!pack) {
            r.error = (packError.empty() ? "Cannot open the pack" : packError) + std::string(": ") + pathUtf8(input.path);
            return r;
        }
        auto filter = readResourceFilter(*pack, r.notes);
        auto format = javaFormat;
        if (!format) {
            auto text = pack->read("pack.mcmeta");
            if (auto metadata = text ? parseJson(*text) : std::nullopt) format = declaredPackFormat(*metadata);
        }
        applyOverlays(pack, format, r.notes);
        applyPackOptions(pack, input.options, r.notes);
        src.packs.push_back({std::move(pack), std::move(filter)});
    }
    auto stateText = readFile(opt.stateMap);
    auto table     = stateText ? parseJson(*stateText) : std::nullopt;
    if (!table || !table->is_object()) {
        r.error = "Cannot read the block state map: " + pathUtf8(opt.stateMap);
        return r;
    }

    Converter conv(src, opt.keyTag);
    // Connected textures force the blocks they match into conversion (Kiln draws them)
    std::vector<std::string> ctmNotes;
    auto ctmRules = readCtmRules(src, ctmNotes);
    for (auto& n : ctmNotes) conv.note(std::move(n));
    std::set<std::string> ctmTileKeys;
    for (auto const& rule : ctmRules)
        for (auto const& tile : rule.tiles) ctmTileKeys.insert(conv.texKey(tile));
    std::map<std::string, std::set<std::string>> blockTiles; // Java block -> CTM texture keys its models use
    std::set<std::string> ctmDrawn; // "minecraft:name": vanilla models kept for connected textures
    // List of block names (pack and vanilla)
    std::set<std::string> names;
    for (auto& p : src.list("assets/minecraft/blockstates/")) {
        if (!p.ends_with(".json")) continue;
        auto n = p.substr(std::string("assets/minecraft/blockstates/").size());
        n      = n.substr(0, n.size() - 5);
        if (n.find('/') == std::string::npos) names.insert(n);
    }
    std::map<std::string, std::vector<BlockDef>> blocks;
    for (auto& n : names) {
        conv.hit         = false;
        conv.stateInPack = false;
        std::vector<BlockDef> definitions;
        std::set<std::string> coveredSelectors;
        for (auto const& [text, fromPack] : src.blockstateStack("assets/minecraft/blockstates/" + n + ".json")) {
            conv.stateInPack |= fromPack;
            try {
                auto def = conv.blockstate(n, text, coveredSelectors);
                if (!def) continue;
                bool coversAll = def->multipart || std::ranges::any_of(def->variants, [](auto const& entry) {
                    return entry.first.empty();
                });
                for (auto const& [selector, _] : def->variants) coveredSelectors.insert(selector);
                def->fromPack = fromPack;
                definitions.push_back(std::move(*def));
                if (coversAll) break;
            } catch (ojson::exception const& ex) {
                conv.note("Cannot read the blockstate definition: minecraft:" + n + " (" + ex.what() + ")");
            }
        }
        if (definitions.empty()) {
            if (conv.stateInPack || conv.hit)
                conv.note("Cannot convert the model; showing the Bedrock version: minecraft:" + n);
            continue;
        }
        bool ctmForced = std::ranges::any_of(ctmRules, [&](auto const& rule) { return rule.blocks.contains(n); });
        if (!ctmTileKeys.empty()) {
            auto scan = [&](std::vector<Model> const& models) {
                for (auto const& model : models)
                    for (auto const& el : model.elements)
                        for (auto const& [_, face] : el.faces)
                            if (ctmTileKeys.contains(face.tex)) blockTiles[n].insert(face.tex);
            };
            for (auto const& def : definitions) {
                for (auto const& [_, models] : def.variants) scan(models);
                for (auto const& part : def.parts) scan(part.options);
            }
            ctmForced |= blockTiles.contains(n);
        }
        if (ctmForced) ctmDrawn.insert("minecraft:" + n);
        // Blocks left at vanilla are handled by Bedrock
        if (!(conv.stateInPack || conv.hit || ctmForced)) {
            ++r.skipped;
            continue;
        }
        blocks["minecraft:" + n] = std::move(definitions);
    }

    // Blocks renamed in Java (legacy pack names -> current names; the state map uses current names)
    static std::pair<char const*, char const*> const renamed[]{
        {"minecraft:grass",      "minecraft:short_grass"},
        {"minecraft:chain",      "minecraft:iron_chain" },
        {"minecraft:grass_path", "minecraft:dirt_path"  },
    };
    for (auto [from, to] : renamed)
        if (auto it = blocks.find(from); it != blocks.end() && !blocks.count(to)) blocks[to] = it->second;

    struct ModelPlan {
        std::vector<std::vector<Model> const*> groups;
        bool multipart;
        bool inherited;
    };
    std::vector<ModelPlan> modelPlans;
    std::map<std::pair<std::string, std::string>, size_t> index;
    std::map<std::string, ojson> bedrockSorted;
    // Java properties that Bedrock block states lack (the mod derives them from neighbors or block entities while drawing).
    // Appended to the state string as "jpb_property=value"
    static std::map<std::string, std::vector<std::pair<std::string, std::vector<std::string>>>> const virtualProps = [] {
        std::vector<std::string> notes, instruments{
                                            "harp", "basedrum", "snare", "hat", "bass", "flute", "bell", "guitar", "chime",
                                            "xylophone", "iron_xylophone", "cow_bell", "didgeridoo", "bit", "banjo", "pling",
                                            "trumpet", "trumpet_exposed", "trumpet_weathered", "trumpet_oxidized", "zombie",
                                            "skeleton", "creeper", "dragon", "wither_skeleton", "piglin", "custom_head"};
        for (int i = 0; i <= 24; ++i) notes.push_back(std::to_string(i));
        std::map<std::string, std::vector<std::pair<std::string, std::vector<std::string>>>> m;
        m["minecraft:piston"]        = {{"extended", {"false", "true"}}};
        m["minecraft:sticky_piston"] = {{"extended", {"false", "true"}}};
        m["minecraft:note_block"]    = {{"instrument", instruments}, {"note", notes}, {"powered", {"false", "true"}}};
        std::vector<std::string> powers;
        for (int i = 0; i <= 15; ++i) powers.push_back(std::to_string(i));
        m["minecraft:sculk_sensor"]            = {{"power", powers}};
        m["minecraft:calibrated_sculk_sensor"] = {{"power", powers}};
        m["minecraft:target"]                  = {{"power", powers}}; // Target block: build models for power 0..15 (previously only 0)
        return m;
    }();
    for (auto& [bkey, jv] : table->items()) {
        if (!jv.is_string()) continue;
        auto [jname, baseProps] = parseState(jv.get<std::string>());
        auto bit                = blocks.find(jname);
        if (bit == blocks.end()) continue;
        // Read these from the Bedrock state itself (older state tables got them wrong; kept as a safeguard)
        auto [bname, bprops] = parseState(bkey);
        if (jname == "minecraft:lever")
            if (auto it = bprops.find("open_bit"); it != bprops.end()) baseProps["powered"] = it->second == "1" ? "true" : "false";
        // A comparator is powered in Java while its output is on; Bedrock marks that with output_lit_bit
        if (jname == "minecraft:comparator") {
            auto lit = bprops.find("output_lit_bit");
            baseProps["powered"] = lit != bprops.end() ? (lit->second == "1" ? "true" : "false")
                                                       : (bname == "minecraft:powered_comparator" ? "true" : "false");
        }
        // Live sea pickles are the waterlogged ones (Bedrock dead_bit=0)
        if (jname == "minecraft:sea_pickle")
            if (auto it = bprops.find("dead_bit"); it != bprops.end()) baseProps["waterlogged"] = it->second == "0" ? "true" : "false";
        // combinations of (virtual state, Java properties)
        std::vector<std::pair<std::map<std::string, std::string>, std::map<std::string, std::string>>> combos{
            {{}, baseProps}
        };
        // Properties only some packs use; derived while drawing when the pack's blockstate file reads them
        auto mentions = [&](std::string const& prop) {
            for (auto const& def : bit->second) {
                for (auto const& [selector, _] : def.variants)
                    if (selector.find(prop + "=") != std::string::npos) return true;
                for (auto const& part : def.parts)
                    if (part.when.dump().find("\"" + prop + "\"") != std::string::npos) return true;
            }
            return false;
        };
        std::vector<std::pair<std::string, std::vector<std::string>>> extraProps;
        if (auto vp = virtualProps.find(jname); vp != virtualProps.end()) extraProps = vp->second;
        // Leaves: distance to the nearest log (Java shows decay with it; Bedrock does not store it)
        if (jname.ends_with("_leaves") && mentions("distance"))
            extraProps.push_back({"distance", {"1", "2", "3", "4", "5", "6", "7"}});
        // Jukebox: whether a disc is inside (a block entity value in Bedrock)
        if (jname == "minecraft:jukebox" && mentions("has_record")) extraProps.push_back({"has_record", {"false", "true"}});
        // Snow on top, a vine hanging from a block, a repeater locked from the side (all read from neighbours)
        if ((jname == "minecraft:grass_block" || jname == "minecraft:mycelium" || jname == "minecraft:podzol") && mentions("snowy"))
            extraProps.push_back({"snowy", {"false", "true"}});
        if (jname == "minecraft:vine" && mentions("up")) extraProps.push_back({"up", {"false", "true"}});
        if (jname == "minecraft:repeater" && mentions("locked")) extraProps.push_back({"locked", {"false", "true"}});
        if (!extraProps.empty()) {
            for (auto& [prop, values] : extraProps) {
                decltype(combos) next;
                for (auto& [extra, props] : combos)
                    for (auto& v : values) {
                        auto e = extra;
                        auto j = props;
                        e["jpb_" + prop] = v;
                        j[prop]          = v;
                        next.emplace_back(std::move(e), std::move(j));
                    }
                combos = std::move(next);
            }
        }
      for (auto& [extra, jprops] : combos) {
        BlockDef const* selected = nullptr;
        Variants::value_type const* variant = nullptr;
        size_t layer = 0;
        for (auto const& def : bit->second) {
            auto match = std::ranges::find_if(def.variants, [&](auto const& entry) {
                return std::ranges::all_of(parseProps(entry.first), [&](auto const& property) {
                    auto actual = jprops.find(property.first);
                    return actual != jprops.end() && actual->second == property.second;
                });
            });
            if (match != def.variants.end()) variant = &*match;
            if (variant || def.multipart) {
                selected = &def;
                break;
            }
            ++layer;
        }
        if (!selected) continue;

        std::string refKey;
        std::vector<std::vector<Model> const*> groups;
        bool multipart = variant == nullptr;
        if (variant) {
            if (variant->second.empty()) continue;
            refKey = "v:" + variant->first;
            groups.push_back(&variant->second);
        } else {
            bool missingPart = false;
            refKey = "mp:";
            for (size_t i = 0; i < selected->parts.size(); ++i) {
                auto const& part = selected->parts[i];
                if (!whenMatches(part.when, jprops, perTermNegation)) continue;
                if (part.options.empty()) {
                    missingPart = true;
                    break;
                }
                refKey += std::to_string(i) + ",";
                groups.push_back(&part.options);
            }
            if (missingPart || groups.empty()) continue;
        }
        if (layer != 0) refKey = std::to_string(layer) + ":" + refKey;
        auto ik  = std::make_pair(jname, refKey);
        auto ref = index.find(ik);
        if (ref == index.end()) {
            ref = index.emplace(std::move(ik), modelPlans.size()).first;
            // Vanilla fallbacks give way to Bedrock's own block, except where connected textures need Kiln to draw it
            bool inherited = !selected->fromPack && !ctmDrawn.contains(jname) && std::ranges::all_of(groups, [](auto const* group) {
                return std::ranges::none_of(*group, [](Model const& model) { return model.fromPack; });
            });
            modelPlans.push_back({std::move(groups), multipart, inherited});
        }
        auto stateProps = bprops;
        for (auto& [k, v] : extra) stateProps[k] = v;
        std::string skey;
        for (auto& [k, v] : stateProps) { // std::map keeps them sorted by name
            if (!skey.empty()) skey += ',';
            skey += k + "=" + v;
        }
        auto& slot = bedrockSorted[bname];
        if (slot.is_null()) slot = ojson::object();
        slot[skey] = ref->second;
        ++r.states;
      }
    }

    // Low-level rules (assets/kiln/state_textures.json): textures on a Bedrock block as a full cube, without models.
    // {"rules":[{"block":"minecraft:stone","states":{"stone_type":"granite"},"texture":"block/a",
    //            "faces":{"up":"block/top","down":"block/bottom","side":"block/side"},"tint":false}]}
    std::deque<std::vector<Model>> ruleModels;
    if (auto text = src.read("assets/kiln/state_textures.json")) {
        auto rules = parseJson(*text);
        if (!rules || !rules->is_object() || !rules->contains("rules") || !(*rules)["rules"].is_array()) {
            conv.note("Cannot read assets/kiln/state_textures.json");
        } else {
            for (auto const& rule : (*rules)["rules"]) {
                if (!rule.is_object() || !rule.contains("block") || !rule["block"].is_string()) continue;
                auto block = rule["block"].get<std::string>();
                if (block.find(':') == std::string::npos) block = "minecraft:" + block;
                auto textureFor = [&](std::string const& face) -> std::string {
                    if (rule.contains("faces") && rule["faces"].is_object()) {
                        auto const& faces = rule["faces"];
                        if (faces.contains(face) && faces[face].is_string()) return faces[face].get<std::string>();
                        bool side = face != "up" && face != "down";
                        if (side && faces.contains("side") && faces["side"].is_string()) return faces["side"].get<std::string>();
                        if (faces.contains("all") && faces["all"].is_string()) return faces["all"].get<std::string>();
                    }
                    return rule.value("texture", std::string{});
                };
                Model model;
                model.fromPack = true;
                El el;
                el.to[0] = el.to[1] = el.to[2] = 16;
                for (auto face : kFaces) {
                    auto id = textureFor(std::string(face));
                    if (id.empty()) continue;
                    auto [ns, path] = splitId(id);
                    Face f;
                    f.jtex = ns + ":" + path;
                    f.tex  = conv.texKey(f.jtex);
                    f.uv[2] = f.uv[3] = 16;
                    f.cull = std::string(face);
                    if (rule.value("tint", false)) f.tint = 0;
                    auto alpha = conv.alphaKinds(f.jtex, f.uv);
                    f.cutout = alpha.first;
                    f.blend  = alpha.second;
                    el.faces[std::string(face)] = std::move(f);
                }
                if (el.faces.empty()) continue;
                model.elements.push_back(std::move(el));
                auto& group = ruleModels.emplace_back();
                group.push_back(std::move(model));
                size_t plan = modelPlans.size();
                modelPlans.push_back({{&group}, false, false});
                size_t matched = 0;
                for (auto const& [bkey, _] : table->items()) {
                    auto [bname, bprops] = parseState(bkey);
                    if (bname != block) continue;
                    bool ok = true;
                    if (rule.contains("states") && rule["states"].is_object())
                        for (auto const& [k, v] : rule["states"].items()) {
                            auto it = bprops.find(k);
                            if (it == bprops.end() || it->second != propValue(v)) ok = false;
                        }
                    if (!ok) continue;
                    std::string skey;
                    for (auto& [k, v] : bprops) {
                        if (!skey.empty()) skey += ',';
                        skey += k + "=" + v;
                    }
                    auto& slot = bedrockSorted[bname];
                    if (slot.is_null()) slot = ojson::object();
                    slot[skey] = plan;
                    ++matched;
                }
                if (!matched) conv.note("state_textures.json: no Bedrock state matches the rule for " + block);
                r.states += matched;
            }
        }
    }

    // Keep only plans reachable from the final state map.
    std::vector<bool> referenced(modelPlans.size());
    for (auto const& [_, states] : bedrockSorted)
        for (auto const& ref : states) referenced[ref.get<size_t>()] = true;
    std::vector<size_t> remap(modelPlans.size());
    size_t next = 0;
    for (size_t i = 0; i < referenced.size(); ++i)
        if (referenced[i]) remap[i] = next++;
    for (auto& [_, states] : bedrockSorted)
        for (auto& ref : states) ref = remap[ref.get<size_t>()];

    std::set<std::string> used;
    for (size_t i = 0; i < modelPlans.size(); ++i) {
        if (!referenced[i]) continue;
        for (auto const* group : modelPlans[i].groups)
            for (auto const& model : *group)
                for (auto const& el : model.elements)
                    for (auto const& [_, face] : el.faces) used.insert(face.tex);
    }

    // Recreate the Bedrock resource pack (only folders this tool created are deleted)
    std::error_code ec;
    auto            marker = opt.outPack / "jpb_generated.txt";
    if (fs::exists(opt.outPack, ec)) {
        if (!fs::exists(marker, ec)) {
            r.error = "The output location contains something other than Kiln output: " + pathUtf8(opt.outPack);
            return r;
        }
        fs::remove_all(longPath(opt.outPack), ec);
    }
    fs::create_directories(opt.outPack, ec);
    writeFile(marker, "This folder was created by Kiln. Its contents are recreated on every launch.\n");

    NativeFlipbooks nativeFlipbooks;
    auto bedrockFiles = loadBedrockTerrain(opt.bedrockPacks, nativeFlipbooks);
    // Textures with the same logical name as vanilla share the Bedrock atlas key.
    // A private copy would ignore images from a Bedrock pack placed above.
    std::map<std::string, std::string> nativeBindings;
    if (opt.textureMap) {
        for (auto const& [destination, candidates] : *opt.textureMap) {
            auto basename = destination.substr(destination.rfind('/') + 1);
            // Java redstone dust parts and the Bedrock dust atlas image use different UVs.
            if (basename == "redstone_dust_cross" || basename == "redstone_dust_line") continue;
            auto ref = bedrockFiles.find(basename);
            if (ref == bedrockFiles.end()) continue;
            auto [winner, png] = src.textureOverride(candidates);
            // Do not bind images that come after the candidate actually written to the same key.
            for (size_t i = 0; i < candidates.size() && i <= winner; ++i)
                nativeBindings.try_emplace("minecraft:" + candidates[i], ref->second);
        }
    }
    size_t pbrSets = 0; // labPBR texture sets written
    std::map<std::string, std::string> rename; // textures missing from the pack: jpb key -> Bedrock key
    ojson                              data   = ojson::object();
    size_t                             copied = 0;
    for (auto& [full, key] : conv.textures) {
        if (!used.count(key)) continue;
        auto [ns, path] = splitId(full);
        auto file = "assets/" + ns + "/textures/" + path + ".png";
        bool filtered = false;
        auto png = src.read(file, nullptr, &filtered);
        if (filtered) {
            conv.note("A lower pack's texture was excluded by filter.block: " + full);
            continue;
        }
        if (auto binding = nativeBindings.find(full); binding != nativeBindings.end()) {
            rename[key] = binding->second;
            continue;
        }
        // When the Java pack leaves the image unchanged, inherit the image in effect on the Bedrock side.
        if (!src.inPack("assets/" + ns + "/textures/" + path + ".png") && ns == "minecraft") {
            auto base = path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
            if (auto it = kJavaToBedrockFile.find(base); it != kJavaToBedrockFile.end()) base = it->second;
            if (auto ref = bedrockFiles.find(base); ref != bedrockFiles.end()) {
                rename[key] = ref->second;
                continue;
            }
        }
        if (!png) {
            auto base = path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
            if (auto it = kJavaToBedrockFile.find(base); it != kJavaToBedrockFile.end()) base = it->second;
            auto ref = ns == "minecraft" ? bedrockFiles.find(base) : bedrockFiles.end();
            if (ref != bedrockFiles.end()) rename[key] = ref->second;
            else conv.note("Missing texture: " + full);
            continue;
        }
        auto rel = "textures/jpb/" + opt.keyTag + "/" + ns + "/" + path;
        if (auto layout = conv.frameLayout(full)) {
            auto strip = layoutPng(*png, 0, layout);
            if (strip.empty()) {
                conv.note("Cannot rearrange the animation image: " + full);
                continue;
            }
            png = std::move(strip);
        }
        writeFile(opt.outPack / fs::u8path(rel + ".png"), *png);
        ++copied;
        data[key] = {{"textures", rel}};
        if (!conv.frameLayout(full) && writeLabPbr(src, full, opt.outPack / fs::u8path(rel))) ++pbrSets;
    }
    for (auto& [key, rt] : conv.rotated) {
        if (!used.count(key)) continue;
        auto [ns, path] = splitId(rt.first);
        auto png        = src.read("assets/" + ns + "/textures/" + path + ".png");
        auto out        = png ? layoutPng(*png, rt.second, conv.frameLayout(rt.first)) : std::string{};
        if (out.empty()) {
            conv.note("Cannot create the rotated image: " + rt.first);
            continue;
        }
        auto rel = "textures/jpb/" + opt.keyTag + "/" + ns + "/" + path + "_r" + std::to_string(rt.second);
        writeFile(opt.outPack / fs::u8path(rel + ".png"), out);
        ++copied;
        data[key] = {{"textures", rel}};
    }
    // Animated textures use Bedrock flipbooks (rotated images too)
    ojson flip = ojson::array();
    std::vector<std::pair<std::string, std::string>> animated(conv.textures.begin(), conv.textures.end());
    for (auto& [key, rt] : conv.rotated) {
        auto [ns, path] = splitId(rt.first);
        animated.emplace_back(ns + ":" + path, key);
    }
    auto appendFlipbook = [&](std::string const& full, ojson e) {
        auto layout = conv.frameLayout(full);
        if (!layout) return;
        e["ticks_per_frame"] = layout->ticks;
        if (!layout->order.empty()) e["frames"] = layout->order;
        if (layout->blend) e["blend_frames"] = true;
        flip.push_back(std::move(e));
    };
    for (auto& [full, key] : animated)
        if (data.contains(key))
            appendFlipbook(full, {{"flipbook_texture", data[key]["textures"]}, {"atlas_tile", key}});
    // Use the Java pack's icon and description (easier to tell apart in the settings screen)
    if (auto icon = src.packs.back().source->read("pack.png")) writeFile(opt.outPack / "pack_icon.png", *icon);
    else if (auto bedrockIcon = src.packs.back().source->read("pack_icon.png")) writeFile(opt.outPack / "pack_icon.png", *bedrockIcon);
    auto description = javaPackDescription(*src.packs.back().source);
    if (!description.empty()) description += "\n";
    description += "Java resource pack (converted by Kiln)";
    ojson manifest;
    manifest["format_version"] = 2;
    manifest["header"]         = {
        {"name",               opt.packTitle                          },
        {"description",        description                            },
        {"uuid",               opt.packUuid                           },
        {"version",            {1, 0, opt.versionPatch}               },
        {"min_engine_version", {1, 21, 0}                             }
    };
    manifest["modules"] = ojson::array({
        {{"type", "resources"}, {"uuid", opt.moduleUuid}, {"version", {1, 0, opt.versionPatch}}}
    });
    writeFile(opt.outPack / "manifest.json", manifest.dump(1));
    r.textures = copied;


    // Texture-only overrides: place the Java textures the pack changed at the matching Bedrock texture paths
    std::map<TileIndex, std::pair<std::string, NativeTile>> nativeAnimations;
    if (opt.textureMap) {
        // Bedrock draws water with the grey (biome-tinted) images; Java's water images are grey as well.
        auto destinations = *opt.textureMap;
        for (auto [bedrock, java] : {std::pair{"textures/blocks/water_still_grey", "block/water_still"},
                 std::pair{"textures/blocks/water_flow_grey", "block/water_flow"}}) {
            auto& cands = destinations[bedrock];
            if (std::ranges::find(cands, java) == cands.end()) cands.insert(cands.begin(), java);
        }
        for (auto& [brel, cands] : destinations) {
            if (brel.starts_with("textures/items/")) {
                auto candidate = std::ranges::find_if(cands, [](auto const& name) { return name.starts_with("item/"); });
                if (candidate != cands.end()) {
                    auto layers = conv.generatedItemLayers(*candidate, !javaFormat || javaFormat->first < 46);
                    if (auto icon = generatedItemIcon(conv, layers)) {
                        writeFile(opt.outPack / fs::u8path(brel + ".png"), *icon);
                        ++r.overridden;
                        continue;
                    }
                }
            }
            auto [winner, png] = src.textureOverride(cands);
            auto tiles = nativeFlipbooks.find(brel);
            if (winner == cands.size() && tiles != nativeFlipbooks.end()) {
                // A higher pack can animate an image supplied by the Java game.
                for (size_t i = 0; i < cands.size(); ++i) {
                    auto path = "assets/minecraft/textures/" + cands[i] + ".png";
                    if (!src.inPack(path + ".mcmeta") || !conv.frameLayout("minecraft:" + cands[i])) continue;
                    if (auto image = src.read(path)) {
                        png = std::move(*image);
                        winner = i;
                        break;
                    }
                }
            }
            if (winner == cands.size()) continue;
            auto full = "minecraft:" + cands[winner];
            if (auto layout = conv.frameLayout(full)) {
                auto strip = layoutPng(png, 0, layout);
                if (strip.empty()) {
                    conv.note("Cannot rearrange the animation written to the Bedrock path: " + full);
                    continue;
                }
                png = std::move(strip);
            }
            if (full == "minecraft:block/water_flow" || full == "minecraft:block/lava_flow") {
                auto flow = javaFlowToBedrock(png);
                if (flow.empty()) {
                    conv.note("Cannot convert the flow texture layout: " + full);
                    continue;
                }
                png = std::move(flow);
            }
            if (!writeFile(opt.outPack / fs::u8path(brel + ".png"), png)) continue;
            ++r.overridden;
            if (!conv.frameLayout(full) && writeLabPbr(src, full, opt.outPack / fs::u8path(brel))) ++pbrSets;
            if (!conv.frameLayout(full) || tiles == nativeFlipbooks.end()) continue;
            for (auto const& [tile, target] : tiles->second) {
                auto [it, inserted] = nativeAnimations.try_emplace(tile, full, target);
                if (!inserted) {
                    if (!target.originalFlipbookSource || it->second.second.originalFlipbookSource) continue;
                    it->second = {full, target};
                }
                it->second.second.fields["flipbook_texture"] = brel;
            }
        }
    }
    for (auto& [_, animation] : nativeAnimations)
        appendFlipbook(animation.first, std::move(animation.second.fields));
    if (!flip.empty()) writeFile(opt.outPack / "textures" / "flipbook_textures.json", flip.dump(1));

    // Merge coplanar faces after resolving their Bedrock atlas aliases.
    PlaneMerger merger(conv, opt.keyTag);
    auto writeChoices = [&](std::vector<Model> choices) {
        ojson models = ojson::array();
        for (auto& m : choices) {
            for (auto& el : m.elements)
                for (auto& [_, face] : el.faces)
                    if (auto it = rename.find(face.tex); it != rename.end()) face.tex = it->second;
            merger.apply(m);
            ojson els = ojson::array();
            for (auto& el : m.elements) {
                ojson faces = ojson::object();
                for (auto& [fname, f] : el.faces) faces[fname] = faceJson(f);
                ojson ej = {
                    {"from",  {el.from[0], el.from[1], el.from[2]}},
                    {"to",    {el.to[0], el.to[1], el.to[2]}      },
                    {"faces", faces                               }
                };
                if (el.rotationMatrix)
                    ej["rotation"] = {
                        {"matrix", *el.rotationMatrix},
                        {"origin", {el.origin[0], el.origin[1], el.origin[2]}}
                    };
                else if (el.rotated)
                    ej["rotation"] = {
                        {"axis",    std::string(1, "xyz"[el.axis])                    },
                        {"angle",   el.angle                                          },
                        {"origin",  {el.origin[0], el.origin[1], el.origin[2]}},
                        {"rescale", el.rescale                                        }
                    };
                els.push_back(std::move(ej));
            }
            models.push_back({
                {"weight",   m.weight},
                {"elements", els     }
            });
        }
        return models;
    };
    bool weightedMultipart = false;
    ojson variants = ojson::array();
    ojson inheritedVariants = ojson::array();
    for (size_t i = 0; i < modelPlans.size(); ++i) {
        if (!referenced[i]) continue;
        auto const& plan = modelPlans[i];
        if (plan.inherited) inheritedVariants.push_back(variants.size());
        if (!plan.multipart) {
            variants.push_back(writeChoices(*plan.groups.front()));
        } else if (std::ranges::any_of(plan.groups, [](auto const* group) { return group->size() > 1; })) {
            weightedMultipart = true;
            ojson partChoices = ojson::array();
            for (auto const* group : plan.groups) partChoices.push_back(writeChoices(*group));
            variants.push_back({{"parts", std::move(partChoices)}});
        } else {
            Model combined;
            for (auto const* group : plan.groups) {
                auto const& elements = group->front().elements;
                combined.elements.insert(combined.elements.end(), elements.begin(), elements.end());
            }
            std::vector<Model> choices;
            choices.push_back(std::move(combined));
            variants.push_back(writeChoices(std::move(choices)));
        }
    }
    ojson bedrock = ojson::object();
    for (auto& [name, states] : bedrockSorted) bedrock[name] = std::move(states);

    // Connected texture rules and their tile images
    ojson ctmJson = ojson::array();
    if (!ctmRules.empty()) {
        std::map<std::string, std::set<std::string>> bedrockNames; // Java block -> drawn Bedrock blocks
        for (auto const& [bkey, jv] : table->items()) {
            if (!jv.is_string()) continue;
            auto jname = parseState(jv.get<std::string>()).first;
            auto bname = parseState(bkey).first;
            if (bedrockSorted.contains(bname) && jname.starts_with("minecraft:")) bedrockNames[jname.substr(10)].insert(bname);
        }
        std::map<std::string, std::string> tileKeys; // image path or generated id -> atlas key
        auto tileKey = [&](std::string const& id, std::optional<std::string> png) -> std::string {
            if (auto it = tileKeys.find(id); it != tileKeys.end()) return it->second;
            auto& key = tileKeys[id];
            if (!png) png = src.read(id);
            if (!png) {
                conv.note("Connected textures: missing tile " + id);
                return key;
            }
            auto hash = sha1Hex(id);
            key       = "jpb" + opt.keyTag + "_ctm_" + hash;
            auto rel  = "textures/jpb/" + opt.keyTag + "/ctm/" + hash;
            writeFile(opt.outPack / fs::u8path(rel + ".png"), *png);
            data[key] = {{"textures", rel}};
            ++r.textures;
            return key;
        };
        for (auto const& rule : ctmRules) {
            ojson j;
            std::set<std::string> blocks, connectBlocks, tiles;
            for (auto const& b : rule.blocks)
                if (auto it = bedrockNames.find(b); it != bedrockNames.end()) blocks.insert(it->second.begin(), it->second.end());
            for (auto const& t : rule.tiles) {
                auto key = conv.texKey(t);
                if (auto it = rename.find(key); it != rename.end()) key = it->second;
                tiles.insert(key);
                for (auto const& [block, keys] : blockTiles)
                    if (keys.contains(conv.texKey(t)))
                        if (auto it = bedrockNames.find(block); it != bedrockNames.end())
                            connectBlocks.insert(it->second.begin(), it->second.end());
            }
            connectBlocks.insert(blocks.begin(), blocks.end());
            if (blocks.empty() && tiles.empty()) continue;
            ojson tileList = ojson::array();
            for (size_t i = 0; i < rule.images.size(); ++i) {
                if (!rule.generated.empty())
                    tileList.push_back(tileKey(rule.file + "#" + std::to_string(i), rule.generated[i]));
                else
                    tileList.push_back(rule.images[i].empty() ? std::string{} : tileKey(rule.images[i], std::nullopt));
            }
            j["method"]         = (int)rule.rule.method;
            j["tiles"]          = std::move(tileList);
            j["faces"]          = rule.rule.faces;
            j["match_blocks"]   = blocks;
            j["match_tiles"]    = tiles;
            j["connect_tile"]   = rule.connectTile;
            j["connect_blocks"] = connectBlocks;
            if (rule.rule.innerSeams) j["inner_seams"] = true;
            if (rule.rule.method == ctm::Method::Repeat) {
                j["width"]  = rule.rule.width;
                j["height"] = rule.rule.height;
            }
            if (!rule.rule.weights.empty()) j["weights"] = rule.rule.weights;
            ctmJson.push_back(std::move(j));
        }
    }

    // Item icon rules: CIT first, then the pack's 1.21.4 item definitions
    ojson itemRules = ojson::object();
    ojson itemAtlas = ojson::object();
    {
        std::vector<std::string> citNotes;
        auto cit = readCitRules(src, citNotes);
        for (auto& n : citNotes) conv.note(std::move(n));
        std::map<std::string, std::vector<ItemCase>> byItem;
        for (auto& rule : cit)
            for (auto const& item : rule.items) byItem[item].push_back(rule.itemCase);
        for (auto const& file : src.list("assets/minecraft/items/")) {
            if (!file.ends_with(".json") || !src.inPack(file)) continue;
            auto name = file.substr(std::string("assets/minecraft/items/").size());
            name.resize(name.size() - 5);
            if (name.find('/') != std::string::npos) continue;
            auto text = src.read(file);
            auto definition = text ? parseJson(*text) : std::nullopt;
            if (!definition || !definition->is_object() || !definition->contains("model")) continue;
            std::vector<ItemCase> cases;
            flattenItem(conv, (*definition)["model"], {}, cases);
            // One unconditional result is already baked into the item's own texture
            if (cases.empty() || (cases.size() == 1 && cases[0].when.empty())) continue;
            auto& list = byItem["minecraft:" + name];
            list.insert(list.end(), cases.begin(), cases.end());
        }
        std::map<std::string, std::string> icons; // image hash -> atlas key
        for (auto& [item, cases] : byItem) {
            ojson list = ojson::array();
            for (auto& c : cases) {
                std::optional<std::string> png;
                if (!c.png.empty()) png = c.png;
                else if (!c.layers.empty()) png = generatedItemIcon(conv, c.layers);
                std::string key;
                if (png) {
                    auto hash = sha1Hex(*png);
                    auto& slot = icons[hash];
                    if (slot.empty()) {
                        slot = "jpb" + opt.keyTag + "_item_" + hash;
                        auto rel = "textures/jpb/" + opt.keyTag + "/items/" + hash;
                        writeFile(opt.outPack / fs::u8path(rel + ".png"), *png);
                        itemAtlas[slot] = {{"textures", rel}};
                    }
                    key = slot;
                }
                ojson when = ojson::array();
                for (auto const& p : c.when) when.push_back(items::toJson<ojson>(p));
                list.push_back({{"when", std::move(when)}, {"icon", key}});
                if (c.when.empty()) break; // later cases can never match
            }
            itemRules[item] = std::move(list);
        }
        // Items whose model has 3D elements are drawn in hand with an attachable (block items keep Bedrock's own shape)
        size_t attachables = 0;
        for (auto const& file : src.list("assets/minecraft/items/")) {
            if (!file.ends_with(".json") || !src.inPack(file)) continue;
            auto name = file.substr(std::string("assets/minecraft/items/").size());
            name.resize(name.size() - 5);
            if (name.find('/') != std::string::npos || names.contains(name)) continue;
            auto text = src.read(file);
            auto definition = text ? parseJson(*text) : std::nullopt;
            if (!definition || !definition->is_object() || !definition->contains("model")) continue;
            // Follow default branches down to a plain model
            ojson const* node = &(*definition)["model"];
            for (int depth = 0; depth < 16 && node->is_object(); ++depth) {
                auto type = stripMinecraft(node->value("type", std::string{}));
                if (type == "condition" && node->contains("on_false")) node = &(*node)["on_false"];
                else if ((type == "select" || type == "range_dispatch") && node->contains("fallback")) node = &(*node)["fallback"];
                else break;
            }
            if (!node->is_object() || stripMinecraft(node->value("type", std::string{})) != "model" || !node->contains("model")
                || !(*node)["model"].is_string())
                continue;
            auto [ns, path] = splitId((*node)["model"].get<std::string>());
            if (writeAttachable(conv, opt, "minecraft:" + name, ns + ":" + path)) ++attachables;
        }
        if (attachables) conv.note("3D held items: " + std::to_string(attachables));
        if (!itemAtlas.empty()) {
            ojson atlas;
            atlas["resource_pack_name"] = opt.name;
            atlas["texture_name"]       = "atlas.items";
            atlas["texture_data"]       = itemAtlas;
            writeFile(opt.outPack / "textures" / "item_texture.json", atlas.dump(1));
        }
    }

    // Packs with texture sets declare the PBR capability (Vibrant Visuals and ray tracing read them)
    if (pbrSets) {
        manifest["capabilities"] = ojson::array({"pbr"});
        writeFile(opt.outPack / "manifest.json", manifest.dump(1));
        conv.note("labPBR texture sets: " + std::to_string(pbrSets));
    }

    // Write the merged plane images and add them to the texture list
    for (auto& [key, png] : merger.pngs) {
        auto rel = "textures/jpb/" + opt.keyTag + "/merged/" + key.substr(key.rfind('_') + 1);
        writeFile(opt.outPack / fs::u8path(rel + ".png"), png);
        data[key] = {{"textures", rel}};
        ++r.textures;
    }
    if (!data.empty()) {
        ojson terrain;
        terrain["resource_pack_name"] = opt.name;
        terrain["texture_name"]       = "atlas.terrain";
        terrain["padding"]            = 8;
        terrain["num_mip_levels"]     = 4;
        terrain["texture_data"]       = std::move(data);
        writeFile(opt.outPack / "textures" / "terrain_texture.json", terrain.dump(1));
    }
    // The shared marker lets the mod ask the game which Java pack was resolved as the upper one.
    writeFile(opt.outPack / "jpb" / "model-owner.json", ojson{{"uuid", opt.packUuid}}.dump());

    r.bedrockBlocks = bedrockSorted.size();
    r.javaBlocks    = blocks.size();

    ojson root;
    root["version"]  = weightedMultipart ? 3 : 2;
    root["pack"]     = opt.name;
    root["variants"] = std::move(variants);
    root["bedrock"]  = std::move(bedrock);
    if (!inheritedVariants.empty()) root["inherited_variants"] = std::move(inheritedVariants);
    if (!ctmJson.empty()) root["ctm"] = std::move(ctmJson);
    if (!itemRules.empty()) root["items"] = std::move(itemRules);
    if (!writeFile(opt.outModels, root.dump())) {
        r.error = "Cannot write models.json: " + pathUtf8(opt.outModels);
        return r;
    }
    if (!conv.missing.empty()) {
        r.notes.push_back("Models found in neither the pack nor vanilla: " + std::to_string(conv.missing.size()));
        for (auto const& model : conv.missing) r.notes.push_back("Missing referenced model: " + model);
    }
    for (auto& n : conv.notes) r.notes.push_back(n);
    r.ok = true;
    return r;
}

// ------------------------------------------------------------------ texture-only overrides (texture map)

namespace {

// Bedrock version folder "vanilla_1.21.10" -> {1, 21, 10}. "vanilla" is the oldest
std::vector<int> packVersion(std::string const& dir) {
    std::vector<int> out;
    auto             p = dir.find('_');
    if (p == std::string::npos) return out;
    int  cur = 0;
    bool any = false;
    for (char c : dir.substr(p + 1)) {
        if (c >= '0' && c <= '9') cur = cur * 10 + (c - '0'), any = true;
        else if (c == '.') out.push_back(cur), cur = 0;
        else return {-1};
    }
    if (any) out.push_back(cur);
    return out;
}

// Bedrock vanilla textures ("textures/blocks/stone" -> file bytes and extension). Newer versions override older ones
struct BedrockTex {
    std::string data;
    std::string ext;
};
std::map<std::string, BedrockTex> readBedrockTextures(fs::path const& root) {
    std::map<std::string, BedrockTex> out;
    std::error_code                   ec;
    std::vector<std::pair<std::vector<int>, fs::path>> dirs;
    for (auto& e : fs::directory_iterator(root, ec)) {
        auto n = pathUtf8(e.path().filename());
        if (n == "vanilla") dirs.emplace_back(std::vector<int>{}, e.path());
        else if (n.starts_with("vanilla_")) {
            auto v = packVersion(n);
            if (!v.empty() && v[0] >= 0) dirs.emplace_back(v, e.path());
        }
    }
    std::sort(dirs.begin(), dirs.end());
    auto put = [&](std::string rel, std::string data) {
        auto dot = rel.rfind('.');
        if (dot == std::string::npos) return;
        auto ext = rel.substr(dot);
        if (ext != ".png" && ext != ".tga") return;
        out[rel.substr(0, dot)] = {std::move(data), ext};
    };
    for (auto& [_, dir] : dirs) {
        // loose files
        for (auto& e : fs::recursive_directory_iterator(dir / "textures", ec)) {
            if (!e.is_regular_file()) continue;
            auto rel = pathUtf8(fs::relative(e.path(), dir, ec));
            if (auto d = readFile(e.path())) put(rel, std::move(*d));
        }
        // Packed files (.brarchive): 8-byte magic, count, version; one 256-byte entry each (name length, name, offset, size), followed by data
        auto ar = dir / "__brarchive";
        for (auto& e : fs::recursive_directory_iterator(ar, ec)) {
            if (!e.is_regular_file() || e.path().extension() != ".brarchive") continue;
            auto relDir = pathUtf8(fs::relative(e.path(), ar, ec));
            relDir      = relDir.substr(0, relDir.size() - std::string(".brarchive").size());
            if (!relDir.starts_with("textures")) continue;
            auto d = readFile(e.path());
            if (!d || d->size() < 16) continue;
            auto u32 = [&](size_t o) {
                uint32_t v;
                std::memcpy(&v, d->data() + o, 4);
                return v;
            };
            uint32_t count = u32(8);
            size_t   base  = 16 + (size_t)count * 256;
            if (base > d->size()) continue;
            for (uint32_t i = 0; i < count; ++i) {
                size_t      p   = 16 + (size_t)i * 256;
                size_t      len = (unsigned char)(*d)[p];
                std::string name(d->data() + p + 1, std::min<size_t>(len, 247));
                uint32_t    off = u32(p + 248), size = u32(p + 252);
                if (base + off + size > d->size()) continue;
                put(relDir + "/" + name, d->substr(base + off, size));
            }
        }
    }
    return out;
}

// First frame of the image (the first frame for vertical animation strips)
struct Frame {
    int                   w = 0, h = 0;
    std::vector<uint32_t> px;
    uint64_t              hash   = 0;
    bool                  simple = true; // only transparent or a single color (not used for matching)
};
std::optional<Frame> loadFrame(std::string const& data) {
    int  w = 0, h = 0, ch = 0;
    auto p = stbi_load_from_memory(reinterpret_cast<stbi_uc const*>(data.data()), (int)data.size(), &w, &h, &ch, 4);
    if (!p) return std::nullopt;
    Frame f;
    f.w = w;
    f.h = (h > w && h % w == 0) ? w : h;
    f.px.resize((size_t)f.w * f.h);
    std::memcpy(f.px.data(), p, f.px.size() * 4);
    stbi_image_free(p);
    uint64_t hash  = 1469598103934665603ULL ^ ((uint64_t)f.w << 32 | (uint32_t)f.h);
    uint32_t first = 0;
    bool     seen  = false;
    for (auto& v : f.px) {
        if ((v >> 24) == 0) v = 0; // ignore the color of transparent areas
        hash = (hash ^ v) * 1099511628211ULL;
        if (!seen) first = v, seen = true;
        else if (v != first) f.simple = false;
    }
    f.hash = hash;
    return f;
}

// How similar two images are (share of opaque pixels with nearly the same color)
double similarity(Frame const& a, Frame const& b) {
    if (a.w != b.w || a.h != b.h) return 0;
    size_t same = 0, total = 0;
    for (size_t i = 0; i < a.px.size(); ++i) {
        uint32_t p = a.px[i], q = b.px[i];
        if (p == 0 && q == 0) continue;
        ++total;
        int d = 0;
        for (int s = 0; s < 32; s += 8) d += std::abs((int)((p >> s) & 255) - (int)((q >> s) & 255));
        if (d <= 24) ++same;
    }
    return total ? (double)same / total : 0;
}

std::vector<std::string> tokens(std::string const& rel) {
    auto                     base = rel.substr(rel.rfind('/') + 1);
    std::vector<std::string> out;
    std::string              cur;
    for (char c : base + "_") {
        if (c == '_' || c == '-' || c == '.') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else cur += c;
    }
    std::sort(out.begin(), out.end());
    return out;
}
double tokenScore(std::vector<std::string> const& a, std::vector<std::string> const& b) {
    std::vector<std::string> both;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(both));
    size_t all = a.size() + b.size() - both.size();
    return all ? (double)both.size() / all : 0;
}

// Java folder -> Bedrock folder
std::string bedrockCategory(std::string const& javaCat) {
    static std::map<std::string, std::string> const m{
        {"block",       "blocks"     },
        {"item",        "items"      },
        {"entity",      "entity"     },
        {"particle",    "particle"   },
        {"painting",    "painting"   },
        {"environment", "environment"},
        {"map",         "map"        },
        {"colormap",    "colormap"   },
        {"misc",        "misc"       },
        {"trims",       "trims"      },
        {"models",      "models"     },
        {"gui",         "gui"        },
    };
    auto it = m.find(javaCat);
    return it == m.end() ? std::string{} : it->second;
}

} // namespace

TextureMap buildTextureMap(fs::path const& vanillaJar, fs::path const& bedrockPacks, std::vector<std::string>& notes) {
    TextureMap out;
    auto       jar = vanillaJar.empty() ? nullptr : openSource(vanillaJar);
    auto bedrock = readBedrockTextures(bedrockPacks);
    if (!jar) {
        constexpr std::string_view blockRoot = "textures/blocks/";
        constexpr std::string_view itemRoot = "textures/items/";
        std::map<std::string, std::vector<std::string>> blockAliases;
        for (auto const& [javaName, bedrockName] : kJavaToBedrockFile) {
            if (javaName != bedrockName) blockAliases[bedrockName].push_back("block/" + javaName);
        }
        for (auto const& [path, _] : bedrock) {
            if (path.starts_with(blockRoot)) {
                auto name = path.substr(blockRoot.size());
                auto& candidates = out[path];
                candidates = blockAliases[name];
                std::ranges::sort(candidates);
                candidates.push_back("block/" + name);
                candidates.push_back("blocks/" + name);
            } else if (path.starts_with(itemRoot)) {
                auto name = path.substr(itemRoot.size());
                out[path] = {"item/" + name, "items/" + name};
            }
        }
        if (!vanillaJar.empty()) notes.push_back("Cannot open the Java client jar: " + pathUtf8(vanillaJar));
        notes.push_back("Texture map without a Java jar: " + std::to_string(out.size())
            + " Bedrock block and item paths matched by name or known alias");
        return out;
    }

    // Java vanilla textures
    struct JavaTex {
        std::string              rel; // "block/stone"
        std::string              cat; // Bedrock folder "blocks"
        Frame                    frame;
        std::vector<std::string> tok;
    };
    std::vector<JavaTex>                                 java;
    std::unordered_map<uint64_t, std::vector<size_t>>    byHash;
    std::unordered_map<std::string, std::vector<size_t>> byCat;
    std::string const                                    prefix = "assets/minecraft/textures/";
    for (auto& path : jar->list(prefix)) {
        if (!path.ends_with(".png")) continue;
        auto rel = path.substr(prefix.size(), path.size() - prefix.size() - 4);
        auto cat = bedrockCategory(rel.substr(0, rel.find('/')));
        if (cat.empty()) continue;
        auto data = jar->read(path);
        if (!data) continue;
        auto f = loadFrame(*data);
        if (!f) continue;
        size_t i = java.size();
        java.push_back({rel, cat, std::move(*f), tokens(rel)});
        if (!java[i].frame.simple) byHash[java[i].frame.hash].push_back(i);
        byCat[cat].push_back(i);
    }

    size_t exact = 0, byName = 0, near = 0;
    for (auto& [brel, tex] : bedrock) {
        // "textures/blocks/stone" -> folder "blocks"
        auto first = brel.find('/');
        auto cat   = brel.substr(first + 1, brel.find('/', first + 1) - first - 1);
        auto f     = loadFrame(tex.data);
        if (!f) continue;
        auto btok = tokens(brel);
        // 1. Identical image (within the same kind of folder, closest name)
        if (!f->simple) {
            if (auto it = byHash.find(f->hash); it != byHash.end()) {
                size_t best = SIZE_MAX;
                double bs   = -1;
                for (auto i : it->second) {
                    if (java[i].cat != cat || java[i].frame.px != f->px) continue;
                    double s = tokenScore(java[i].tok, btok);
                    if (s > bs) best = i, bs = s;
                }
                if (best != SIZE_MAX) {
                    out[brel].push_back(java[best].rel);
                    ++exact;
                    continue;
                }
            }
        }
        if (cat != "blocks" && cat != "items") continue; // choose by name only for blocks and items, whose shapes are fixed
        auto cit = byCat.find(cat);
        if (cit == byCat.end()) continue;
        // 2. Same set of words in the name and the same size (leaves_spruce vs spruce_leaves etc.)
        size_t pick = SIZE_MAX;
        for (auto i : cit->second)
            if (java[i].tok == btok && java[i].frame.w == f->w && java[i].frame.h == f->h) {
                pick = i;
                break;
            }
        if (pick != SIZE_MAX) {
            out[brel].push_back(java[pick].rel);
            ++byName;
            continue;
        }
        // 3. Fairly similar names and at least 90% identical images
        double bestScore = 0;
        for (auto i : cit->second) {
            if (tokenScore(java[i].tok, btok) < 0.5) continue;
            double s = similarity(java[i].frame, *f);
            if (s >= 0.9 && s > bestScore) pick = i, bestScore = s;
        }
        if (pick != SIZE_MAX) {
            out[brel].push_back(java[pick].rel);
            ++near;
        }
    }
    // Legacy packs (1.12 and older) use textures/blocks and textures/items with nearly the Bedrock names
    size_t legacy = 0;
    for (auto& [brel, _] : bedrock) {
        for (auto [from, to] : {std::pair{"textures/blocks/", "blocks/"}, std::pair{"textures/items/", "items/"}}) {
            if (!brel.starts_with(from)) continue;
            out[brel].push_back(to + brel.substr(std::string(from).size()));
            ++legacy;
        }
    }
    notes.push_back(
        "Texture map: " + std::to_string(out.size()) + " of " + std::to_string(bedrock.size())
        + " Bedrock textures (identical image " + std::to_string(exact) + ", same name " + std::to_string(byName) + ", near match "
        + std::to_string(near) + ")"
    );
    return out;
}

bool saveTextureMap(fs::path const& file, std::string const& stamp, TextureMap const& map) {
    ojson j;
    j["stamp"] = stamp;
    j["map"]   = ojson::object();
    for (auto& [k, v] : map) j["map"][k] = v;
    return writeFile(file, j.dump());
}

bool loadTextureMap(fs::path const& file, std::string const& stamp, TextureMap& map) {
    auto t = readFile(file);
    if (!t) return false;
    auto j = parseJson(*t);
    if (!j || !j->is_object() || j->value("stamp", "") != stamp || !j->contains("map")) return false;
    map.clear();
    for (auto& [k, v] : (*j)["map"].items())
        if (v.is_array())
            for (auto& x : v)
                if (x.is_string()) map[k].push_back(x.get<std::string>());
    return true;
}

// ------------------------------------------------------------------ SHA-1 (to derive UUIDs from names)

std::string sha1Hex(std::string_view data) {
    uint32_t h[5]{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::string msg(data);
    uint64_t    bits = (uint64_t)msg.size() * 8;
    msg += (char)0x80;
    while (msg.size() % 64 != 56) msg += (char)0;
    for (int i = 7; i >= 0; --i) msg += (char)((bits >> (i * 8)) & 0xFF);
    auto rol = [](uint32_t x, int n) { return (x << n) | (x >> (32 - n)); };
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            auto b = reinterpret_cast<unsigned char const*>(msg.data() + off + i * 4);
            w[i]   = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
        }
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
            else f = b ^ c ^ d, k = 0xCA62C1D6;
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    char out[41];
    for (int i = 0; i < 5; ++i) std::snprintf(out + i * 8, 9, "%08x", h[i]);
    return std::string(out, 40);
}

std::string uuidFromHex(std::string_view hex, size_t offset) {
    auto s = std::string(hex.substr(offset, 32));
    return s.substr(0, 8) + "-" + s.substr(8, 4) + "-" + s.substr(12, 4) + "-" + s.substr(16, 4) + "-" + s.substr(20, 12);
}

} // namespace jpb
