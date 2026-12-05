#include "mod/PackSwitch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <fstream>
#include <mutex>
#include <regex>
#include <shared_mutex>
#include <sstream>

#include "ll/api/memory/Hook.h"
#include "ll/api/mod/NativeMod.h"
#include "ll/api/service/TargetedBedrock.h"
#include "mc/client/components/ClientSkin.h"
#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/game/MinecraftGame.h"
#include "mc/client/persona/ClientSkinInfoData.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/block/BlockGraphics.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/MinecraftGameplayGraphicsResources.h"
#include "mc/client/renderer/MinecraftGraphics.h"
#include "mc/client/renderer/texture/TextureAtlas.h"
#include "mc/client/renderer/texture/TextureAtlasResourceCallbacks.h"
#include "mc/deps/core/resource/PackOrigin.h"
#include "mc/deps/core/resource/PackType.h"
#include "mc/deps/core/resource/ResourcePackStackType.h"
#include "mc/deps/core_graphics/ImageBuffer.h"
#include "mc/deps/core_graphics/TextureSetImageContainer.h"
#include "mc/deps/ecs/gamerefs_entity/GameRefsEntity.h"
#include "mc/deps/json/Value.h"
#include "mc/resources/IResourcePackRepository.h"
#include "mc/resources/Pack.h"
#include "mc/resources/PackInstance.h"
#include "mc/resources/ResourcePack.h"
#include "mc/resources/ResourcePackLoader.h"
#include "mc/resources/ResourcePackManager.h"
#include "mc/resources/ResourcePackStack.h"
#include "mc/scripting/modules/PackManifest.h"
#include "mc/client/multiplayer/ClientLevel.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/storage/Experiments.h"
#include "mc/world/level/storage/LevelData.h"

