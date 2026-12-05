// Kiln: draws Java Edition resource pack block models in Bedrock Edition
//
// How it works
//  - Java packs placed in mods/Kiln/packs (zip or folder) are converted at startup into
//    models.json (boxes and faces per state) and a Bedrock resource pack (textures) by Converter.cpp; results are cached
//  - The generated resource packs go into the development pack folder and are enabled from the game's Global Resources screen
//  - BlockTessellator::tessellateInWorld picks out target blocks, and the vanilla box renderer tessellateBlockInWorld
//    is called once per Java box and face with the box (mCurrentShapeBB) and texture (mFixedTexture) replaced.
//    Vanilla lighting and corner shading still apply.

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <set>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <functional>
#include <optional>
#include <sstream>
#include <thread>

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "ll/api/event/EventBus.h"
#include "ll/api/event/command/ClientCommandRegisterEvent.h"
#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/mod/RegisterHelper.h"

#include "mc/client/game/MinecraftGame.h"
#include "mc/client/game/ClientInstance.h"
#include "ll/api/service/TargetedBedrock.h"
#include "mc/deps/core/resource/PackIdVersion.h"
#include "mc/deps/core/resource/ResourcePackStackType.h"
#include "mc/platform/UUID.h"
#include "mc/resources/IResourcePackRepository.h"
#include "mc/resources/Pack.h"
#include "mc/resources/PackInstance.h"
#include "mc/resources/ResourcePack.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/resources/ResourcePackStack.h"
#include "mc/world/level/PackInstanceId.h"
#include "mc/deps/core/utility/NonOwnerPointer.h"
#include "mc/scripting/modules/PackManifest.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandPermissionLevel.h"

#include "mod/Converter.h"
#include "mod/PackPriority.h"
#include "mod/JavaFaceUv.h"
#include "mod/JavaModelRandom.h"
#include "mod/ModelSurface.h"
#include "mod/Ctm.h"
#include "mod/ItemRules.h"
#include "mod/PackPanel.h"
#include "mod/PackSwitch.h"
#include "ll/api/service/GamingStatus.h"
#include "mod/SensorPower.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/core/resource/ResourceLocation.h"

#include "mc/client/renderer/Tessellator.h"
#include "mc/client/renderer/block/BlockGraphics.h"
#include "mc/client/renderer/block/BlockTessellator.h"
#include "mc/client/renderer/actor/ItemRenderer.h"
#include "mc/client/renderer/game/ItemInHandRenderer.h"
#include "mc/client/renderer/texture/TextureUVCoordinateSet.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/world/Flip.h"
#include "mc/world/item/Item.h"
#include "mc/world/item/ItemStackBase.h"
#include "mc/world/item/ResolvedItemIconInfo.h"
#include "mc/world/item/enchanting/EnchantmentInstance.h"
#include "mc/world/item/enchanting/ItemEnchants.h"
#include "mc/world/level/BlockPos.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/block/BlockType.h"
#include "mc/world/level/block/actor/JukeboxBlockActor.h"
#include "mc/world/level/block/actor/NoteBlockActor.h"
#include "mc/world/level/block/NoteBlock.h"
#include "mc/world/redstone/circuit/CircuitSystem.h"
#include "mc/world/redstone/circuit/components/BaseCircuitComponent.h"
#include "ll/api/thread/ClientThreadExecutor.h"
#include "mc/world/level/BlockChangedEventTarget.h"
#include "mc/world/level/block/actor/PistonBlockActor.h"
#include "mc/client/renderer/blockactor/BlockActorRenderData.h"
#include "mc/client/renderer/blockactor/PistonBlockActorRenderer.h"
#include "mc/world/phys/AABB.h"

namespace jpb {

using json = nlohmann::json;

// Bedrock face numbers (Facing): down up north south west east
enum Face : int { Down = 0, Up, North, South, West, East };
constexpr std::array<std::string_view, 6> kFaceNames{"down", "up", "north", "south", "west", "east"};

int faceIndex(std::string_view n) {
    for (int i = 0; i < 6; ++i)
        if (kFaceNames[i] == n) return i;
    return -1;
}

struct ModelFace {
    bool        present = false;
    std::string tex;
    float       uv[4]{};
    int         rot  = 0;
    int         cull = -1;
    int         tint = -1; // tint (grass, leaves etc.); none when -1
    bool        blend = false; // uses translucent pixels
    bool        noShade = false; // Java "shade": false: no directional shading
};

struct Element {
    float                    from[3]{};
    float                    to[3]{};
    std::array<ModelFace, 6> faces;
    // Rotated element: axis 0=x 1=y 2=z, angle (degrees), origin (0..16), rescale
    bool  rotated = false;
    int   axis    = 1;
    float angle   = 0;
    float origin[3]{8, 8, 8};
    // A box of exactly the same size as an earlier one is enlarged very slightly to sit in front (overlapping faces flicker in Bedrock)
    float inflate = 0;
    // When zero-thickness planes overlap on the same face, later ones are lifted slightly (in block units)
    float lift[3]{0, 0, 0};
    bool  rescale = false;
    std::optional<std::array<float, 9>> rotationMatrix; // row-major
};

// Matrix rotating an angled box (column-major 4x4: p' = rescale * rotate * (p - origin) + origin)
std::array<float, 16> elementMatrix(Element const& el, float cx, float cy, float cz) {
    float rad = el.angle * 3.14159265358979f / 180.0f;
    float c = std::cos(rad), s = std::sin(rad);
    float r[3][3]{};
    if (el.axis == 0) r[0][0] = 1, r[1][1] = c, r[1][2] = -s, r[2][1] = s, r[2][2] = c;
    else if (el.axis == 1) r[0][0] = c, r[0][2] = s, r[1][1] = 1, r[2][0] = -s, r[2][2] = c;
    else r[0][0] = c, r[0][1] = -s, r[1][0] = s, r[1][1] = c, r[2][2] = 1;
    float sc[3]{1, 1, 1};
    if (el.rescale) {
        float k = 1.0f / std::cos(std::abs(rad));
        for (int i = 0; i < 3; ++i)
            if (i != el.axis) sc[i] = k;
    }
    float a[3][3];
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            a[i][j] = el.rotationMatrix ? (*el.rotationMatrix)[i * 3 + j] : sc[i] * r[i][j];
    float                 p[3]{cx, cy, cz};
    std::array<float, 16> m{};
    for (int col = 0; col < 3; ++col)
        for (int row = 0; row < 3; ++row) m[col * 4 + row] = a[row][col];
    for (int row = 0; row < 3; ++row) m[12 + row] = p[row] - (a[row][0] * p[0] + a[row][1] * p[1] + a[row][2] * p[2]);
    m[15] = 1;
    return m;
}

struct Model {
    int                  weight = 1;
    bool                 full   = false; // has a box filling the whole block (can hide neighbor faces)
    bool                 translucent = false; // has translucent faces
    bool                 cutout      = false; // has faces that use transparent pixels
    std::vector<Element> elements;
};

void appendModelElement(Model& model, Element el) {
    el.inflate = 0;
    std::fill_n(el.lift, 3, 0.0f);
    int thin = -1;
    for (int a = 0; a < 3; ++a)
        if (std::abs(el.to[a] - el.from[a]) < 0.01f) thin = a;
    for (auto const& prev : model.elements) {
        // Coplanarity in model coordinates only carries over to the same transform.
        if (prev.rotated != el.rotated) continue;
        if (el.rotated
            && (prev.axis != el.axis || prev.angle != el.angle || prev.rescale != el.rescale
                || prev.rotationMatrix != el.rotationMatrix
                || !std::equal(prev.origin, prev.origin + 3, el.origin))) continue;
        if (thin >= 0 && !overlapsOnFace(el.from, el.to, prev.from, prev.to, thin)) continue;
        if (thin >= 0 && std::abs(prev.to[thin] - prev.from[thin]) < 0.01f
            && std::abs(prev.from[thin] - el.from[thin]) < 0.01f)
            el.lift[thin] = std::max(el.lift[thin], prev.lift[thin] + 0.005f);
        // Planes lying exactly on a box face (repeater markings etc.) are pushed slightly outward
        else if (thin >= 0 && std::abs(prev.to[thin] - prev.from[thin]) >= 0.01f) {
            if (std::abs(prev.to[thin] - el.from[thin]) < 0.01f) el.lift[thin] = std::max(el.lift[thin], 0.005f);
            else if (std::abs(prev.from[thin] - el.from[thin]) < 0.01f) el.lift[thin] = std::min(el.lift[thin], -0.005f);
        }
        else if (thin < 0 && std::equal(prev.from, prev.from + 3, el.from) && std::equal(prev.to, prev.to + 3, el.to))
            el.inflate = std::max(el.inflate, prev.inflate + 0.002f);
    }
    model.elements.push_back(std::move(el));
}

// Weighted model candidates for one Java state
struct Variant {
    std::vector<Model> choices;
    std::vector<std::vector<Model>> parts;
    bool inherited = false;
    bool translucent = false;
    bool cutout = false;

    bool full() const {
        if (!choices.empty()) return choices.front().full;
        return std::ranges::any_of(parts, [](auto const& options) {
            return !options.empty() && std::ranges::all_of(options, [](Model const& model) { return model.full; });
        });
    }
};

// Which axis a face texture runs along. axis: 0=x 1=y 2=z
// mode: Normal = p, Flip = 1 - p (mirrored across the block), Mirror = box min + max - p (mirrored within the box, as old Java did)
enum Mode : int { Normal = 0, Flip = 1, Mirror = 2 };
struct AxisMap {
    int uAxis;
    int uMode;
    int vAxis;
    int vMode;
};

// Direction of Java automatic UVs
constexpr std::array<AxisMap, 6> kJavaMap{{
    {0, Normal, 2, Flip},   // down:  u = x, v = 1 - z
    {0, Normal, 2, Normal}, // up:    u = x, v = z
    {0, Flip, 1, Flip},     // north: u = 1 - x, v = 1 - y
    {0, Normal, 1, Flip},   // south: u = x, v = 1 - y
    {2, Normal, 1, Flip},   // west:  u = z, v = 1 - y
    {2, Flip, 1, Flip},     // east:  u = 1 - z, v = 1 - y
}};

// How Bedrock applies a fixed texture (assumed to match Java Beta RenderBlocks; adjustable in config.json)
constexpr std::array<AxisMap, 6> kBedrockMap{{
    {0, Normal, 2, Normal}, // down
    {0, Normal, 2, Normal}, // up
    {0, Mirror, 1, Flip},   // north
    {0, Normal, 1, Flip},   // south
    {2, Normal, 1, Flip},   // west
    {2, Mirror, 1, Flip},   // east
}};

struct Config {
    // Orientation vanilla uses when applying a fixed texture
    std::array<AxisMap, 6> vanillaMap = kBedrockMap;
    bool                   enabled    = true;
    std::string            javaJar;          // Java client jar (auto-detected when empty)
    std::string            developmentPacks; // Bedrock development_resource_packs (auto-detected when empty)
};

// Models read from one Java pack. Rendering threads may still point to them, so they are not discarded on replacement
// Properties absent from Bedrock states and derived from neighbors (as written in the state table)
enum class Dynamic : int { None = 0, Connection, Redstone, Piston, NoteBlock, Power, Leaves, Jukebox, Door, Snowy, VineUp, Locked };

struct ModelSet {
    std::string                                                                  pack;
    std::vector<Variant>                                                         variants;
    std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> bedrock;
    std::unordered_map<std::string, Dynamic>                                     dynamic; // name -> how it is derived
    std::unordered_set<std::string>                                              translucent; // blocks with translucent faces
    std::unordered_set<std::string>                                              cutout;      // blocks with faces that use transparent pixels
    // Connected textures (OptiFine CTM), highest priority first
    struct CtmRule {
        ctm::Rule                       rule;
        std::vector<std::string>        tiles; // atlas keys; empty keeps the face texture
        bool                            connectTile = true;
        std::unordered_set<std::string> connectBlocks;
    };
    std::vector<CtmRule>                                         ctm;
    std::unordered_map<std::string, std::vector<uint32_t>>       ctmByBlock; // Bedrock block -> rule indices
    std::unordered_map<std::string, std::vector<uint32_t>>       ctmByTile;  // face texture key -> rule indices
    // Item icon rules (CIT and 1.21.4 item definitions): item name -> ordered cases
    struct ItemRules {
        std::vector<items::Case> cases;
        bool                     enchants = false, name = false;
    };
    std::unordered_map<std::string, ItemRules> items;
};

// One Bedrock resource pack is created per Java pack (toggle them in the game's resource pack list)
constexpr char const* kPackPrefix       = "Kiln_";
constexpr char const* kOldPackPrefix    = "JavaPackBridge_"; // folders made before the rename (removed at startup)
constexpr int         kConverterVersion = 53; // Bump when the conversion changes (rebuilds the cache)

// ------------------------------------------------------------------ state

class Kiln {
public:
    static Kiln& getInstance() {
        static auto* instance = new Kiln;
        return *instance;
    }
    Kiln() : mSelf(*ll::mod::NativeMod::current()) {}
    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();

    [[nodiscard]] std::shared_ptr<ModelSet const> currentSet() const {
        std::lock_guard lock(mModelsMutex);
        return mModels;
    }
    [[nodiscard]] Config const& config() const { return mConfig; }
    // Incremented whenever models are replaced (signals per-thread memos to be dropped)
    [[nodiscard]] uint32_t generation() const { return mGeneration.load(std::memory_order_acquire); }

