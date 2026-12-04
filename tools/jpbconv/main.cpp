// jpbconv <pack> <out> <Java jar> <Bedrock data/resource_packs> <state map>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <string_view>

#include "mod/Converter.h"

namespace fs = std::filesystem;

int wmain(int argc, wchar_t** argv) {
    if (argc < 6) {
        std::puts("jpbconv <pack> <out> <jar or -> <bedrock resource_packs> <blockstate_mappings.json> [lower packs, bottom to top]");
        return 2;
    }
    fs::path pack = argv[1], out = argv[2], jar = argv[3], bedrock = argv[4], states = argv[5];
    if (jar == L"-") jar.clear();
    auto     t0 = std::chrono::steady_clock::now();
    std::vector<std::string> notes;
    jpb::TextureMap          map;
    auto                     mapFile = out / "texture_map.json";
    auto stamp = jpb::textureMapInputStamp(jar, bedrock);
    if (!jpb::loadTextureMap(mapFile, stamp, map)) {
        map = jpb::buildTextureMap(jar, bedrock, notes);
        jpb::saveTextureMap(mapFile, stamp, map);
    }
    auto t1 = std::chrono::steady_clock::now();
    jpb::ConvertOptions opt;
    opt.pack         = pack;
    opt.vanillaJar   = jar;
    opt.bedrockPacks = bedrock;
    opt.stateMap     = states;
    opt.outModels    = out / "models.json";
    opt.outPack      = out / "resource_pack";
    opt.name         = jpb::pathUtf8(pack.filename());
    opt.keyTag       = jpb::sha1Hex(opt.name).substr(0, 6);
    opt.packTitle    = "Java: test";
    opt.packUuid     = jpb::uuidFromHex(jpb::sha1Hex("test"), 0);
    opt.moduleUuid   = jpb::uuidFromHex(jpb::sha1Hex("test"), 8);
    opt.textureMap   = &map;
    opt.packOptions  = out / "options.json";
    for (int i = 6; i < argc; ++i) {
        fs::path lower = argv[i];
        auto settings = lower;
        settings += ".options.json";
        opt.lowerPacks.push_back({std::move(lower), fs::exists(settings) ? settings : fs::path{}});
    }
    auto r           = jpb::convertPack(opt);
    auto t2          = std::chrono::steady_clock::now();
    using ms         = std::chrono::milliseconds;
    std::printf("texture map: %zu entries (%lld ms) / conversion (%lld ms)\n", map.size(),
        (long long)std::chrono::duration_cast<ms>(t1 - t0).count(), (long long)std::chrono::duration_cast<ms>(t2 - t1).count());
    if (!r.ok) {
        std::printf("failed: %s\n", r.error.c_str());
        return 1;
    }
    std::printf("models: %zu Java blocks (%zu unchanged), %zu Bedrock blocks, %zu states, %zu textures\n", r.javaBlocks, r.skipped,
        r.bedrockBlocks, r.states, r.textures);
    std::printf("texture-only overrides: %zu\n", r.overridden);
    for (auto& n : notes) std::printf("%s\n", n.c_str());
    size_t shown = 0;
    for (auto& n : r.notes)
        if (++shown <= 40) std::printf(" - %s\n", n.c_str());
    if (r.notes.size() > 40) std::printf(" ...and %zu more\n", r.notes.size() - 40);
    return 0;
}