namespace jpb {
namespace {

std::mutex            gMutex;
std::string           gStatus;
std::filesystem::path gStackFile;
bool                  gInstalled = false;
std::atomic<bool>     gRequested{false};
// 0 idle, 1 waiting for the terrain atlas, 2 atlas built
std::atomic<int>      gStage{0};
int                   gWaited = 0; // frames in the current stage (main thread)
std::atomic<void (*)()> gFrameCallback{nullptr};
std::chrono::steady_clock::time_point gSkinStart;
int                   gSkinPass = 0; // 1..2 while skin refresh passes are due

ll::io::Logger& logger() { return ll::mod::NativeMod::current()->getLogger(); }

// The game's log is written lazily and is lost when the game is killed. Each step of a switch is
// also appended to data/packswitch.log and flushed at once; the file starts over past 256 KiB.
void trace(std::string const& text) {
    static std::mutex m;
    std::lock_guard   lock(m);
    auto const        now  = std::chrono::system_clock::now();
    auto const        ms   = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 100000000;
    auto const        file = ll::mod::NativeMod::current()->getDataDir() / "packswitch.log";
    std::error_code   ec;
    auto const        size = std::filesystem::file_size(file, ec);
    auto const        mode = !ec && size > 256 * 1024 ? std::ios::trunc : std::ios::app;
    if (std::ofstream out(file, std::ios::binary | mode); out) out << ms << " " << text << std::endl;
}

void setStatus(std::string text) {
    std::lock_guard lock(gMutex);
    gStatus = std::move(text);
}

std::string lower(std::string text) {
    for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

PackManifest const* manifestOf(ResourcePack const& pack) {
    auto& impl = pack.mImpl.get();
    if (!impl) return nullptr;
    auto& inner = impl->mPack.get();
    return inner ? inner->mManifest.get() : nullptr;
}

std::filesystem::path packFolder(PackManifest const& manifest) {
    std::string path = manifest.mLocation->mPath->value;
    return std::filesystem::path(std::u8string(path.begin(), path.end()));
}

std::string displayName(PackManifest const& manifest) {
    std::string name = *manifest.mName;
    if (name.empty() || name.starts_with("pack.")) { // a localization key: use the folder name
        auto folder = packFolder(manifest).filename().u8string();
        if (!folder.empty()) name.assign(folder.begin(), folder.end());
    }
    return name;
}

std::string serialise(std::vector<GlobalPack> const& packs) {
    std::string out = "[\n";
    for (size_t i = 0; i < packs.size(); ++i) {
        auto const& p = packs[i];
        out += std::format(
            "\t{{\n\t\t\"pack_id\" : \"{}\",\n\t\t\"version\" : [ {}, {}, {} ]{}\n\t}}{}\n", p.id, p.version[0],
            p.version[1], p.version[2], p.subpack.empty() ? std::string{} : std::format(",\n\t\t\"subpack\" : \"{}\"", p.subpack),
            i + 1 < packs.size() ? "," : ""
        );
    }
    return out + "]\n";
}

// Player skins keep their textures through a reload, but the entity definitions are read again and
// the skin's geometry and render setup go with the old ones, so the player turns invisible.
// Marking each skin uninitialized makes the game set it up again.
int refreshSkins(ClientInstance& client) {
    int   count  = 0;
    auto* player = client.getLocalPlayer();
    auto* set    = player ? player->getEntityContext().getRegistry().storage(entt::type_hash<ClientSkin>::value()) : nullptr;
    if (!set) return 0;
    for (auto const entity : *set) {
        auto* skin = static_cast<ClientSkin*>(set->value(entity));
        if (!skin) continue;
        ++count;
        reinterpret_cast<ClientSkinInfoData*>(std::addressof(skin->mSkinInfoData))->mIsDirty = true;
        skin->mInitialized = false;
    }
    return count;
}

// The game rebuilds the terrain atlas when the reload runs. Wrap its "finished" callback to know when.
LL_TYPE_INSTANCE_HOOK(
    JpbCreateAtlasHook,
    ll::memory::HookPriority::Normal,
    TextureAtlas,
    &TextureAtlas::_createAtlas,
    TextureAtlasResourceCallbacks,
    Json::Value const&                                                                  root,
    std::function<void(TextureAtlasStatus const&)>                                      status,
    std::function<void()> const                                                         finished,
    std::shared_ptr<mce::TextureGroup>                                                  group,
    cg::MipMapSupport const                                                             mip,
    ResourcePackManager&                                                                packs,
    std::shared_ptr<cg::ImageBuffer>                                                    outFinal,
    std::shared_ptr<std::unordered_map<ResourceLocation, cg::TextureSetImageContainer>> outSources
) {
    bool terrain = false;
    std::string name;
    try {
        name    = root["texture_name"].asString("");
        terrain = group && name == "atlas.terrain";
    } catch (...) {}
    if (gStage.load() != 0) trace("createAtlas " + name + " stage=" + std::to_string(gStage.load()));
    if (!terrain || gStage.load(std::memory_order_acquire) != 1)
        return origin(root, std::move(status), finished, std::move(group), mip, packs, std::move(outFinal), std::move(outSources));
    std::function<void()> const done = [finished] {
        if (finished) finished();
        trace("terrain atlas finished");
        int expected = 1;
        gStage.compare_exchange_strong(expected, 2, std::memory_order_acq_rel);
    };
    return origin(root, std::move(status), done, std::move(group), mip, packs, std::move(outFinal), std::move(outSources));
}

// The reload replaces the block lighting config, but the level renderer only holds a weak pointer to the old one
// and has no way to take the new one: torches and other light sources then stop lighting the terrain until the
// world is loaded again. Holding the old config keeps the renderer's lighting working (Java packs do not change it).
// Every config a renderer may still point at is kept; one small object per reload.
std::vector<std::shared_ptr<RuntimeLocalLightingConfig const>> gKeptLighting;

void keepRendererLighting(ClientInstance& client) {
    auto graphics = client.getMinecraftGraphics();
    std::weak_ptr<RuntimeLocalLightingConfig const> lighting =
        graphics->mMinecraftGameplayGraphicsResources->mRuntimeLocalLightingConfig;
    if (auto current = lighting.lock()) {
        if (std::ranges::find(gKeptLighting, current) == gKeptLighting.end()) gKeptLighting.push_back(std::move(current));
        trace("lighting config kept");
    }
}

LL_TYPE_INSTANCE_HOOK(JpbEndFrameHook, ll::memory::HookPriority::Normal, MinecraftGame, &MinecraftGame::endFrame, void) {
    origin();
    tickWatchedBlocks();
    if (auto callback = gFrameCallback.load()) callback();
    int const stage = gStage.load(std::memory_order_acquire);
    gWaited         = stage == 0 ? 0 : gWaited + 1;
    if (stage != 0 && gWaited % 60 == 0) trace("waiting: stage=" + std::to_string(stage) + " frames=" + std::to_string(gWaited));
    if (stage == 1 && gWaited > 60 * 30) {
        gStage.store(0, std::memory_order_release);
        logger().warn("Resource reload: the terrain atlas was not rebuilt; giving up");
        trace("timeout waiting for the terrain atlas");
        setStatus("reload-timeout");
    }
    if (stage == 2 && gWaited > 3) { // a few frames after the atlas, as the textures settle
        gStage.store(0, std::memory_order_release);
        try {
            auto  client = ll::service::getClientInstance();
            auto* level  = client ? client->getLevel() : nullptr;
            trace(std::string("stage 2: reloading block textures, level=") + (level ? "yes" : "no"));
            if (level) {
                // With a world open the game does not look block textures up again by itself.
                auto const& experiments = static_cast<Experiments const&>(*level->getLevelData().mExperiments);
                BlockGraphics::reloadBlockTextures(getResourcePackManager(), experiments);
                trace("block textures reloaded");
                if (auto* renderer = client->getLevelRenderer()) {
                    renderer->rebuildAllRenderChunkGeometry();
                }
                trace("chunks marked for rebuild");
                gSkinStart = std::chrono::steady_clock::now();
                gSkinPass  = 1;
            }
            logger().info("Resource reload finished");
            setStatus("reload-done");
        } catch (std::exception const& e) {
            logger().error("Resource reload: reloading block textures failed: {}", e.what());
            setStatus("reload-failed");
        }
    }
    // Two passes, 2 s and 6 s after the reload: entity definitions finish loading after the atlas.
    if (gSkinPass >= 1 && gSkinPass <= 2
        && std::chrono::steady_clock::now() - gSkinStart > std::chrono::seconds(gSkinPass == 1 ? 2 : 6)) {
        ++gSkinPass;
        try {
            if (auto client = ll::service::getClientInstance()) refreshSkins(*client);
        } catch (...) {}
    }
    if (!gRequested.exchange(false) || stage != 0) return;
    try {
        logger().info("Resource reload requested (in game: {})", isInGame());
        setStatus("reload-running");
        gStage.store(1, std::memory_order_release);
        gWaited = 0;
        // The listener notification (onActiveResourcePacksChanged) does nothing with a world open;
        // this is the routine behind it.
        if (auto client = ll::service::getClientInstance(); client && client->getLevel()) keepRendererLighting(*client);
        trace("calling _onActiveResourcePacksChanged");
        _onActiveResourcePacksChanged(getResourcePackManager(), true);
        trace("_onActiveResourcePacksChanged returned");
        // Without a world the game does not build the terrain atlas now (it does when a world loads), so there is
        // nothing to wait for: the new stack is used from the next world on.
        if (auto client = ll::service::getClientInstance(); !client || !client->getLevel()) {
            gStage.store(0, std::memory_order_release);
            logger().info("Resource reload finished (no world open)");
            setStatus("reload-done");
        }
    } catch (std::exception const& e) {
        gStage.store(0, std::memory_order_release);
        logger().error("Resource reload failed to start: {}", e.what());
        setStatus("reload-failed");
    }
}

} // namespace

GlobalPackList readGlobalPacks(std::function<bool(std::string const&)> const& isJava) {
    GlobalPackList out;
    auto           client = ll::service::getClientInstance();
    if (!client) {
        out.error = "no-client";
        return out;
    }
    auto& repo = client->getMinecraftGame().getResourcePackRepository();
    // The file the game records the global stack in, next to custom_skins.
    std::string skins = repo.getCustomSkinDirectoryPath().value;
    while (!skins.empty() && (skins.back() == '/' || skins.back() == '\\')) skins.pop_back();
    {
        std::lock_guard lock(gMutex);
        gStackFile = std::filesystem::path(std::u8string(skins.begin(), skins.end())).parent_path() / "minecraftpe"
                   / "global_resource_packs.json";
    }
    std::ifstream     in(gStackFile, std::ios::binary);
    std::stringstream text;
    if (in) text << in.rdbuf();
    auto const content = text.str();

    std::regex const object(R"(\{[^{}]*\})");
    std::regex const idRe(R"re("pack_id"\s*:\s*"([^"]+)")re");
    std::regex const verRe(R"re("version"\s*:\s*\[\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*\])re");
    std::regex const subRe(R"re("subpack"\s*:\s*"([^"]*)")re");
    for (auto it = std::sregex_iterator(content.begin(), content.end(), object); it != std::sregex_iterator(); ++it) {
        std::string const item = it->str();
        std::smatch       m;
        if (!std::regex_search(item, m, idRe)) continue;
        GlobalPack p;
        p.id = lower(m[1].str());
        if (std::regex_search(item, m, verRe))
            for (int k = 0; k < 3; ++k) p.version[k] = std::stoi(m[k + 1].str());
        if (std::regex_search(item, m, subRe)) p.subpack = m[1].str();
        p.name = p.id;
        out.active.push_back(std::move(p));
    }

    for (auto* pack : repo.getPacksByType(PackType::Resources)) {
        if (!pack) continue;
        auto const* m = manifestOf(*pack);
        if (!m || m->mIsHidden) continue;
        auto const origin = PackOrigin(m->mPackOrigin);
        if (origin != PackOrigin::User && origin != PackOrigin::Dev) continue;
        GlobalPack p;
        p.id          = lower(m->mIdentity->mId->asString());
        auto const& v = *m->mIdentity->mVersion;
        p.version[0]  = v.mMajor;
        p.version[1]  = v.mMinor;
        p.version[2]  = v.mPatch;
        p.name        = displayName(*m);
        p.description = *m->mDescription;
        p.java        = isJava(p.id);
        if (auto icon = packFolder(*m) / "pack_icon.png"; std::filesystem::exists(icon)) p.icon = icon;
        auto active = std::find_if(out.active.begin(), out.active.end(), [&](GlobalPack const& a) { return a.id == p.id; });
        if (active != out.active.end()) {
            active->name        = p.name;
            active->description = p.description;
            active->icon        = p.icon;
            active->java        = p.java;
        } else if (std::none_of(out.inactive.begin(), out.inactive.end(), [&](GlobalPack const& a) { return a.id == p.id; }))
            out.inactive.push_back(std::move(p));
    }
    std::sort(out.inactive.begin(), out.inactive.end(), [](GlobalPack const& a, GlobalPack const& b) { return a.name < b.name; });
    return out;
}

std::string applyGlobalPacks(std::vector<GlobalPack> const& active) {
    if (resourceReloadBusy()) return "busy";
    auto client = ll::service::getClientInstance();
    if (!client) return "no-client";
    auto&       game = client->getMinecraftGame();
    auto&       repo = game.getResourcePackRepository();
    auto&       mgr  = game.getResourcePackManager();
    auto const  json = serialise(active);
    Bedrock::NotNullNonOwnerPtr<IResourcePackRepository const> repoPtr{Bedrock::NonOwnerPointer<IResourcePackRepository const>(repo)};
    auto stack = ResourcePackStack::deserialize(json, repoPtr, std::nullopt);
    if (!stack) return "stack";
    bool const set = mgr.setStack(std::move(stack), ResourcePackStackType::Global);
    logger().info("Pack switch: setStack returned {} ({} pack(s))", set, active.size());
    trace("apply: setStack=" + std::to_string(set) + " packs=" + std::to_string(active.size()));
    try { // the local server keeps a global stack of its own (a world composes from it)
        auto& server = game.getServerResourcePackManager();
        if (&server != &mgr)
            if (auto forServer = ResourcePackStack::deserialize(json, repoPtr, std::nullopt))
                server.setStack(std::move(forServer), ResourcePackStackType::Global);
    } catch (...) {
        logger().warn("Pack switch: could not set the server's global stack");
    }
    // In a world the loader keeps serving the full stack it composed when the world loaded, and
    // _composeFullStack does not touch it. Compose the full stack the game's own way into a fresh
    // stack and swap its packs into the one the loader serves.
    try {
        auto  composed = ResourcePackStack::deserialize("[]", repoPtr, std::nullopt);
        auto* served   = reinterpret_cast<std::unique_ptr<ResourcePackStack>*>(
            std::addressof(static_cast<ResourcePackLoader&>(mgr).mUnkf914db)
        );
        if (composed && *served && mgr.mGlobalStack.get() && mgr.mLevelStack.get()) {
            int const r = mgr.composeFullStack(*composed, *mgr.mGlobalStack, *mgr.mLevelStack);
            trace("apply: composeFullStack=" + std::to_string(r) + " composed=" + std::to_string(composed->mStack->size())
                  + " served=" + std::to_string((*served)->mStack->size()));
            if (!composed->mStack->empty()) {
                std::unique_lock lock(*mgr.mFullStackAccess);
                (*served)->mStack->swap(*composed->mStack);
                trace("apply: served stack replaced");
            }
        }
    } catch (std::exception const& e) {
        logger().error("Pack switch: replacing the served stack failed: {}", e.what());
    }
    // Keep the choice for the next start, as the settings screen would.
    std::filesystem::path file;
    {
        std::lock_guard lock(gMutex);
        file = gStackFile;
    }
    if (!file.empty()) {
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        out << json;
        if (!out) logger().warn("Pack switch: could not save {}", file.string());
    }
    requestResourceReload();
    return {};
}

void requestResourceReload() {
    setStatus("reload-queued");
    gRequested.store(true);
}

bool resourceReloadBusy() { return gRequested.load() || gStage.load() != 0; }

std::string resourceReloadStatus() {
    std::lock_guard lock(gMutex);
    return gStatus;
}

void debugTrace(std::string const& text) { trace(text); }

void setFrameCallback(void (*callback)()) { gFrameCallback = callback; }

void installPackSwitch() {
    if (gInstalled) return;
    JpbCreateAtlasHook::hook();
    JpbEndFrameHook::hook();
    gInstalled = true;
}

void uninstallPackSwitch() {
    if (!gInstalled) return;
    JpbEndFrameHook::unhook();
    JpbCreateAtlasHook::unhook();
    gInstalled = false;
}

} // namespace jpb