    // ---- preparing Java packs
    struct Prepared {
        bool                  ok = false;
        std::string           name;
        std::string           uuid; // UUID of the generated Bedrock resource pack
        std::filesystem::path models;
        std::filesystem::path resourcePack;
        std::string           error;
    };
    std::filesystem::path    packsDir() const { return getSelf().getModDir() / "packs"; }
    // Bedrock packs that carry Java files (assets/minecraft/...) are listed as "@<folder>"
    std::filesystem::path    packSource(std::string const& name) const;
    std::vector<std::string> listPacks() const;
    std::string              currentPack() const {
        std::lock_guard lock(mModelsMutex);
        return mModels ? mModels->pack : std::string{};
    }
    std::vector<Prepared> packs() const {
        std::lock_guard lock(mPacksMutex);
        return mPacks;
    }
    Prepared prepare(std::string const& name);
    // Prepare the Java/Bedrock texture map (rebuilt only when the Java client or the game changes)
    void prepareTextureMap();
    // Pick the Java packs in use from the active resource pack stack and switch models
    void selectFromStack(ResourcePackManager const& mgr);
    // Texture name ("key" or "key#index") -> atlas UV. Call clearTextures() when the atlas is rebuilt
    bool atlasUV(std::string const& name, TextureUVCoordinateSet& out);
    bool texturesReady(Model const& m) {
        TextureUVCoordinateSet t;
        for (auto const& el : m.elements)
            for (auto const& f : el.faces)
                if (f.present && !atlasUV(f.tex, t)) return false;
        return true;
    }
    void clearTextures() {
        {
        std::unique_lock lock(mTexMutex);
            ++mTextureGeneration;
            mTextures.clear();
        }
        {
            std::lock_guard lock(mLogMutex);
            std::erase_if(mLogged, [](std::string const& k) { return k.starts_with("tex:"); });
        }
        getSelf().getLogger().info("Textures were reloaded; dropped remembered positions");
    }
    void logOnce(std::string const& key, std::string const& msg) {
        std::lock_guard lock(mLogMutex);
        if (mLogged.insert(key).second) {
            getSelf().getLogger().info("{}", msg);
            debugTrace(msg);
        }
    }

private:
    struct ModelInput {
        std::filesystem::path path;
        std::string name;
        size_t layer;
    };
    bool loadModels(std::vector<ModelInput> const& files, NativeBlockLayers const& nativeLayers);
    void                  loadConfig(std::filesystem::path const& file);
    void                  saveConfig() const;
    std::filesystem::path findJavaJar() const;
    std::filesystem::path devPacksDir() const;
    void                  clearModels();

    ll::mod::NativeMod&                          mSelf;
    mutable std::mutex                           mModelsMutex;
    std::shared_ptr<ModelSet const>              mModels;
    std::string mStackKey;
    std::atomic<uint32_t>                        mGeneration{1};
    Config                                       mConfig;

    TextureMap             mTextureMap;
    std::string            mTextureMapStamp;
    mutable std::mutex     mPacksMutex;
    std::vector<Prepared>  mPacks; // prepared Java packs

    std::shared_mutex                                                         mTexMutex;
    uint64_t mTextureGeneration = 0; // protected by mTexMutex
    std::unordered_map<std::string, std::unique_ptr<TextureUVCoordinateSet>> mTextures;

    std::mutex                      mLogMutex;
    std::unordered_set<std::string> mLogged;
};

bool Kiln::atlasUV(std::string const& name, TextureUVCoordinateSet& out) {
    uint64_t generation;
    {
        std::shared_lock lock(mTexMutex);
        generation = mTextureGeneration;
        auto             it = mTextures.find(name);
        if (it != mTextures.end()) {
            if (!it->second) return false;
            out = *it->second;
            return true;
        }
    }
    std::string key   = name;
    int         index = 0;
    if (auto p = name.find('#'); p != std::string::npos) {
        key   = name.substr(0, p);
        index = std::atoi(name.c_str() + p + 1);
    }
    auto set = std::make_unique<TextureUVCoordinateSet>(BlockGraphics::getTextureUVCoordinateSet(key, index, 0));
    // Asking for a missing texture returns the position of the "missing" image; treat that as absent
    auto missing = BlockGraphics::getTextureUVCoordinateSet("jpb__no_such_texture__", 0, 0);
    bool same    = set->_u0 == missing._u0 && set->_v0 == missing._v0 && set->_u1 == missing._u1 && set->_v1 == missing._v1;
    bool ok      = set->_u1 > set->_u0 && set->_v1 > set->_v0 && !same;
    logOnce(
        "tex:" + name,
        fmt::format(
            "texture {}: uv ({:.5f}, {:.5f}) - ({:.5f}, {:.5f}){}",
            name,
            set->_u0,
            set->_v0,
            set->_u1,
            set->_v1,
            ok ? "" : " (not found)"
        )
    );
    std::unique_lock lock(mTexMutex);
    // Do not store stale UVs if the atlas was replaced during the lookup.
    if (generation != mTextureGeneration) return false;
    // Failures during loading are not cached; checked again on the next draw.
    if (!ok) return false;
    auto&            slot = mTextures[name];
    if (ok) {
        slot = std::move(set);
        out  = *slot;
    }
    return ok;
}

bool Kiln::loadModels(std::vector<ModelInput> const& files, NativeBlockLayers const& nativeLayers) {
  if (files.empty()) return false;
  auto set = std::make_shared<ModelSet>();
  for (auto const& [file, packName, layer] : files) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        getSelf().getLogger().warn("{} is missing", pathUtf8(file));
        continue;
    }
    json root = json::parse(in, nullptr, false);
    auto version = root.is_object() ? root.value("version", 0) : 0;
    if ((version != 2 && version != 3) || !root.contains("variants") || !root["variants"].is_array()
        || !root.contains("bedrock") || !root["bedrock"].is_object()) {
        getSelf().getLogger().error("Cannot read {}", pathUtf8(file));
        continue;
    }
    if (!set->pack.empty()) set->pack += " + ";
    set->pack += packName;
    // Item icon rules: an upper pack replaces the rules of the items it covers
    if (auto it = root.find("items"); it != root.end() && it->is_object()) {
        for (auto const& [item, list] : it->items()) {
            if (!list.is_array()) continue;
            ModelSet::ItemRules rules;
            for (auto const& c : list) {
                if (!c.is_object()) continue;
                items::Case itemCase;
                itemCase.icon = c.value("icon", std::string{});
                if (c.contains("when") && c["when"].is_array())
                    for (auto const& p : c["when"]) {
                        auto pred = items::predFromJson(p);
                        rules.enchants |= pred.kind == items::Kind::Enchant || pred.kind == items::Kind::Enchanted;
                        rules.name |= pred.kind == items::Kind::Name || pred.kind == items::Kind::Named;
                        itemCase.when.push_back(std::move(pred));
                    }
                rules.cases.push_back(std::move(itemCase));
            }
            set->items.insert_or_assign(item, std::move(rules));
        }
    }
    // Upper packs come later; their connected texture rules go first
    if (auto it = root.find("ctm"); it != root.end() && it->is_array()) {
        std::vector<ModelSet::CtmRule> rules;
        for (auto const& c : *it) {
            if (!c.is_object()) continue;
            ModelSet::CtmRule rule;
            rule.rule.method     = (ctm::Method)std::clamp(c.value("method", 0), 0, (int)ctm::Method::Fixed);
            rule.rule.faces      = (uint8_t)c.value("faces", 63);
            rule.rule.innerSeams = c.value("inner_seams", false);
            rule.rule.width      = c.value("width", 1);
            rule.rule.height     = c.value("height", 1);
            rule.connectTile     = c.value("connect_tile", true);
            if (c.contains("weights") && c["weights"].is_array()) rule.rule.weights = c["weights"].get<std::vector<int>>();
            if (c.contains("tiles") && c["tiles"].is_array())
                for (auto const& t : c["tiles"]) {
                    rule.rule.tiles.push_back(t.is_string() && !t.get<std::string>().empty() ? (int)rule.tiles.size() : -1);
                    rule.tiles.push_back(t.is_string() ? t.get<std::string>() : std::string{});
                }
            if (c.contains("connect_blocks") && c["connect_blocks"].is_array())
                for (auto const& b : c["connect_blocks"])
                    if (b.is_string()) rule.connectBlocks.insert(b.get<std::string>());
            rules.push_back(std::move(rule));
        }
        // Rebuild the indices with the new rules in front
        std::vector<ModelSet::CtmRule> merged = std::move(rules);
        size_t fresh = merged.size();
        for (auto& old : set->ctm) merged.push_back(std::move(old));
        set->ctm = std::move(merged);
        for (auto& [_, list] : set->ctmByBlock)
            for (auto& i : list) i += (uint32_t)fresh;
        for (auto& [_, list] : set->ctmByTile)
            for (auto& i : list) i += (uint32_t)fresh;
        uint32_t i = 0;
        for (auto const& c : *it) {
            if (!c.is_object()) continue;
            auto add = [&](auto& index, char const* key) {
                if (c.contains(key) && c[key].is_array())
                    for (auto const& name : c[key])
                        if (name.is_string()) {
                            auto& list = index[name.get<std::string>()];
                            list.insert(std::lower_bound(list.begin(), list.end(), i), i);
                        }
            };
            add(set->ctmByBlock, "match_blocks");
            add(set->ctmByTile, "match_tiles");
            ++i;
        }
    }
    uint32_t offset = (uint32_t)set->variants.size();
    std::unordered_set<size_t> inherited;
    if (auto it = root.find("inherited_variants"); it != root.end() && it->is_array())
        for (auto const& index : *it)
            if (index.is_number_unsigned()) inherited.insert(index.get<size_t>());
    for (auto& models : root["variants"]) {
        bool fromVanilla = inherited.contains(set->variants.size() - offset);
        auto& variant = set->variants.emplace_back();
        variant.inherited = fromVanilla;
        auto readChoices = [&](json const& group, std::vector<Model>& list) {
            for (auto const& m : group) {
                Model model;
                model.weight = std::max(1, m.value("weight", 1));
                for (auto& e : m["elements"]) {
                    Element el;
                    for (int i = 0; i < 3; ++i) {
                        el.from[i] = e["from"][i].get<float>();
                        el.to[i]   = e["to"][i].get<float>();
                    }
                    for (auto& [fname, f] : e["faces"].items()) {
                        int idx = faceIndex(fname);
                        if (idx < 0) continue;
                        auto& face   = el.faces[idx];
                        face.present = true;
                        face.tex     = f.value("tex", "");
                        for (int i = 0; i < 4; ++i) face.uv[i] = f["uv"][i].get<float>();
                        face.rot  = f.value("rot", 0);
                        face.tint = f.value("tint", -1);
                        face.noShade = f.value("noshade", false);
                        face.blend = f.value("blend", false);
                        if (face.blend) model.translucent = true;
                        if (f.value("cutout", false)) model.cutout = true;
                        if (f.contains("cull") && f["cull"].is_string()) face.cull = faceIndex(f["cull"].get<std::string>());
                    }
                    if (e.contains("rotation") && e["rotation"].is_object()) {
                        auto const& r = e["rotation"];
                        auto        a = r.value("axis", std::string("y"));
                        el.rotated    = true;
                        el.axis       = a == "x" ? 0 : a == "z" ? 2 : 1;
                        el.angle      = r.value("angle", 0.0f);
                        el.rescale    = r.value("rescale", false);
                        if (r.contains("matrix") && r["matrix"].is_array() && r["matrix"].size() == 9)
                            el.rotationMatrix = r["matrix"].get<std::array<float, 9>>();
                        if (r.contains("origin") && r["origin"].is_array() && r["origin"].size() == 3)
                            for (int i = 0; i < 3; ++i) el.origin[i] = r["origin"][i].get<float>();
                    }
                    if (!el.rotated && el.from[0] <= 0 && el.from[1] <= 0 && el.from[2] <= 0 && el.to[0] >= 16 && el.to[1] >= 16
                        && el.to[2] >= 16)
                        model.full = true;
                    appendModelElement(model, std::move(el));
                }
                variant.translucent |= model.translucent;
                variant.cutout |= model.cutout;
                list.push_back(std::move(model));
            }
        };
        if (models.is_object()) {
            for (auto const& part : models.at("parts")) readChoices(part, variant.parts.emplace_back());
        } else {
            readChoices(models, variant.choices);
        }
    }
    size_t states = 0;
    for (auto const& [name, map] : root["bedrock"].items()) {
        if (!map.is_object()) continue;
        std::optional<size_t> nativeLayer;
        if (auto native = nativeLayers.find(name); native != nativeLayers.end()) nativeLayer = native->second;
        if (nativeLayer && *nativeLayer > layer) continue;
        for (auto const& [state, ref] : map.items()) {
            if (!ref.is_number_unsigned()) continue;
            auto relative = ref.get<size_t>();
            if (relative >= set->variants.size() - offset) continue;
            auto idx = uint32_t(relative + offset);
            auto const& variant = set->variants[idx];
            auto const foundBlock = set->bedrock.find(name);
            bool hasAuthoredState = false;
            if (foundBlock != set->bedrock.end()) {
                auto prior = foundBlock->second.find(state);
                hasAuthoredState = prior != foundBlock->second.end() && !set->variants[prior->second].inherited;
            }
            if (!acceptsJavaState(layer, variant.inherited, nativeLayer, hasAuthoredState)) continue;
            set->bedrock[name].insert_or_assign(state, idx);
            ++states;
        }
    }
    getSelf().getLogger().info(
        "{}: loaded {} Bedrock blocks, {} states, {} models",
        packName,
        root["bedrock"].size(),
        states,
        set->variants.size() - offset
    );
  }
    // Classify only the models that won after all layers were resolved.
    for (auto const& [name, states] : set->bedrock) {
        auto classify = [](std::string const& state) {
            if (state.find("minecraft:connection_") != std::string::npos) return Dynamic::Connection;
            if (state.find("redstone_north=") != std::string::npos) return Dynamic::Redstone;
            if (state.find("jpb_extended=") != std::string::npos) return Dynamic::Piston;
            if (state.find("jpb_note=") != std::string::npos) return Dynamic::NoteBlock;
            if (state.find("jpb_power=") != std::string::npos) return Dynamic::Power;
            if (state.find("jpb_distance=") != std::string::npos) return Dynamic::Leaves;
            if (state.find("jpb_has_record=") != std::string::npos) return Dynamic::Jukebox;
            if (state.find("jpb_snowy=") != std::string::npos) return Dynamic::Snowy;
            if (state.find("jpb_up=") != std::string::npos) return Dynamic::VineUp;
            if (state.find("jpb_locked=") != std::string::npos) return Dynamic::Locked;
            return Dynamic::None;
        };
        // Bedrock keeps a door's hinge on the upper half and its facing and open state on the lower half
        if (name.ends_with("_door") && name.find("trapdoor") == std::string::npos) set->dynamic.try_emplace(name, Dynamic::Door);
        for (auto const& [state, idx] : states) {
            if (auto dynamic = classify(state); dynamic != Dynamic::None)
                set->dynamic.try_emplace(name, dynamic);
            auto const& variant = set->variants[idx];
            if (variant.translucent) set->translucent.insert(name);
            if (variant.cutout) set->cutout.insert(name);
        }
    }
    std::shared_ptr<ModelSet const> previous;
    {
        std::lock_guard lock(mModelsMutex);
        previous = std::exchange(mModels, std::move(set));
        mGeneration.fetch_add(1, std::memory_order_release);
    }
    return true;
}

// Orientation notation in config.json: "x" as is, "-x" mirrored across the block, "~x" mirrored within the box
constexpr int kConfigVersion = 4;

void Kiln::saveConfig() const {
    json out;
    out["version"]          = kConfigVersion;
    out["enabled"]          = mConfig.enabled;
    out["javaJar"]          = mConfig.javaJar;
    out["developmentPacks"] = mConfig.developmentPacks;
    for (int i = 0; i < 6; ++i) {
        auto const&                  m        = mConfig.vanillaMap[i];
        static constexpr char const* axes[3]  = {"x", "y", "z"};
        static constexpr char const* modes[3] = {"", "-", "~"};
        out["faces"][std::string(kFaceNames[i])] = {
            {"u", std::string(modes[m.uMode]) + axes[m.uAxis]},
            {"v", std::string(modes[m.vMode]) + axes[m.vAxis]}
        };
    }
    std::ofstream(getSelf().getDataDir() / "config.json", std::ios::binary) << out.dump(2);
}

void Kiln::loadConfig(std::filesystem::path const& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        saveConfig(); // write it out so it can be edited by hand
        return;
    }
    json c = json::parse(in, nullptr, false);
    in.close();
    if (c.is_discarded()) {
        getSelf().getLogger().error("Cannot read {}; running with defaults", pathUtf8(file));
        return;
    }
    int version              = c.value("version", 1);
    mConfig.enabled          = c.value("enabled", true);
    mConfig.javaJar          = c.value("javaJar", "");
    mConfig.developmentPacks = c.value("developmentPacks", "");
    // version 1 had wrong orientation defaults, so it is not read
    if (version >= 2 && c.contains("faces")) {
        for (int i = 0; i < 6; ++i) {
            auto n = std::string(kFaceNames[i]);
            if (!c["faces"].contains(n)) continue;
            auto parse = [](std::string s, int& axis, int& mode) {
                mode = Normal;
                if (!s.empty() && s[0] == '-') mode = Flip;
                else if (!s.empty() && s[0] == '~') mode = Mirror;
                if (mode != Normal) s.erase(0, 1);
                if (s == "x") axis = 0;
                else if (s == "y") axis = 1;
                else if (s == "z") axis = 2;
            };
            auto& m = mConfig.vanillaMap[i];
            parse(c["faces"][n].value("u", "x"), m.uAxis, m.uMode);
            parse(c["faces"][n].value("v", "y"), m.vAxis, m.vMode);
        }
    }
    if (version < kConfigVersion) {
        getSelf().getLogger().info("Rewrote {} in the new format", pathUtf8(file));
        saveConfig();
    }
}

// The mod was called JavaPackBridge before. Both hook the same functions, so Kiln stays off while the old mod is
// still enabled, and on first start it takes over the old packs folder and settings (copies; the old folder is left).
bool Kiln::load() {
    namespace fs = std::filesystem;
    auto const      self = getSelf().getModDir();
    auto const      old  = self.parent_path() / "JavaPackBridge";
    std::error_code ec;
    if (fs::exists(old / "manifest.json", ec)) {
        getSelf().getLogger().error(
            "The old JavaPackBridge mod is still installed at {}. Remove or disable it, then restart; Kiln stays off until then",
            pathUtf8(old)
        );
        return false;
    }
    if (!fs::is_directory(old, ec)) return true;
    auto copyOver = [&](fs::path const& from, fs::path const& to) {
        if (!fs::exists(from, ec) || fs::exists(to, ec)) return;
        fs::create_directories(to.parent_path(), ec);
        fs::copy(longPath(from), longPath(to), fs::copy_options::recursive, ec);
        if (!ec) getSelf().getLogger().info("Copied {} from the old JavaPackBridge folder", pathUtf8(to.filename()));
    };
    if (fs::is_empty(self / "packs", ec) || !fs::exists(self / "packs", ec)) {
        fs::remove(self / "packs", ec);
        copyOver(old / "packs", self / "packs");
    }
    copyOver(old / "data" / "config.json", self / "data" / "config.json");
    return true;
}

// ------------------------------------------------------------- rendering

// Bedrock Block -> model candidates. Looked up once per block state
struct BlockInfo {
    Variant const* variant = nullptr; // decided by the state alone
    // shape depends on neighbors (fences, panes, redstone etc.)
    Dynamic                                          dynamic = Dynamic::None;
    std::shared_ptr<ModelSet const>                  set; // Owns the variants throughout tessellation.
    std::unordered_map<std::string, uint32_t> const* states  = nullptr;
    using Properties = std::vector<std::pair<std::string, std::string>>;
    std::shared_ptr<Properties const> base; // Immutable properties shared by cached lookups.

    bool                                             translucent = false; // draw in a layer that supports blending
    bool                                             cutout      = false; // draw in an alpha-tested layer

    [[nodiscard]] bool has() const { return variant || dynamic != Dynamic::None; }
};

// Bedrock state as "name=value" pairs sorted by name and joined with ","
std::string bedrockStateKey(CompoundTag const& id) {
    if (!id.contains("states") || !id.at("states").is_object()) return "";
    std::vector<std::pair<std::string, std::string>> kv;
    for (auto const& [k, v] : id.at("states").get<CompoundTag>()) {
        std::string value;
        if (v.is_string()) value = v.get<StringTag>();
        else if (v.is_number_integer()) value = std::to_string(v.get<int64>());
        else value = v.toSnbt(SnbtFormat::Minimize);
        kv.emplace_back(std::string(k), std::move(value));
    }
    std::sort(kv.begin(), kv.end());
    std::string out;
    for (auto const& [k, v] : kv) {
        if (!out.empty()) out += ',';
        out += k;
        out += '=';
        out += v;
    }
    return out;
}

BlockInfo blockInfo(Block const& block) {
    thread_local std::unordered_map<uint64, BlockInfo> cache;
    thread_local uint32_t                              gen = 0;
    if (auto g = Kiln::getInstance().generation(); g != gen) {
        cache.clear(); // packs changed
        gen = g;
    }
    uint64 hash = block.mSerializationIdHash;
    if (auto it = cache.find(hash); it != cache.end()) return it->second;

    auto&       mod   = Kiln::getInstance();
    BlockInfo   info;
    auto const& name  = block.getTypeName();
    auto        state = bedrockStateKey(block.mSerializationId.get());
    if (auto set = mod.currentSet()) {
        auto blockStates = set->bedrock.find(name);
        if (blockStates == set->bedrock.end()) return cache.emplace(hash, BlockInfo{}).first->second;
        info.set = set;
        info.translucent = set->translucent.count(name) > 0;
        info.cutout      = set->cutout.count(name) > 0;
        auto const d      = set->dynamic.find(name);
        bool const forced = d != set->dynamic.end() && d->second == Dynamic::Door; // the state alone is not enough
        if (auto variant = blockStates->second.find(state); !forced && variant != blockStates->second.end()) {
            info.variant = &set->variants[variant->second];
        } else if (d != set->dynamic.end()) {
            info.dynamic = d->second;
            info.states = &blockStates->second;
            auto properties = std::make_shared<BlockInfo::Properties>();
            size_t start = 0;
            while (start < state.size()) {
                auto comma = state.find(',', start);
                auto part  = state.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (auto eq = part.find('='); eq != std::string::npos)
                    properties->emplace_back(part.substr(0, eq), part.substr(eq + 1));
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
            info.base = std::move(properties);
        } else {
            mod.logOnce("miss:" + name + state, name + " state [" + state + "] is not in the models");
        }
    }
    return cache.emplace(hash, std::move(info)).first->second;
}

// Pick a weighted candidate with Java's position-based random (Mth.getSeed and java.util.Random)
Model const* pickModel(std::vector<Model> const& choices, uint64_t seed) {
    if (choices.empty()) return nullptr;
    if (choices.size() == 1) return &choices.front();
    uint64_t total = 0;
    for (auto const& model : choices) total += model.weight;
    if (total > std::numeric_limits<int32_t>::max()) return nullptr;
    auto index = JavaModelRandom(seed).nextIndex(static_cast<uint32_t>(total));
    for (auto const& model : choices) {
        if (index < static_cast<uint32_t>(model.weight)) return &model;
        index -= static_cast<uint32_t>(model.weight);
    }
    return nullptr;
}

Model const* selectModel(Variant const& variant, BlockPos const& pos, Model& multipart) {
    auto seed = javaBlockModelSeed(pos.x, pos.y, pos.z);
    if (variant.parts.empty()) return pickModel(variant.choices, seed);
    // MultiPartModel gives every matching selector the same seed.
    auto partSeed = JavaModelRandom(seed).nextLong();
    for (auto const& options : variant.parts) {
        auto const* model = pickModel(options, partSeed);
        if (!model) return nullptr;
        multipart.full |= model->full;
        for (auto const& element : model->elements) appendModelElement(multipart, element);
    }
    return &multipart;
}

// Build the fixed texture for one face. Vanilla applies U = U0 + (U1-U0)*g(p) from the position p (0..1) along an axis,
// so U0 and U1 are solved backwards to produce the Java UV
void faceTexture(
    TextureUVCoordinateSet&       out,
    TextureUVCoordinateSet const& atlas,
    Element const&                el,
    ModelFace const&              face,
    int                           f,
    Config const&                 cfg
) {
    auto const& java = kJavaMap[f];
    auto const& van  = cfg.vanillaMap[f];
    auto        solve = [&](int axis, int modeJ, int modeV, float uv0, float uv1, float atlas0, float atlas1, float& o0, float& o1) {
        float a = el.from[axis] / 16.0f, b = el.to[axis] / 16.0f;
        float span = b - a;
        if (std::abs(span) < 1e-6f) span = 1e-6f;
        // atlas coordinate wanted at position p (Java uv runs from the start of the face to its end)
        auto want = [&](float p) {
            float t  = modeJ == Normal ? (p - a) / span : (b - p) / span;
            float px = uv0 + (uv1 - uv0) * t;
            return atlas0 + (atlas1 - atlas0) * px / 16.0f;
        };
        // Vanilla puts U0 where g(p) is 0 and U1 where it is 1. Those two positions
        float p0, p1;
        switch (modeV) {
        case Flip: p0 = 1.0f, p1 = 0.0f; break;
        case Mirror: p0 = a + b, p1 = a + b - 1.0f; break;
        default: p0 = 0.0f, p1 = 1.0f; break;
        }
        o0 = want(p0);
        o1 = want(p1);
    };
    out = atlas;
    float u0, u1, v0, v1;
    solve(java.uAxis, java.uMode, van.uMode, face.uv[0], face.uv[2], atlas._u0, atlas._u1, u0, u1);
    solve(java.vAxis, java.vMode, van.vMode, face.uv[1], face.uv[3], atlas._v0, atlas._v1, v0, v1);
    out._u0 = u0;
    out._u1 = u1;
    out._v0 = v0;
    out._v1 = v1;
}

// block currently being drawn (per thread)
struct Current {
    bool           active  = false;
    bool           done    = false;
    Block const*   block   = nullptr;
    BlockPos       pos;
    Model const*   model = nullptr;
    ModelSet const* set  = nullptr;
};
thread_local Current tCurrent;
thread_local int     tTrace = 0; // debugging: log the contents of this many emitted vertices
thread_local bool    tInside = false;
struct FaceUvTrace {
    Tessellator* tessellator = nullptr;
    Element const* element = nullptr;
    ModelFace const* face = nullptr;
    TextureUVCoordinateSet const* atlas = nullptr;
    int facing = 0;
    int vertex = 0;
    std::array<float, 3> lo{}, hi{};
};
thread_local FaceUvTrace tFaceUv;
std::atomic<uint32_t> gUvReports{0};

// BlockGraphics whose shape marker was changed (restored when stopping)
constexpr BlockShape                               kOwnShape = BlockShape::Unused16;
std::mutex                                         gShapeMutex;
std::vector<std::pair<BlockGraphics*, BlockShape>> gShapeChanged;
std::unordered_map<BlockGraphics*, BlockRenderLayer> gLayerChanged; // render layers that were changed (original values)
std::unordered_map<BlockType*, std::pair<BlockRenderLayer, bool>> gTypeLayerChanged;
std::unordered_map<BlockType*, std::string> gTypeNames; // used at shutdown to check by name that the object is still alive

// Whether the block is solid and opaque (fences connect to it; hides faces)
bool isSolidFull(Block const& n) {
    if (BlockGraphics::isFullAndOpaque(n)) return true;
    auto const ni = blockInfo(n);
    if (!ni.variant || !ni.variant->full()) return false;
    auto const* g = BlockGraphics::getForBlock(n);
    if (!g) return false;
    auto layer = static_cast<BlockRenderLayer>(g->mRenderLayer);
    return layer == BlockRenderLayer::RenderlayerOpaque || layer == BlockRenderLayer::RenderlayerSeasonsOpaque;
}

bool endsWith(std::string const& s, std::string_view t) { return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0; }

// Whether fences, panes etc. connect to the neighbor (approximating Java's rules)
bool connects(std::string const& self, Block const& n, int dir) {
    auto const& other = n.getTypeName();
    if (endsWith(self, "_fence")) {
        bool nether = self == "minecraft:nether_brick_fence";
        if (endsWith(other, "_fence")) return (other == "minecraft:nether_brick_fence") == nether;
        if (other.find("fence_gate") != std::string::npos) return !nether;
        return isSolidFull(n);
    }
    if (endsWith(self, "glass_pane") || endsWith(self, "_bars")) {
        if (endsWith(other, "glass_pane") || endsWith(other, "_bars") || endsWith(other, "_wall")) return true;
        return isSolidFull(n);
    }
    if (self == "minecraft:chorus_plant") {
        if (other == "minecraft:chorus_plant" || other == "minecraft:chorus_flower") return true;
        return dir == 0 && other == "minecraft:end_stone";
    }
    if (self == "minecraft:trip_wire") return other == "minecraft:trip_wire" || other == "minecraft:tripwire_hook";
    return other == self || isSolidFull(n);
}

// What redstone dust connects to (things that emit signals)
bool redstoneTarget(Block const& n) {
    static std::unordered_set<std::string> const sources{
        "minecraft:redstone_wire", "minecraft:redstone_torch", "minecraft:unlit_redstone_torch", "minecraft:lever",
        "minecraft:redstone_block", "minecraft:daylight_detector", "minecraft:daylight_detector_inverted",
        "minecraft:target", "minecraft:trapped_chest", "minecraft:tripwire_hook", "minecraft:detector_rail",
        "minecraft:lectern", "minecraft:sculk_sensor", "minecraft:calibrated_sculk_sensor", "minecraft:observer",
        "minecraft:powered_repeater", "minecraft:unpowered_repeater", "minecraft:powered_comparator",
        "minecraft:unpowered_comparator", "minecraft:crafter", "minecraft:copper_bulb"};
    auto const& name = n.getTypeName();
    return sources.count(name) || endsWith(name, "_button") || endsWith(name, "pressure_plate");
}

// Note pitch of a struck note block (received in NoteBlock::triggerEvent)
std::mutex                                 gNoteMutex;
struct RememberedNote {
    void const* actor = nullptr; // block entity at the time it was struck (differs after the block is replaced)
    int         note  = 0;
};
std::unordered_map<uint64_t, RememberedNote> gNotes;
uint64_t posKey(BlockPos const& p) { return ((uint64_t)(uint32_t)p.x << 40) ^ ((uint64_t)(uint32_t)p.y << 20) ^ (uint32_t)p.z; }
std::optional<int> rememberedNote(BlockPos const& p, void const* actor) {
    std::lock_guard lock(gNoteMutex);
    if (auto it = gNotes.find(posKey(p)); it != gNotes.end()) {
        if (it->second.actor == actor) return it->second.note;
        gNotes.erase(it); // replaced
    }
    return std::nullopt;
}

// Sensor strength at activation. Shared by the render and client threads.
std::mutex                         gPowerMutex;
SensorPower gPower;
int rememberedPower(BlockSource& region, BlockPos const& p, bool active) {
    std::lock_guard lock(gPowerMutex);
    return gPower.get(&region.getLevel(), (int)region.getDimensionId(), p.x, p.y, p.z, active);
}

// The player's world. Chunk-building copies have no block entities and only a thin border of neighbours.
BlockSource* liveRegion() {
    if (auto ci = ll::service::getClientInstance()) return ci->getRegion();
    return nullptr;
}

bool isLogLike(std::string_view name) {
    return name.ends_with("_log") || name.ends_with("_wood") || name.ends_with("_stem") || name.ends_with("_hyphae")
        || name == "minecraft:mangrove_roots" || name == "minecraft:muddy_mangrove_roots";
}

// Java leaves distance: steps to the nearest log through leaves (1-7, 7 when none is close).
// Runs on chunk-building threads, so it reads the chunk copy being drawn, never the live world.
int leavesDistance(BlockSource& region, BlockPos const& start) {
    static constexpr int dx[6]{0, 0, 0, 0, -1, 1}, dy[6]{-1, 1, 0, 0, 0, 0}, dz[6]{0, 0, -1, 1, 0, 0};
    std::vector<BlockPos>        frontier{start};
    std::unordered_set<uint64_t> seen{posKey(start)};
    for (int distance = 1; distance <= 6; ++distance) {
        std::vector<BlockPos> next;
        for (auto const& p : frontier)
            for (int d = 0; d < 6; ++d) {
                BlockPos const n{p.x + dx[d], p.y + dy[d], p.z + dz[d]};
                if (!seen.insert(posKey(n)).second) continue;
                auto const& name = region.getBlock(n).getTypeName();
                if (isLogLike(name)) return distance;
                if (name.ends_with("_leaves") || name.ends_with("leaves_flowered")) next.push_back(n);
            }
        frontier = std::move(next);
        if (frontier.empty()) break;
    }
    return 7;
}

// Jukeboxes drawn with a has_record model, and the value they were drawn with (checked every second on the client thread)
std::mutex                                                gWatchMutex;
std::unordered_map<uint64_t, std::pair<BlockPos, bool>> gJukeboxes;

bool readJukebox(BlockSource& region, BlockPos const& pos) {
    if (region.getBlock(pos).getTypeName() != "minecraft:jukebox") return false;
    auto* actor = region.getBlockEntity(pos);
    if (!actor) return false;
    return !static_cast<JukeboxBlockActor*>(actor)->mRecord->isNull();
}

// Chunk-building threads only read what the client thread last saw; tickWatchedBlocks() fills it in
// and redraws the jukebox when the value differs from the one it was drawn with.
bool jukeboxHasRecord(BlockPos const& pos) {
    std::lock_guard lock(gWatchMutex);
    auto [it, added] = gJukeboxes.try_emplace(posKey(pos), pos, false);
    return it->second.second;
}

// Called once a frame on the client thread: redraw jukeboxes whose disc changed since they were drawn.
void tickWatchedBlocks() {
    static int frame = 0;
    if (++frame % 30) return;
    auto* region = liveRegion();
    if (!region) return;
    std::vector<BlockPos> changed;
    {
        std::lock_guard lock(gWatchMutex);
        if (gJukeboxes.size() > 4096) gJukeboxes.clear();
        for (auto it = gJukeboxes.begin(); it != gJukeboxes.end();) {
            auto const& p = it->second.first;
            bool const  drawn = it->second.second;
            if (region->getBlock(p).getTypeName() != "minecraft:jukebox") {
                it = gJukeboxes.erase(it);
                continue;
            }
            bool const now = readJukebox(*region, p);
            if (now != drawn) {
                it->second.second = now;
                changed.push_back(p);
            }
            ++it;
        }
    }
    for (auto const& p : changed) {
        auto const& block = region->getBlock(p);
        region->fireBlockChanged(p, 0, block, block, 0, BlockChangedEventTarget::SelfBlock, nullptr, nullptr);
    }
}

// Look at neighbors to decide this block's shape (model candidates)
Variant const* resolve(BlockInfo const& info, Block const& block, BlockPos const& pos, BlockSource* region) {
    if (info.variant || info.dynamic == Dynamic::None) return info.variant;
    if (!region) return nullptr;
    // Bedrock directions: down up north south west east
    static constexpr int dx[6]{0, 0, 0, 0, -1, 1}, dy[6]{-1, 1, 0, 0, 0, 0}, dz[6]{0, 0, -1, 1, 0, 0};
    static constexpr char const* names[6]{"down", "up", "north", "south", "west", "east"};
    auto at = [&](int d, int up = 0) -> Block const& {
        return region->getBlock(BlockPos{pos.x + dx[d], pos.y + dy[d] + up, pos.z + dz[d]});
    };
    auto pairs = *info.base;
    if (info.dynamic == Dynamic::Connection) {
        auto const& self = block.getTypeName();
        for (int d = 0; d < 6; ++d) {
            std::string key = std::string("minecraft:connection_") + names[d];
            bool        has = false;
            for (auto& [k, _] : *info.states) {
                has = k.find(key + "=") != std::string::npos;
                break;
            }
            if (!has) continue;
            pairs.emplace_back(key, connects(self, at(d), d) ? "1" : "0");
        }
    } else if (info.dynamic == Dynamic::Piston) {
        // extended when there is an arm (piston_arm_collision) in front
        // Bedrock piston facing_direction: 0 down 1 up 2 south 3 north 4 east 5 west (horizontals are swapped compared to other blocks)
        static constexpr int toDir[6]{0, 1, 3, 2, 5, 4};
        int                  facing = 0;
        for (auto const& [k, v] : *info.base)
            if (k == "facing_direction") facing = std::atoi(v.c_str());
        bool extended = facing >= 0 && facing < 6 && endsWith(at(toDir[facing]).getTypeName(), "piston_arm_collision");
        pairs.emplace_back("jpb_extended", extended ? "true" : "false");
    } else if (info.dynamic == Dynamic::Power) {
        // Identify by the current client world, not the chunk copy.
        BlockSource* live = region;
        if (auto ci = ll::service::getClientInstance())
            if (auto* r = ci->getRegion()) live = r;
        // Target blocks have no idle or cooldown phase, so the output read from the circuit is used as is
        bool active = block.getTypeName() == "minecraft:target";
        for (auto const& [k, v] : *info.base)
            if (k == "sculk_sensor_phase") active = v == "1";
        pairs.emplace_back("jpb_power", std::to_string(rememberedPower(*live, pos, active)));
    } else if (info.dynamic == Dynamic::Door) {
        // Take the values each half lacks from the other half
        bool const upper = std::ranges::any_of(pairs, [](auto const& p) { return p.first == "upper_block_bit" && p.second == "1"; });
        auto const& other = region->getBlock(BlockPos{pos.x, pos.y + (upper ? -1 : 1), pos.z});
        if (other.getTypeName() == block.getTypeName()) {
            auto const otherState = bedrockStateKey(other.mSerializationId.get());
            auto       valueOf    = [&](std::string const& key) -> std::optional<std::string> {
                auto at = otherState.find(key + "=");
                if (at == std::string::npos) return std::nullopt;
                at += key.size() + 1;
                return otherState.substr(at, otherState.find(',', at) - at);
            };
            for (auto& [k, v] : pairs) {
                bool const fromLower = k == "open_bit" || k == "minecraft:cardinal_direction" || k == "direction";
                if ((upper && fromLower) || (!upper && k == "door_hinge_bit"))
                    if (auto value = valueOf(k)) v = *value;
            }
        }
    } else if (info.dynamic == Dynamic::Leaves) {
        pairs.emplace_back("jpb_distance", std::to_string(leavesDistance(*region, pos)));
    } else if (info.dynamic == Dynamic::Snowy) {
        auto const& above = at(1).getTypeName();
        bool snowy = above == "minecraft:snow_layer" || above == "minecraft:snow" || above == "minecraft:powder_snow";
        pairs.emplace_back("jpb_snowy", snowy ? "true" : "false");
    } else if (info.dynamic == Dynamic::VineUp) {
        pairs.emplace_back("jpb_up", isSolidFull(at(1)) ? "true" : "false");
    } else if (info.dynamic == Dynamic::Locked) {
        // Locked when a powered repeater or comparator at either side outputs into this repeater
        std::string facing;
        for (auto const& [k, v] : *info.base)
            if (k == "minecraft:cardinal_direction") facing = v;
        bool alongZ = facing == "north" || facing == "south";
        bool locked = false;
        for (int d : alongZ ? std::array{4, 5} : std::array{2, 3}) {
            auto const& side = at(d);
            auto const& type = side.getTypeName();
            if (type != "minecraft:powered_repeater" && type != "minecraft:powered_comparator") continue;
            auto state = bedrockStateKey(side.mSerializationId.get());
            if (state.find(std::string("minecraft:cardinal_direction=") + names[d]) == std::string::npos) continue;
            if (type == "minecraft:powered_comparator" && state.find("output_lit_bit=1") == std::string::npos) continue;
            locked = true;
        }
        pairs.emplace_back("jpb_locked", locked ? "true" : "false");
    } else if (info.dynamic == Dynamic::Jukebox) {
        pairs.emplace_back("jpb_has_record", jukeboxHasRecord(pos) ? "true" : "false");
    } else if (info.dynamic == Dynamic::NoteBlock) {
        // Instrument comes from the block below (and above); pitch and playing state from the block entity
        static constexpr char const* instruments[]{
            "harp", "basedrum", "snare", "hat", "bass", "flute", "bell", "guitar", "chime", "xylophone", "iron_xylophone",
            "cow_bell", "didgeridoo", "bit", "banjo", "pling", "trumpet", "trumpet_exposed", "trumpet_weathered",
            "trumpet_oxidized", "zombie", "skeleton", "creeper", "dragon", "wither_skeleton", "piglin", "custom_head"};
        // The world copy used for chunk building has no block entities, so read from the player's world
        BlockSource* live = region;
        if (auto ci = ll::service::getClientInstance())
            if (auto* r = ci->getRegion()) live = r;
        auto inst  = NoteBlockActor::getInstrument(*live, pos);
        int  index = inst ? (int)*inst : 0;
        if (index < 0 || index >= (int)std::size(instruments)) index = 0;
        int   note  = 0;
        bool  on    = false;
        auto* actor = live->getBlockEntity(pos);
        if (actor) {
            auto* nb = static_cast<NoteBlockActor*>(actor);
            note     = std::clamp<int>(nb->mNote, 0, 24);
            on       = nb->mOn;
        }
        // Pitch received when struck (newer than the block entity; not used after replacement)
        if (auto n = rememberedNote(pos, actor)) note = std::clamp(*n, 0, 24);
        pairs.emplace_back("jpb_instrument", instruments[index]);
        pairs.emplace_back("jpb_note", std::to_string(note));
        pairs.emplace_back("jpb_powered", on ? "true" : "false");
    } else {
        // Redstone: side, up, none
        bool        aboveSolid = isSolidFull(region->getBlock(BlockPos{pos.x, pos.y + 1, pos.z}));
        std::string v[6];
        int         count = 0;
        for (int d = 2; d < 6; ++d) {
            auto const& n     = at(d);
            bool        solid = isSolidFull(n);
            if (!aboveSolid && solid && at(d, 1).getTypeName() == "minecraft:redstone_wire") v[d] = "up";
            else if (redstoneTarget(n) || (!solid && at(d, -1).getTypeName() == "minecraft:redstone_wire")) v[d] = "side";
            else v[d] = "none";
            count += v[d] != "none";
        }
        // A cross when unconnected; a single connection extends to the opposite side (as in Java)
        static constexpr int opposite[6]{1, 0, 3, 2, 5, 4};
        if (count == 0)
            for (int d = 2; d < 6; ++d) v[d] = "side";
        else if (count == 1)
            for (int d = 2; d < 6; ++d)
                if (v[d] != "none" && v[opposite[d]] == "none") {
                    v[opposite[d]] = "side";
                    break;
                }
        for (int d = 2; d < 6; ++d) pairs.emplace_back(std::string("redstone_") + names[d], v[d]);
    }
    // Prefer real states when Bedrock has them (such as 26.x redstone connections)
    std::stable_sort(pairs.begin(), pairs.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    pairs.erase(std::unique(pairs.begin(), pairs.end(), [](auto const& a, auto const& b) { return a.first == b.first; }), pairs.end());
    std::string key;
    for (auto& [k, val] : pairs) {
        if (!key.empty()) key += ',';
        key += k + "=" + val;
    }
    if (info.dynamic == Dynamic::Piston || info.dynamic == Dynamic::NoteBlock || info.dynamic == Dynamic::Power)
        Kiln::getInstance().logOnce("dynkey:" + block.getTypeName() + key, block.getTypeName() + " shape: " + key);
    auto it = info.states->find(key);
    if (it == info.states->end()) {
        Kiln::getInstance().logOnce("dyn:" + block.getTypeName(), block.getTypeName() + " shape [" + key + "] is not in the models");
        return nullptr;
    }
    return &info.set->variants[it->second];
}

// Whether neighbor block n hides our face
bool hidesFace(Block const& self, Model const& selfModel, Block const& n) {
    auto const ni = blockInfo(n);
    if (ni.dynamic != Dynamic::None) return false; // fences etc. do not hide faces
    if (!ni.variant) return BlockGraphics::isFullAndOpaque(n);
    if (!ni.variant->full()) return false;
    // See-through blocks such as glass hide faces only against the same block (as in Java)
    if (&n.getBlockType() == &self.getBlockType() && selfModel.full) return true;
    auto const* g = BlockGraphics::getForBlock(n);
    if (!g) return false;
    auto layer = static_cast<BlockRenderLayer>(g->mRenderLayer);
    return layer == BlockRenderLayer::RenderlayerOpaque || layer == BlockRenderLayer::RenderlayerSeasonsOpaque;
}

} // namespace jpb

// ------------------------------------------------------------------ hooks

// When drawing as an item (hand, inventory, dropped), hide the shape marker and render layer changed for the world.
// With the change visible, Bedrock cannot draw the block as a 3D box and produces a flat icon (a thin plate).
// Writing the shared BlockGraphics back would expose the original values to other threads building chunks at the same time,
// so while an item is drawn getForBlock returns a copy with the original values (copies are reused, not discarded)
namespace jpb {
thread_local int tItemRender = 0;
// Connected textures: the tile for this face, or the face texture when no rule applies
std::string const& ctmTexture(ModelSet const* set, BlockSource* region, Block const& block, BlockPos const& pos, int face,
                              std::string const& tex) {
    if (!set || set->ctm.empty() || !region) return tex;
    auto const& name = block.getTypeName();
    uint32_t    best = UINT32_MAX;
    if (auto it = set->ctmByBlock.find(name); it != set->ctmByBlock.end()) best = it->second.front();
    if (auto it = set->ctmByTile.find(tex); it != set->ctmByTile.end()) best = std::min(best, it->second.front());
    if (best == UINT32_MAX) return tex;
    // Try the candidate rules in priority order (a rule may leave this face alone)
    std::vector<uint32_t> order;
    if (auto it = set->ctmByBlock.find(name); it != set->ctmByBlock.end()) order.insert(order.end(), it->second.begin(), it->second.end());
    if (auto it = set->ctmByTile.find(tex); it != set->ctmByTile.end()) order.insert(order.end(), it->second.begin(), it->second.end());
    std::sort(order.begin(), order.end());
    order.erase(std::unique(order.begin(), order.end()), order.end());
    for (auto index : order) {
        auto const& rule     = set->ctm[index];
        auto        connects = [&](int dx, int dy, int dz) {
            auto const& other = region->getBlock(BlockPos{pos.x + dx, pos.y + dy, pos.z + dz}).getTypeName();
            if (other == name) return true;
            return rule.connectTile && rule.connectBlocks.contains(other);
        };
        int slot = ctm::choose(rule.rule, connects, face, pos.x, pos.y, pos.z);
        if (slot < 0) {
            if (rule.rule.method == ctm::Method::Top || !(rule.rule.faces >> face & 1)) continue;
            return tex;
        }
        auto const& key = rule.tiles[slot];
        TextureUVCoordinateSet probe;
        if (key.empty() || !Kiln::getInstance().atlasUV(key, probe)) return tex;
        return key;
    }
    return tex;
}

struct ItemScope {
    ItemScope() { ++tItemRender; }
    ~ItemScope() { --tItemRender; }
    ItemScope(ItemScope const&)            = delete;
    ItemScope& operator=(ItemScope const&) = delete;
};
struct GraphicsCopy {
    alignas(BlockGraphics) std::byte bytes[sizeof(BlockGraphics)];
};
std::unordered_map<BlockGraphics const*, std::unique_ptr<GraphicsCopy>> gItemCopies; // guarded by gShapeMutex

// Call while holding gShapeMutex
BlockGraphics const* itemGraphics(BlockGraphics const* g) {
    auto* mg          = const_cast<BlockGraphics*>(g);
    bool  shape       = g->mBlockShape == kOwnShape;
    auto  layer       = gLayerChanged.find(mg);
    bool  layerChange = layer != gLayerChanged.end();
    if (!shape && !layerChange) return g;
    auto& copy = gItemCopies[g];
    if (!copy) copy = std::make_unique<GraphicsCopy>();
    // Copy every time so reloads of the original are picked up (inner arrays are shared; the copy is never destroyed)
    std::memcpy(copy->bytes, static_cast<void const*>(g), sizeof(BlockGraphics));
    auto* c = reinterpret_cast<BlockGraphics*>(copy->bytes);
    if (shape) c->mBlockShape = BlockShape::Block;
    if (layerChange) c->mRenderLayer = layer->second;
    return c;
}
} // namespace jpb

LL_TYPE_INSTANCE_HOOK(
    JpbTessellateInWorldHook,
    ll::memory::HookPriority::Normal,
    BlockTessellator,
    &BlockTessellator::tessellateInWorld,
    bool,
    Tessellator&    tessellator,
    Block const&    block,
    BlockPos const& pos,
    bool            useCalcWithCache
) {
    auto& mod = jpb::Kiln::getInstance();
    if (!mod.config().enabled || jpb::tInside) return origin(tessellator, block, pos, useCalcWithCache);
    auto const info = jpb::blockInfo(block);
    if (!info.has()) return origin(tessellator, block, pos, useCalcWithCache);
    auto const* variant = jpb::resolve(info, block, pos, mRegion);
    jpb::Model multipart;
    auto const* model = variant ? jpb::selectModel(*variant, pos, multipart) : nullptr;
    if (!model || !mod.texturesReady(*model)) {
        // Use the original graphics shape and layer for states handled by Bedrock.
        // The usual tessellation entry point supplies the engine's neighbour data.
        jpb::ItemScope scope;
        return origin(tessellator, block, pos, useCalcWithCache);
    }

    mod.logOnce("seen:" + block.getTypeName(), "Drawing " + block.getTypeName() + " with the Java model");
    auto saved       = jpb::tCurrent;
    jpb::tCurrent    = {true, false, &block, pos, model, info.set.get()};
    // Skip shape-specific vanilla renderers (fence gates, trapdoors etc.) and call the box renderer directly
    std::bitset<6> all;
    all.set();
    bool result = tessellateBlockInWorld(tessellator, block, pos, all, nullptr);
    bool done        = jpb::tCurrent.done;
    jpb::tCurrent    = saved;
    if (!done)
        mod.logOnce(
            "route:" + block.getTypeName(),
            block.getTypeName() + " did not go through tessellateBlockInWorld (another render path; needs support)"
        );
    return result || done;
}

LL_TYPE_INSTANCE_HOOK(
    JpbTessellateBlockInWorldHook,
    ll::memory::HookPriority::Normal,
    BlockTessellator,
    &BlockTessellator::tessellateBlockInWorld,
    bool,
    Tessellator&                  tessellator,
    Block const&                  block,
    BlockPos const&               pos,
    std::bitset<6> const          faces,
    AirAndSimpleBlockBits const*  airAndSimpleBlocks
) {
    auto& cur = jpb::tCurrent;
    if (!cur.active || jpb::tInside || &block != cur.block || pos != cur.pos)
        return origin(tessellator, block, pos, faces, airAndSimpleBlocks);
    if (cur.done) return true; // do not draw the remaining vanilla boxes (the second box of stairs etc.)
    cur.done = true;

    auto&        mod    = jpb::Kiln::getInstance();
    BlockSource* region = mRegion;
    auto const* model = cur.model;
    // Registry Blocks end their lifetime when the world changes. Do not hold them in statics.
    auto stone = Block::tryGetFromRegistry(HashedString("minecraft:stone"));

    // Save the values before replacing them
    bool                   oldUseFixed  = mUseFixedTexture;
    TextureUVCoordinateSet oldFixed     = mFixedTexture.get();
    AABB                   oldShape     = mCurrentShapeBB;
    bool                   oldShapeSet  = mCurrentShapeSet;
    Block const*           oldShapeBlk  = mCurrentShapeBlock;
    BlockPos               oldShapePos  = mCurrentShapeBlockPos;
    std::array<Flip, 6>    oldFlip      = mFlipFace;
    auto                   oldColor     = mColorOverride.get();

    jpb::tInside = true;
    bool any     = false;
    TextureUVCoordinateSet atlas, fixed;
    bool                  oldApply  = tessellator.mApplyTransform;
    std::array<float, 16> oldMatrix;
    std::memcpy(oldMatrix.data(), &tessellator.mTransformMatrix, sizeof(oldMatrix));
    for (auto const& el : model->elements) {
        // Angled boxes are rotated by the matrix at vertex emission (origin is absolute, from the block position)
        if (el.rotated) {
            auto m = jpb::elementMatrix(
                el,
                (float)pos.x + el.origin[0] / 16.0f,
                (float)pos.y + el.origin[1] / 16.0f,
                (float)pos.z + el.origin[2] / 16.0f
            );
            std::memcpy(&tessellator.mTransformMatrix, m.data(), sizeof(m));
            tessellator.mApplyTransform = true;
        } else {
            std::memcpy(&tessellator.mTransformMatrix, oldMatrix.data(), sizeof(oldMatrix));
            tessellator.mApplyTransform = oldApply;
        }
        float g         = el.inflate;
        AABB  baseBB    = AABB{
            Vec3{el.from[0] / 16.0f - g + el.lift[0], el.from[1] / 16.0f - g + el.lift[1], el.from[2] / 16.0f - g + el.lift[2]},
            Vec3{el.to[0] / 16.0f + g + el.lift[0], el.to[1] / 16.0f + g + el.lift[1], el.to[2] / 16.0f + g + el.lift[2]}
        };
        mCurrentShapeSet      = true;
        mCurrentShapeBlock    = &block;
        mCurrentShapeBlockPos = pos;
        for (int f = 0; f < 6; ++f) {
            auto const& face = el.faces[f];
            if (!face.present) continue;
            if (face.cull >= 0 && region) {
                static constexpr int dx[6]{0, 0, 0, 0, -1, 1}, dy[6]{-1, 1, 0, 0, 0, 0}, dz[6]{0, 0, -1, 1, 0, 0};
                auto const& n = region->getBlock(BlockPos{pos.x + dx[face.cull], pos.y + dy[face.cull], pos.z + dz[face.cull]});
                if (jpb::hidesFace(block, *model, n)) continue;
            }
            if (!mod.atlasUV(jpb::ctmTexture(cur.set, region, block, pos, f, face.tex), atlas)) continue;
            // UVs are set directly from the Java face in the vertex hook.
            fixed = atlas;
            mFixedTexture.get()     = fixed;
            // Faces without tint in Java stay white even if the block is tinted (dirt on grass sides, azalea flowers etc.)
            if (face.tint < 0) mColorOverride.get() = mce::Color(1.0f, 1.0f, 1.0f, 1.0f);
            else mColorOverride.get() = oldColor;
            mUseFixedTexture        = true;
            auto& flip              = static_cast<std::array<Flip, 6>&>(mFlipFace);
            flip.fill(Flip::None);
            if (face.rot == 90) flip[f] = Flip::Rotate90;
            else if (face.rot == 270) flip[f] = Flip::Rotate270;
            std::bitset<6> one;
            one.set(f);
            // For zero-thickness planes, push the back face slightly inward (front and back at the same depth flicker in the double-sided layer)
            static constexpr int axisOf[6]{1, 1, 2, 2, 0, 0};
            static constexpr bool negative[6]{true, false, true, false, true, false};
            {
                int  a    = axisOf[f];
                bool thin = std::abs(el.to[a] - el.from[a]) < 0.01f;
                AABB bb   = baseBB;
                if (thin && negative[f]) {
                    auto& lo = a == 0 ? bb.min.x : a == 1 ? bb.min.y : bb.min.z;
                    auto& hi = a == 0 ? bb.max.x : a == 1 ? bb.max.y : bb.max.z;
                    lo -= 0.002f;
                    hi -= 0.002f;
                }
                mCurrentShapeBB = bb;
            }
            // Untinted faces are drawn as plain stone. For specially shaped blocks such as repeaters and redstone,
            // Bedrock drops or alters faces even when drawing boxes (tinted faces are drawn as the real block for its color)
            Block const& drawAs   = (face.tint < 0 && stone) ? *stone : block;
            mCurrentShapeBlock    = &drawAs;
            auto previousUv = jpb::tFaceUv;
            jpb::tFaceUv = {&tessellator, &el, &face, &atlas, f, 0};
            jpb::tFaceUv.lo = {mCurrentShapeBB->min.x, mCurrentShapeBB->min.y, mCurrentShapeBB->min.z};
            jpb::tFaceUv.hi = {mCurrentShapeBB->max.x, mCurrentShapeBB->max.y, mCurrentShapeBB->max.z};
            any |= origin(tessellator, drawAs, pos, one, airAndSimpleBlocks);
            jpb::tFaceUv = previousUv;
        }
    }
    jpb::tInside = false;
    std::memcpy(&tessellator.mTransformMatrix, oldMatrix.data(), sizeof(oldMatrix));
    tessellator.mApplyTransform = oldApply;

    mUseFixedTexture      = oldUseFixed;
    mFixedTexture.get()   = oldFixed;
    mCurrentShapeBB       = oldShape;
    mCurrentShapeSet      = oldShapeSet;
    mCurrentShapeBlock    = oldShapeBlk;
    mCurrentShapeBlockPos = oldShapePos;
    mFlipFace             = oldFlip;
    mColorOverride.get()  = oldColor;
    return any;
}

// debugging: record the vertex data Bedrock emits (position, texture coordinates, color)
// Item icons chosen per stack (damage, count, name, enchantments, inventory or hand)
LL_TYPE_INSTANCE_HOOK(
    JpbItemIconHook,
    ll::memory::HookPriority::Normal,
    Item,
    &Item::$getIconInfo,
    ResolvedItemIconInfo,
    ItemStackBase const& stack,
    int                  frame,
    bool                 inInventoryPane
) {
    auto info = origin(stack, frame, inInventoryPane);
    auto& mod = jpb::Kiln::getInstance();
    if (!mod.config().enabled) return info;
    auto set = mod.currentSet();
    if (!set || set->items.empty()) return info;
    auto found = set->items.find(mFullName->getString());
    if (found == set->items.end()) return info;
    auto const& rules = found->second;
    jpb::items::Stack s;
    s.damage    = stack.getDamageValue();
    s.maxDamage = getMaxDamage();
    s.count     = stack.mCount;
    s.maxCount  = mMaxStackSize;
    s.gui       = inInventoryPane;
    if (rules.name) {
        s.name    = stack.getCustomName();
        s.hasName = !s.name.empty();
    }
    if (rules.enchants && stack.isEnchanted())
        for (auto const& e : stack.constructItemEnchantsFromUserData().getAllEnchants())
            s.enchants.emplace_back((int)e.mEnchantType, (int)e.mLevel);
    auto const* chosen = jpb::items::pick(rules.cases, s);
    if (!chosen || chosen->icon.empty()) return info;
    info.mIconName  = chosen->icon;
    info.mIconFrame = 0;
    return info;
}

LL_TYPE_INSTANCE_HOOK(JpbVertexHook, ll::memory::HookPriority::Normal, Tessellator, &Tessellator::vertex, void, float x, float y, float z) {
    auto& trace = jpb::tFaceUv;
    if (trace.tessellator == this && trace.atlas && jpb::tCurrent.block) {
        auto const& a = *trace.atlas;
        auto const& pos = jpb::tCurrent.pos;
        auto const& f = *trace.face;
        auto mapped = jpb::javaFaceUv(trace.facing, {x - pos.x, y - pos.y, z - pos.z}, trace.lo, trace.hi,
            {f.uv[0], f.uv[1], f.uv[2], f.uv[3]}, {(float)a._u0, (float)a._v0, (float)a._u1, (float)a._v1});
        auto& uv = reinterpret_cast<std::optional<glm::vec2> (&)[3]>(mNextUV)[0];
        uv = glm::vec2(mapped[0], mapped[1]);
        // Java "shade": false: undo the per-direction darkening the box renderer baked into the vertex colour.
        if (f.noShade) {
            auto& color = reinterpret_cast<std::optional<uint>&>(mNextColor);
            if (color) {
                static constexpr float kShade[6]{0.5f, 1.0f, 0.8f, 0.8f, 0.6f, 0.6f}; // down up north south west east
                float const k = 1.0f / kShade[trace.facing];
                uint        c = *color, out = c & 0xff000000u;
                for (int s = 0; s < 24; s += 8)
                    out |= (uint)std::min(255.0f, (float)((c >> s) & 0xffu) * k + 0.5f) << s;
                color = out;
            }
        }
        if (uv && (uv->x < a._u0 - 1e-5f || uv->x > a._u1 + 1e-5f
            || uv->y < a._v0 - 1e-5f || uv->y > a._v1 + 1e-5f)
            && jpb::gUvReports.load(std::memory_order_relaxed) < 64
            && jpb::gUvReports.fetch_add(1, std::memory_order_relaxed) < 64) {
            auto const& p = jpb::tCurrent.pos;
            auto const& e = *trace.element;
            jpb::Kiln::getInstance().getSelf().getLogger().warn(
                "UV out of range block={} face={} vertex={} pos=({},{},{}) point=({},{},{}) from=({},{},{}) to=({},{},{}) uv=({},{}) tile=({},{})-({},{})",
                jpb::tCurrent.block->getTypeName(), trace.facing, trace.vertex,
                p.x, p.y, p.z, x, y, z, e.from[0], e.from[1], e.from[2], e.to[0], e.to[1], e.to[2],
                uv->x, uv->y, (float)a._u0, (float)a._v0, (float)a._u1, (float)a._v1);
        }
        ++trace.vertex;
    }
    if (jpb::tTrace > 0) {
        --jpb::tTrace;
        auto const& uv    = reinterpret_cast<std::optional<glm::vec2> const(&)[3]>(mNextUV);
        auto const& color = reinterpret_cast<std::optional<uint> const&>(mNextColor);
        auto        fmtUv = [](std::optional<glm::vec2> const& v) {
            return v ? fmt::format("({:.5f},{:.5f})", v->x, v->y) : std::string("none");
        };
        jpb::Kiln::getInstance().getSelf().getLogger().info(
            "debug vertex ({:.4f},{:.4f},{:.4f}) uv0 {} uv1 {} uv2 {} color {} matrix {} post offset {:.2f},{:.2f},{:.2f}",
            x, y, z,
            fmtUv(uv[0]), fmtUv(uv[1]), fmtUv(uv[2]),
            color ? fmt::format("{:08x}", *color) : std::string("none"),
            (bool)mApplyTransform ? "yes" : "no",
            mPostTransformOffset->x, mPostTransformOffset->y, mPostTransformOffset->z
        );
    }
    origin(x, y, z);
}

// The atlas is rebuilt when resource packs change, so drop remembered UVs
LL_TYPE_STATIC_HOOK(
    JpbReloadTexturesHook,
    ll::memory::HookPriority::Normal,
    BlockGraphics,
    &BlockGraphics::reloadBlockTextures,
    void,
    ResourcePackManager& packManager,
    Experiments const&   experiments
) {
    jpb::Kiln::getInstance().selectFromStack(packManager);
    origin(packManager, experiments);
    jpb::Kiln::getInstance().clearTextures();
}

// Bedrock draws piston arms as block entities. Pistons drawn with Java models show the extended base and arm
// (piston_arm_collision) with Java models while idle, so the vanilla arm is not drawn (only while moving)
LL_TYPE_INSTANCE_HOOK(
    JpbPistonRenderHook,
    ll::memory::HookPriority::Normal,
    PistonBlockActorRenderer,
    &PistonBlockActorRenderer::$render,
    void,
    BaseActorRenderContext& renderContext,
    BlockActorRenderData&   data
) {
    auto& mod = jpb::Kiln::getInstance();
    if (mod.config().enabled) {
        Block const& block = data.block;
        if (jpb::blockInfo(block).has()) {
            BlockSource& region = data.renderSource;
            if (auto* actor = region.getBlockEntity(data.worldPosition.get())) {
                auto state = static_cast<PistonBlockActor*>(actor)->mState;
                if (state == PistonState::Expanded || state == PistonState::Retracted) return;
            }
        }
    }
    origin(renderContext, data);
}

// Striking a note block changes only the pitch, not the block, so it is not redrawn.
// Remember the received pitch and request a redraw
LL_TYPE_INSTANCE_HOOK(
    JpbNoteEventHook,
    ll::memory::HookPriority::Normal,
    NoteBlock,
    &NoteBlock::$triggerEvent,
    void,
    BlockSource&    region,
    BlockPos const& pos,
    int             instrument,
    int             note
) {
    origin(region, pos, instrument, note);
    auto& mod = jpb::Kiln::getInstance();
    if (!mod.config().enabled) return;
    {
        BlockSource* live = &region;
        if (auto ci = ll::service::getClientInstance())
            if (auto* r = ci->getRegion()) live = r;
        std::lock_guard lock(jpb::gNoteMutex);
        jpb::gNotes[jpb::posKey(pos)] = {live->getBlockEntity(pos), note};
    }
    auto const& block = region.getBlock(pos);
    if (jpb::blockInfo(block).has())
        region.fireBlockChanged(pos, 0, block, block, 0, BlockChangedEventTarget::SelfBlock, nullptr, nullptr);
}

// Read the actual output once circuit evaluation has finished. The setStrength notification alone misses
// components that change output directly and components that were already active.
LL_TYPE_INSTANCE_HOOK(
    JpbCircuitEvaluateHook,
    ll::memory::HookPriority::Normal,
    CircuitSystem,
    &CircuitSystem::evaluate,
    void,
    BlockSource* region
) {
    origin(region);
    if (!region || !jpb::Kiln::getInstance().config().enabled) return;
    auto ci = ll::service::getClientInstance();
    auto* live = ci ? ci->getRegion() : nullptr;
    if (!live) return;
    void const* world = &live->getLevel();
    int dimension = (int)region->getDimensionId();
    std::vector<std::pair<BlockPos, int>> readings;
    for (auto const& [pos, component] : mSceneGraph->mAllComponents) {
        if (!component) continue;
        auto const& block = region->getBlock(pos);
        if (jpb::blockInfo(block).dynamic != jpb::Dynamic::Power) continue;
        readings.emplace_back(pos, std::clamp(component->getStrength(), 0, 15));
    }
    if (readings.empty()) return;
    // Do not change render state from the circuit thread. Notifications after a world switch are dropped.
    ll::thread::ClientThreadExecutor::getDefault().execute([world, dimension, readings = std::move(readings)] {
        auto ci = ll::service::getClientInstance();
        if (!ci) return;
        auto* region = ci->getRegion();
        if (!region || &region->getLevel() != world) return;
        for (auto const& [p, strength] : readings) {
            bool changed;
            {
                std::lock_guard lock(jpb::gPowerMutex);
                changed = jpb::gPower.get(world, dimension, p.x, p.y, p.z, true) != strength;
                jpb::gPower.remember(world, dimension, p.x, p.y, p.z, strength);
            }
            if (!changed || (int)region->getDimensionId() != dimension) continue;
            auto const& block = region->getBlock(p);
            if (jpb::blockInfo(block).dynamic != jpb::Dynamic::Power) continue;
            region->fireBlockChanged(p, 0, block, block, 0, BlockChangedEventTarget::SelfBlock, nullptr, nullptr);
        }
    });
}

LL_TYPE_INSTANCE_HOOK(
    JpbAppendBlockHook,
    ll::memory::HookPriority::Normal,
    BlockTessellator,
    &BlockTessellator::appendTessellatedBlock,
    void,
    Tessellator&  tessellator,
    Block const&  block
) {
    jpb::ItemScope scope;
    origin(tessellator, block);
}

LL_TYPE_INSTANCE_HOOK(
    JpbGuiBlockHook,
    ll::memory::HookPriority::Normal,
    BlockTessellator,
    &BlockTessellator::renderGuiBlock,
    void,
    ScreenContext&                     screenContext,
    Block const&                       block,
    BlockGraphics const&               blockGraphics,
    mce::TexturePtr const&             texture,
    float                              lightMultiplier,
    float                              alphaMultiplier,
    OffscreenCaptureDescription const& capture
) {
    jpb::ItemScope scope;
    origin(screenContext, block, blockGraphics, texture, lightMultiplier, alphaMultiplier, capture);
}

// Dropped and held items
LL_TYPE_INSTANCE_HOOK(
    JpbItemRenderHook,
    ll::memory::HookPriority::Normal,
    ItemRenderer,
    &ItemRenderer::$render,
    void,
    BaseActorRenderContext& renderContext,
    ActorRenderData&        data
) {
    jpb::ItemScope scope;
    origin(renderContext, data);
}

// Inventory and hotbar items
LL_TYPE_INSTANCE_HOOK(
    JpbGuiItemNewHook,
    ll::memory::HookPriority::Normal,
    ItemRenderer,
    &ItemRenderer::renderGuiItemNew,
    void,
    BaseActorRenderContext& renderContext,
    ItemStack const&        item,
    int                     frame,
    float                   x,
    float                   y,
    bool                    renderEnchantmentFoil,
    float                   transparency,
    float                   lightMultiplier,
    float                   scale,
    int                     zOrder
) {
    jpb::ItemScope scope;
    origin(renderContext, item, frame, x, y, renderEnchantmentFoil, transparency, lightMultiplier, scale, zOrder);
}

LL_TYPE_INSTANCE_HOOK(
    JpbGuiItemChunkHook,
    ll::memory::HookPriority::Normal,
    ItemRenderer,
    &ItemRenderer::renderGuiItemInChunk,
    void,
    BaseActorRenderContext&                          renderContext,
    ItemRenderChunkType                              itemRenderChunkType,
    ItemStack const&                                 item,
    float                                            x,
    float                                            y,
    float                                            lightMultiplier,
    float                                            alphaMultiplier,
    float                                            scale,
    int                                              frame,
    bool                                             allowAnimation,
    int                                              zOrder,
    std::optional<TextureUVCoordinateSet> const&     customIconUVCoords
) {
    jpb::ItemScope scope;
    origin(renderContext, itemRenderChunkType, item, x, y, lightMultiplier, alphaMultiplier, scale, frame, allowAnimation, zOrder, customIconUVCoords);
}

// Held items (where it is decided whether to draw as a block, and where it is drawn)
LL_TYPE_STATIC_HOOK(
    JpbCanTessellateBlockItemHook,
    ll::memory::HookPriority::Normal,
    ItemInHandRenderer,
    &ItemInHandRenderer::canTessellateAsBlockItem,
    bool,
    ItemStack const& item
) {
    jpb::ItemScope scope;
    return origin(item);
}

LL_TYPE_INSTANCE_HOOK(
    JpbHandRenderCallHook,
    ll::memory::HookPriority::Normal,
    ItemInHandRenderer,
    &ItemInHandRenderer::getRenderCallAtFrame,
    ItemRenderCall const&,
    BaseActorRenderContext& renderContext,
    ItemStack const&        item,
    int                     frame
) {
    jpb::ItemScope scope;
    return origin(renderContext, item, frame);
}

LL_TYPE_INSTANCE_HOOK(
    JpbHandRenderItemHook,
    ll::memory::HookPriority::Normal,
    ItemInHandRenderer,
    &ItemInHandRenderer::renderItem,
    void,
    BaseActorRenderContext& renderContext,
    Actor&                  entity,
    ItemStack const&        item,
    bool                    posAndRotSetByJSON,
    ItemContextFlags        itemFlags,
    bool                    useMatrixAsIs,
    bool                    renderingMainHand
) {
    jpb::ItemScope scope;
    origin(renderContext, entity, item, posAndRotSetByJSON, itemFlags, useMatrixAsIs, renderingMainHand);
}

// Also check which Java packs are active when block textures are first loaded
LL_TYPE_STATIC_HOOK(
    JpbInitBlocksHook,
    ll::memory::HookPriority::Normal,
    BlockGraphics,
    &BlockGraphics::initBlocks,
    void,
    ResourcePackManager& packManager,
    Experiments const&   experiments
) {
    jpb::Kiln::getInstance().selectFromStack(packManager);
    {
        // BlockGraphics are recreated on reload. Keeping pointers to old ones would make the restore at shutdown write to
        // freed objects and crash. The BlockType records are kept and checked for liveness before restoring
        std::lock_guard lock(jpb::gShapeMutex);
        jpb::gShapeChanged.clear();
        jpb::gLayerChanged.clear();
        jpb::gItemCopies.clear();
    }
    origin(packManager, experiments);
    jpb::Kiln::getInstance().clearTextures(); // the atlas was rebuilt, so drop remembered positions
}

// Full opaque blocks (double slabs etc.) are sent to Bedrock's fast path when chunks are built and never reach
// tessellateInWorld. For blocks drawn with Java models, change the BlockGraphics shape marker from the plain box
// to an unused value so they leave the fast path, and draw them in the tessellateInWorld hook

LL_TYPE_STATIC_HOOK(
    JpbGetForBlockHook,
    ll::memory::HookPriority::Normal,
    BlockGraphics,
    &BlockGraphics::getForBlock,
    BlockGraphics const*,
    Block const& block
) {
    auto const* g = origin(block);
    if (!g) return g;
    if (jpb::tItemRender) {
        std::lock_guard itemLock(jpb::gShapeMutex);
        return jpb::itemGraphics(g);
    }
    auto const info = jpb::blockInfo(block);
    bool        want = jpb::Kiln::getInstance().config().enabled && info.has();
    std::lock_guard shapeLock(jpb::gShapeMutex);
    // Models with translucent faces (RT glowing torches etc.) draw the whole block in a layer that supports blending
    {
        auto* mg    = const_cast<BlockGraphics*>(g);
        auto  layer = static_cast<BlockRenderLayer>(mg->mRenderLayer);
        // Judging by the changed layer would make opaque false on the next call and revert it.
        auto original = jpb::gLayerChanged.find(mg);
        auto baseLayer = original == jpb::gLayerChanged.end() ? layer : original->second;
        bool opaque = baseLayer == BlockRenderLayer::RenderlayerOpaque || baseLayer == BlockRenderLayer::RenderlayerSeasonsOpaque;
        // Translucent goes to the blend layer; only transparent pixels moves an opaque block to alpha test (same as Java cutout)
        std::optional<BlockRenderLayer> wantLayer;
        if (want && info.translucent) wantLayer = BlockRenderLayer::RenderlayerBlend;
        else if (want && info.cutout && opaque) wantLayer = BlockRenderLayer::RenderlayerAlphatestSingleSide;
        if (wantLayer && layer != *wantLayer) {
            jpb::gLayerChanged.emplace(mg, baseLayer);
            mg->mRenderLayer = *wantLayer;
        }
        // Newer blocks are also decided by the BlockType render layer, so match it too
        if (wantLayer) {
            auto& type = const_cast<BlockType&>(block.getBlockType());
            if (static_cast<BlockRenderLayer>(type.mRenderLayer) != *wantLayer) {
                jpb::gTypeLayerChanged.emplace(&type, std::make_pair(static_cast<BlockRenderLayer>(type.mRenderLayer), (bool)type.mRenderLayerCanRenderAsOpaque));
                jpb::gTypeNames.insert_or_assign(&type, block.getTypeName());
                type.mRenderLayer                  = *wantLayer;
                type.mRenderLayerCanRenderAsOpaque = false;
            }
        } else {
            auto& type = const_cast<BlockType&>(block.getBlockType());
            if (auto it = jpb::gTypeLayerChanged.find(&type); it != jpb::gTypeLayerChanged.end()) {
                type.mRenderLayer                  = it->second.first;
                type.mRenderLayerCanRenderAsOpaque = it->second.second;
                jpb::gTypeLayerChanged.erase(it);
                jpb::gTypeNames.erase(&type);
            }
            if (auto it = jpb::gLayerChanged.find(mg); it != jpb::gLayerChanged.end()) {
                mg->mRenderLayer = it->second;
                jpb::gLayerChanged.erase(it);
            }
        }
    }
    if (g->mBlockShape == jpb::kOwnShape && !want) {
        // The pack was changed or removed, so return to the fast path
        const_cast<BlockGraphics*>(g)->mBlockShape = BlockShape::Block;
        return g;
    }
    if (g->mBlockShape != BlockShape::Block || !want) return g;
    auto* mg = const_cast<BlockGraphics*>(g);
    if (mg->mBlockShape == BlockShape::Block) {
        jpb::gShapeChanged.emplace_back(mg, BlockShape::Block);
        mg->mBlockShape = jpb::kOwnShape;
        jpb::Kiln::getInstance().logOnce(
            "shape:" + block.getTypeName(),
            block.getTypeName() + " removed from the fast render path"
        );
    }
    return g;
}

namespace jpb {

namespace fs = std::filesystem;

namespace {

fs::path envPath(wchar_t const* name) {
    wchar_t* v   = nullptr;
    size_t   len = 0;
    if (_wdupenv_s(&v, &len, name) != 0 || !v) return {};
    fs::path p(v);
    free(v);
    return p;
}

// "1.21.11" ??{1, 21, 11}
std::vector<int> versionParts(std::string const& s) {
    std::vector<int> out;
    int              cur = 0;
    bool             any = false;
    for (char c : s) {
        if (c >= '0' && c <= '9') {
            cur = cur * 10 + (c - '0');
            any = true;
        } else if (c == '.') {
            out.push_back(cur);
            cur = 0;
        } else return {}; // snapshot and rc are ignored
    }
    if (any) out.push_back(cur);
    return out;
}


bool isPackArchive(fs::path const& path) {
    auto extension = path.extension().u8string();
    std::ranges::transform(extension, extension.begin(), [](char8_t c) {
        return c >= u8'A' && c <= u8'Z' ? char8_t(c + u8'a' - u8'A') : c;
    });
    return extension == u8".zip" || extension == u8".jar";
}

std::string stemOf(std::string const& name) {
    return isPackArchive(fs::u8path(name)) ? name.substr(0, name.size() - 4) : name;
}

// Delete only folders this mod created (they contain the marker file), then copy src
bool replaceOwnFolder(fs::path const& srcIn, fs::path const& dstIn, std::string& error) {
    auto const      src = longPath(srcIn), dst = longPath(dstIn);
    std::error_code ec;
    if (fs::exists(dst, ec)) {
        if (!fs::exists(dst / "jpb_generated.txt", ec)) {
            error = "The destination contains something other than Kiln output: " + pathUtf8(dstIn);
            return false;
        }
        fs::remove_all(dst, ec);
        if (ec) {
            error = "Cannot remove the old resource pack: " + ec.message();
            return false;
        }
    }
    fs::create_directories(dst.parent_path(), ec);
    fs::copy(src, dst, fs::copy_options::recursive, ec);
    if (ec) {
        error = "Cannot place the resource pack: " + ec.message();
        return false;
    }
    return true;
}

PackIdVersion const* identityOf(ResourcePack const* rp) {
    if (!rp) return nullptr;
    auto& impl = rp->mImpl.get();
    if (!impl) return nullptr;
    auto& pack = impl->mPack.get();
    if (!pack || !pack->mManifest.get()) return nullptr;
    return &pack->mManifest.get()->mIdentity.get();
}

} // namespace

std::vector<std::string> Kiln::listPacks() const {
    std::vector<std::string> out;
    std::error_code          ec;
    for (auto& e : fs::directory_iterator(packsDir(), ec)) {
        auto name = e.path().filename().u8string();
        auto n    = std::string(reinterpret_cast<char const*>(name.c_str()));
        if (e.is_regular_file() && isPackArchive(e.path())) out.push_back(n);
        else if (e.is_directory() && fs::exists(e.path() / "pack.mcmeta", ec)) out.push_back(n);
    }
    for (auto const& root : {devPacksDir(), devPacksDir().parent_path() / "resource_packs"})
        for (auto& e : fs::directory_iterator(root, ec)) {
            auto n = pathUtf8(e.path().filename());
            if (!e.is_directory(ec) || n.starts_with(kPackPrefix) || n.starts_with(kOldPackPrefix)) continue;
            if (fs::exists(e.path() / "manifest.json", ec) && fs::is_directory(e.path() / "assets" / "minecraft", ec))
                out.push_back("@" + n);
        }
    std::sort(out.begin(), out.end());
    return out;
}

fs::path Kiln::packSource(std::string const& name) const {
    std::error_code ec;
    if (name.starts_with("@"))
        for (auto const& root : {devPacksDir(), devPacksDir().parent_path() / "resource_packs"})
            if (auto dir = root / fs::u8path(name.substr(1)); fs::is_directory(dir, ec)) return dir;
    return packsDir() / fs::u8path(name);
}

fs::path Kiln::findJavaJar() const {
    if (mConfig.javaJar == "-") return {};
    if (!mConfig.javaJar.empty()) return fs::u8path(mConfig.javaJar);
    // If Java Edition is installed, read vanilla models from its client jar (newest 1.x preferred)
    std::vector<std::pair<std::vector<int>, fs::path>> found;
    std::error_code                                    ec;
    auto                                               appdata = envPath(L"APPDATA");
    for (auto& e : fs::directory_iterator(appdata / ".minecraft" / "versions", ec)) {
        auto v   = pathUtf8(e.path().filename());
        auto jar = e.path() / (v + ".jar");
        if (auto parts = versionParts(v); !parts.empty() && fs::exists(jar, ec)) found.emplace_back(parts, jar);
    }
    for (auto& e : fs::directory_iterator(appdata / "PrismLauncher" / "libraries" / "com" / "mojang" / "minecraft", ec)) {
        auto v   = pathUtf8(e.path().filename());
        auto jar = e.path() / ("minecraft-" + v + "-client.jar");
        if (auto parts = versionParts(v); !parts.empty() && fs::exists(jar, ec)) found.emplace_back(parts, jar);
    }
    if (found.empty()) return {};
    std::sort(found.begin(), found.end(), [](auto const& a, auto const& b) {
        bool a1 = a.first[0] == 1, b1 = b.first[0] == 1; // most packs target 1.x
        if (a1 != b1) return a1;
        return a.first > b.first;
    });
    return found.front().second;
}

fs::path Kiln::devPacksDir() const {
    if (!mConfig.developmentPacks.empty()) return fs::u8path(mConfig.developmentPacks);
    return envPath(L"APPDATA") / "Minecraft Bedrock" / "Users" / "Shared" / "games" / "com.mojang"
         / "development_resource_packs";
}

void Kiln::prepareTextureMap() {
    auto            jar = findJavaJar();
    auto bedrock = fs::current_path() / "data" / "resource_packs";
    auto stamp = textureMapInputStamp(jar, bedrock);
    mTextureMapStamp = stamp;
    auto file  = getSelf().getDataDir() / "texture_map.json";
    if (loadTextureMap(file, stamp, mTextureMap)) return;
    getSelf().getLogger().info("Building the Java/Bedrock texture map (first run only)");
    auto                     t0 = std::chrono::steady_clock::now();
    std::vector<std::string> notes;
    mTextureMap = buildTextureMap(jar, bedrock, notes);
    auto ms     = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    for (auto& n : notes) getSelf().getLogger().info("{} ({} ms)", n, ms);
    if (!mTextureMap.empty()) saveTextureMap(file, stamp, mTextureMap);
}

Kiln::Prepared Kiln::prepare(std::string const& name) {
    Prepared p;
    p.name         = name;
    auto src       = packSource(name);
    // Seeded with the mod's former name, so pack UUIDs (and the stacks that saved them) stay the same.
    auto hash      = sha1Hex(std::string("JavaPackBridge:") + name);
    p.uuid         = uuidFromHex(hash, 0);
    auto cache     = getSelf().getDataDir() / "cache" / p.uuid.substr(0, 18);
    p.models       = cache / "models.json";
    p.resourcePack = cache / "resource_pack";
    auto jar       = findJavaJar();
    // Bedrock -> Java block state table generated from Chunker (MIT), shipped next to the DLL
    auto state     = getSelf().getModDir() / "state_map.json";
    std::error_code ec;
    if (!fs::exists(src, ec)) {
        p.error = "Pack not found: " + pathUtf8(src);
        return p;
    }
    if (!fs::exists(state, ec)) {
        p.error = "Block state table not found (reinstall the mod): " + pathUtf8(state);
        return p;
    }
    // Respackopts settings ("<pack name>.options.json" in the packs folder; created from the pack defaults during conversion)
    auto options      = packsDir() / fs::u8path(name + ".options.json");
    auto makeStamp    = [&] {
        // A Bedrock pack is stamped by its Java files only (its own images can be large)
        auto source = name.starts_with("@") ? fileStamp(src / "assets") + "|" + fileStamp(src / "manifest.json") : fileStamp(src);
        return "v" + std::to_string(kConverterVersion) + "|" + mTextureMapStamp + "|" + source + "|" + pathUtf8(jar) + "|"
             + (jar.empty() ? "" : fileStamp(jar)) + "|" + fileStamp(state) + "|"
             + (fs::exists(options, ec) ? fileStamp(options) : std::string{});
    };
    std::string stamp = makeStamp();
    std::string old;
    if (std::ifstream in(cache / "stamp.txt", std::ios::binary); in) std::getline(in, old);
    if (old == stamp && fs::exists(p.models, ec) && fs::exists(p.resourcePack / "manifest.json", ec)) {
        p.ok = true;
        return p;
    }

    auto& log = getSelf().getLogger();
    log.info("Converting {} (Java client: {})", name, jar.empty() ? "not found" : pathUtf8(jar));
    auto           t0 = std::chrono::steady_clock::now();
    ConvertOptions opt;
    opt.pack         = src;
    opt.vanillaJar   = jar;
    opt.bedrockPacks = fs::current_path() / "data" / "resource_packs";
    opt.stateMap     = state;
    opt.outModels    = p.models;
    opt.outPack      = p.resourcePack;
    opt.name         = name;
    opt.keyTag       = hash.substr(0, 6); // tag derived from the pack name
    opt.packTitle    = "Java: " + stemOf(name.starts_with("@") ? name.substr(1) : name);
    opt.packUuid     = p.uuid;
    opt.moduleUuid   = uuidFromHex(hash, 8);
    opt.textureMap   = mTextureMap.empty() ? nullptr : &mTextureMap;
    opt.packOptions  = options;
    fs::create_directories(cache, ec);
    auto r = convertPack(opt);
    if (!r.ok) {
        p.error = r.error;
        return p;
    }
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    log.info("Converted ({} ms)", ms);
    log.info(
        " - models: {} Java blocks ({} unchanged and left as Bedrock), {} Bedrock blocks, {} states, {} textures",
        r.javaBlocks,
        r.skipped,
        r.bedrockBlocks,
        r.states,
        r.textures
    );
    log.info(" - texture-only overrides: {} Bedrock textures", r.overridden);
    size_t shown = 0, multipart = 0, rotated = 0;
    for (auto& n : r.notes) {
        if (n.starts_with("multipart")) {
            ++multipart;
            continue;
        }
        if (n.starts_with("rotated element")) {
            ++rotated;
            continue;
        }
        if (++shown <= 20) log.info(" - {}", n);
    }
    if (multipart || rotated)
        log.info(" - left as Bedrock: {} multipart blocks (fences, walls etc.), {} models with rotated elements", multipart, rotated);
    std::ofstream(cache / "stamp.txt", std::ios::binary) << makeStamp(); // recompute: a settings file may have been created
    p.ok = true;
    return p;
}

void Kiln::clearModels() {
    std::shared_ptr<ModelSet const> previous;
    {
        std::lock_guard lock(mModelsMutex);
        if (!mModels) return;
        previous = std::move(mModels);
        mGeneration.fetch_add(1, std::memory_order_release);
    }
    getSelf().getLogger().info("The Java pack was removed; returning to Bedrock rendering");
}

void Kiln::selectFromStack(ResourcePackManager const& mgr) {
    auto prepared = packs();
    if (prepared.empty()) { clearModels(); return; }
    struct Layer {
        std::string uuid;
        Prepared const* java = nullptr;
        std::vector<std::string> nativeClaims;
        std::string fingerprint;
    };
    std::vector<Layer> layers;
    std::vector<std::string> manifests, modelOwners;
    auto collectResource = [](PackInstance const& instance, char const* path, std::vector<std::string>& providers) {
        std::string bytes;
        if (instance.getResource(Core::Path(path), bytes) && !bytes.empty())
            providers.push_back(sha1Hex(bytes));
    };
    // Use the stack composed by the game instead of concatenating global and level stacks ourselves.
    mgr.iteratePacks([&](PackInstance const& instance) {
        auto const* identity = identityOf(&*instance.mPack.get());
        if (!identity) return;
        Layer layer;
        layer.uuid = identity->mId.get().asString();
        layer.fingerprint = layer.uuid + ":" + std::to_string((int)instance.mSubpackIndex)
            + ":" + std::to_string((int)instance.mRevision);
        for (auto const& p : prepared)
            if (p.uuid == layer.uuid) { layer.java = &p; break; }
        json definitions;
        if (layer.java) {
            layer.fingerprint += ":" + fileStamp(layer.java->models);
        } else {
            std::string text;
            if (instance.getResource(Core::Path("blocks.json"), text)) {
                definitions = json::parse(text, nullptr, false, true);
                layer.fingerprint += ":" + sha1Hex(text);
            }
        }
        if (definitions.is_object())
            for (auto const& [name, value] : definitions.items()) {
                if (!value.is_object()) continue;
                if (value.contains("textures") || value.contains("carried_textures")
                    || value.contains("geometry") || value.contains("blockshape"))
                    layer.nativeClaims.push_back(name);
            }
        collectResource(instance, "manifest.json", manifests);
        collectResource(instance, "jpb/model-owner.json", modelOwners);
        layers.push_back(std::move(layer));
    });
    // debugging: on each reload, log the order returned by the game and the internal state (to track packs staying after removal)
    {
        std::string line;
        for (auto const& l : layers) line += (l.java ? "[Java]" : "[other]") + l.uuid.substr(0, 8) + " ";
        auto stackIds = [&](ResourcePackStack const* st) {
            std::string out;
            if (!st) return std::string("none");
            for (auto const& inst : st->mStack.get())
                if (auto const* id = identityOf(&*inst.mPack.get())) out += id->mId.get().asString().substr(0, 8) + " ";
            return out;
        };
        getSelf().getLogger().info(
            "debug stack order {}| global {}| level {}| pending restack {} initializing {}",
            line, stackIds(mgr.mGlobalStack.get()), stackIds(mgr.mLevelStack.get()),
            (bool)mgr.mPendingRestack, (bool)mgr.mInitializing
        );
    }
    if (std::none_of(layers.begin(), layers.end(), [](Layer const& layer) { return layer.java != nullptr; })) {
        clearModels();
        return;
    }

    auto probe = [&](char const* path, std::vector<std::string> const& providers) {
        if (providers.size() < 2) return PackOrder::Unknown;
        std::string bytes;
        if (!mgr.load(ResourceLocation(Core::Path(path)), bytes) || bytes.empty()) return PackOrder::Unknown;
        return inferResourceOrder(providers, sha1Hex(bytes));
    };
    // Engine stacks can include built-in layers with no readable manifest.
    // Compare the resolved bytes with the first/last actual providers.
    auto order = layers.size() == 1 ? PackOrder::LowToHigh : combinePackOrderEvidence({
        probe("manifest.json", manifests), probe("jpb/model-owner.json", modelOwners),
    });
    if (order == PackOrder::Unknown) {
        logOnce("stack-order", "Cannot determine resource pack priority; Java model replacement is on hold");
        clearModels();
        return;
    }
    if (order == PackOrder::HighToLow) std::reverse(layers.begin(), layers.end());
    std::vector<ModelInput> chosen;
    std::vector<std::vector<std::string>> claims;
    std::string key;
    for (size_t i = 0; i < layers.size(); ++i) {
        auto const& layer = layers[i];
        key += layer.fingerprint + "|";
        claims.push_back(layer.nativeClaims);
        if (!layer.java) continue;
        // If the same Java pack is in both the level and global stacks, only the upper position is used.
        std::erase_if(chosen, [&](auto const& p) { return p.path == layer.java->models; });
        chosen.push_back({layer.java->models, layer.java->name, i});
    }
    if (chosen.empty()) { clearModels(); return; }
    {
        std::lock_guard lock(mModelsMutex);
        if (mModels && mStackKey == key) return;
    }
    if (loadModels(chosen, nativeBlockLayers(claims))) {
        std::lock_guard lock(mModelsMutex);
        mStackKey = std::move(key);
    }
}

bool Kiln::enable() {
    auto dir = getSelf().getDataDir();
    std::filesystem::create_directories(dir);
    std::filesystem::create_directories(packsDir());
    loadConfig(dir / "config.json");

    prepareTextureMap();
    // Convert every Java pack in the packs folder into Bedrock resource packs (before the game looks for packs)
    auto                  dev = devPacksDir();
    std::set<std::string> folders;
    std::vector<Prepared> ready;
    for (auto& name : listPacks()) {
        auto p = prepare(name);
        if (!p.ok) {
            getSelf().getLogger().error("Cannot use {}: {}", name, p.error);
            continue;
        }
        auto        folder = kPackPrefix + p.uuid.substr(0, 18);
        std::string error;
        if (!replaceOwnFolder(p.resourcePack, dev / folder, error)) {
            getSelf().getLogger().error("{}", error);
            continue;
        }
        folders.insert(folder);
        ready.push_back(std::move(p));
    }
    // Clean up packs removed from the packs folder (only folders this mod created)
    std::error_code ec;
    for (auto& e : fs::directory_iterator(dev, ec)) {
        auto n = pathUtf8(e.path().filename());
        if ((n == "JavaPackBridge" || n.starts_with(kPackPrefix) || n.starts_with(kOldPackPrefix)) && !folders.count(n)
            && fs::exists(e.path() / "jpb_generated.txt", ec)) {
            fs::remove_all(e.path(), ec);
            getSelf().getLogger().info("Removed an unused resource pack: {}", n);
        }
    }
    {
        std::lock_guard lock(mPacksMutex);
        mPacks = std::move(ready);
    }
    if (packs().empty())
        getSelf().getLogger().warn("Put Java resource packs (zip) into {}", pathUtf8(packsDir()));

    JpbTessellateInWorldHook::hook();
    JpbTessellateBlockInWorldHook::hook();
    JpbVertexHook::hook();
    JpbReloadTexturesHook::hook();
    JpbInitBlocksHook::hook();
    JpbPistonRenderHook::hook();
    JpbNoteEventHook::hook();
    JpbAppendBlockHook::hook();
    JpbGuiBlockHook::hook();
    JpbItemRenderHook::hook();
    JpbGuiItemNewHook::hook();
    JpbGuiItemChunkHook::hook();
    JpbHandRenderItemHook::hook();
    JpbItemIconHook::hook();
    JpbHandRenderCallHook::hook();
    JpbCanTessellateBlockItemHook::hook();
    JpbCircuitEvaluateHook::hook();
    JpbGetForBlockHook::hook();
    installPackSwitch();
    installPackPanel({
        [this](std::string const& uuid) {
            auto prepared = packs();
            return std::any_of(prepared.begin(), prepared.end(), [&](Prepared const& p) {
                return p.ok && std::equal(p.uuid.begin(), p.uuid.end(), uuid.begin(), uuid.end(), [](char a, char b) {
                    return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
                });
            });
        },
        packsDir(),
    });
    getSelf().getLogger().info(
        "Enabled. Activate the packs starting with \"Java:\" under Settings -> Global Resources, or press F6 in a world"
    );
    return true;
}

bool Kiln::disable() {
    uninstallPackPanel();
    uninstallPackSwitch();
    JpbTessellateInWorldHook::unhook();
    JpbTessellateBlockInWorldHook::unhook();
    JpbVertexHook::unhook();
    JpbReloadTexturesHook::unhook();
    JpbInitBlocksHook::unhook();
    JpbPistonRenderHook::unhook();
    JpbNoteEventHook::unhook();
    JpbAppendBlockHook::unhook();
    JpbGuiBlockHook::unhook();
    JpbItemRenderHook::unhook();
    JpbGuiItemNewHook::unhook();
    JpbGuiItemChunkHook::unhook();
    JpbHandRenderItemHook::unhook();
    JpbItemIconHook::unhook();
    JpbHandRenderCallHook::unhook();
    JpbCanTessellateBlockItemHook::unhook();
    JpbCircuitEvaluateHook::unhook();
    JpbGetForBlockHook::unhook();
    {
        std::lock_guard lock(gShapeMutex);
        // Restore the changed render settings only when the mod is stopped while the game keeps running.
        // During shutdown (called from the ClientInstance destructor) BlockGraphics and BlockType may already be freed and
        // writing to them crashes. Do not rely on the status alone; also check the registry still holds the same BlockType
        bool alive = ll::getGamingStatus() == ll::GamingStatus::Running;
        for (auto const& [t, name] : gTypeNames) {
            if (!alive) break;
            auto live = BlockType::tryGetFromRegistry(HashedString(name));
            alive     = live && std::addressof(*live) == t;
        }
        if (alive) {
            for (auto& [g, shape] : gShapeChanged) g->mBlockShape = shape;
            for (auto& [g, layer] : gLayerChanged) g->mRenderLayer = layer;
            for (auto& [t, v] : gTypeLayerChanged) t->mRenderLayer = v.first, t->mRenderLayerCanRenderAsOpaque = v.second;
        }
        getSelf().getLogger().info(
            "Disable: render settings {} (status={})", alive ? "restored" : "left untouched (shutting down)",
            static_cast<int>(ll::getGamingStatus())
        );
        gShapeChanged.clear();
        gLayerChanged.clear();
        gTypeLayerChanged.clear();
        gTypeNames.clear();
        gItemCopies.clear();
    }
    return true;
}

} // namespace jpb

LL_REGISTER_MOD(jpb::Kiln, jpb::Kiln::getInstance());

// ------------------------------------------------------------------ C API (include/kiln_api.h)

extern "C" {
__declspec(dllexport) int kiln_api_version() { return 1; }

__declspec(dllexport) int kiln_enabled() { return jpb::Kiln::getInstance().config().enabled ? 1 : 0; }

__declspec(dllexport) int kiln_active_packs(char* buf, int size) {
    auto packs = jpb::Kiln::getInstance().currentPack();
    if (buf && size > 0) {
        auto n = std::min<size_t>(packs.size(), size_t(size - 1));
        std::memcpy(buf, packs.data(), n);
        buf[n] = '\0';
    }
    return (int)packs.size();
}

__declspec(dllexport) int kiln_draws_block(char const* bedrockName) {
    if (!bedrockName) return 0;
    auto set = jpb::Kiln::getInstance().currentSet();
    return set && set->bedrock.contains(bedrockName) ? 1 : 0;
}

__declspec(dllexport) int kiln_request_reload() {
    if (jpb::resourceReloadBusy()) return 0;
    jpb::requestResourceReload();
    return 1;
}

__declspec(dllexport) int kiln_reload_busy() { return jpb::resourceReloadBusy() ? 1 : 0; }
}
