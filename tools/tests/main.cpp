#include "mod/Converter.h"
#include "mod/PackPriority.h"
#include "mod/JavaFaceUv.h"
#include "mod/JavaModelRandom.h"
#include "mod/ModelSurface.h"
#include "mod/SensorPower.h"
#include "mod/Ctm.h"
#include "mod/ItemRules.h"
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <miniz.h>
#include <nlohmann/json.hpp>
#include <stb_image_write.h>
#include <stb_image.h>

namespace fs = std::filesystem;
using json = nlohmann::json;

void check(bool ok, char const* message) {
    if (!ok) throw std::runtime_error(message);
}
void write(fs::path const& path, std::string const& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
json read(fs::path const& path) {
    std::ifstream in(path);
    return json::parse(in);
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) {
        std::cerr << "jpbtests <new scratch directory>\n";
        return 2;
    }
    try {
        fs::path root = argv[1];
        jpb::SensorPower sensor;
        int worldA = 0, worldB = 0;
        sensor.remember(&worldA, 0, -4, -60, -13, 12);
        check(sensor.get(&worldA, 0, -4, -60, -13, true) == 12, "sensor activation must select its output model");
        check(sensor.get(&worldA, 0, -4, -60, -13, false) == 0, "inactive/cooldown sensor must not emit remembered output");
        check(sensor.get(&worldA, 1, -4, -60, -13, true) == 0, "sensor output must not cross dimensions");
        check(sensor.get(&worldB, 0, -4, -60, -13, true) == 0, "sensor output must not cross worlds");
        sensor.remember(&worldB, 0, -4, -60, -13, 99);
        check(sensor.get(&worldB, 0, -4, -60, -13, true) == 15, "sensor strength must be clamped");
        // Shapes of the piston arm (which really referenced out of range) and of a plate extending outside the block.
        for (auto bounds : {std::array<float, 6>{-0.25f, 0.375f, 0.375f, 0.75f, 0.625f, 0.625f},
                            std::array<float, 6>{0.5f, 0.0f, 0.0f, 1.5f, 0.0f, 1.0f}}) {
            std::array<float, 3> lo{bounds[0], bounds[1], bounds[2]}, hi{bounds[3], bounds[4], bounds[5]};
            for (int face = 0; face < 6; ++face)
                for (int corner = 0; corner < 8; ++corner) {
                    std::array<float, 3> point;
                    for (int a = 0; a < 3; ++a) point[a] = (corner & (1 << a)) ? hi[a] : lo[a];
                    for (auto uv : {std::array<float, 4>{0, 0, 16, 16}, std::array<float, 4>{16, 16, 0, 0}}) {
                        auto mapped = jpb::javaFaceUv(face, point, lo, hi, uv, {0.25f, 0.5f, 0.28125f, 0.53125f});
                        check(mapped[0] >= 0.25f && mapped[0] <= 0.28125f
                            && mapped[1] >= 0.5f && mapped[1] <= 0.53125f,
                            "Java UV must stay in its atlas tile for reversed UV and out-of-block bounds");
                    }
                }
        }
        auto north = jpb::javaFaceUv(2, {0, 1, 0}, {0, 0, 0}, {1, 1, 1}, {0, 0, 16, 16}, {0, 0, 1, 1});
        check(north[0] == 1 && north[1] == 0, "north face orientation must match Java");
        check(!fs::exists(root), "scratch directory must not already exist");
        auto folder = root / "stamp";
        write(folder / "a", "a");
        write(folder / "b", "b");
        auto newest = fs::file_time_type::clock::now();
        fs::last_write_time(folder / "b", newest);
        fs::last_write_time(folder / "a", newest - std::chrono::hours(4));
        auto before = jpb::fileStamp(folder);
        fs::last_write_time(folder / "a", newest - std::chrono::hours(3));
        auto after = jpb::fileStamp(folder);
        check(before != after, "editing a non-newest file must invalidate the cache");
        check(after == jpb::fileStamp(folder), "unchanged input must keep its stamp");
        fs::rename(folder / "a", folder / "renamed");
        check(after != jpb::fileStamp(folder), "renaming a file must invalidate the cache");
        auto file = folder / "b";
        auto fileStamp = jpb::fileStamp(file);
        auto folderStamp = jpb::fileStamp(folder);
        auto timestamp = fs::last_write_time(file);
        write(file, "c");
        fs::last_write_time(file, timestamp);
        check(jpb::fileStamp(file) != fileStamp && jpb::fileStamp(folder) != folderStamp,
            "same-size replacement with preserved timestamps must invalidate file and folder caches");
        auto bedrockInputs = root / "stamp-bedrock";
        auto atlas = bedrockInputs / "vanilla/textures/terrain_texture.json";
        write(atlas, "a");
        auto mapStamp = jpb::textureMapInputStamp(file, bedrockInputs);
        timestamp = fs::last_write_time(atlas);
        write(atlas, "b");
        fs::last_write_time(atlas, timestamp);
        check(jpb::textureMapInputStamp(file, bedrockInputs) != mapStamp,
            "same-path Bedrock atlas updates must invalidate cached texture maps");
        mapStamp = jpb::textureMapInputStamp(file, bedrockInputs);
        write(bedrockInputs / "custom/textures/terrain_texture.json", "c");
        check(jpb::textureMapInputStamp(file, bedrockInputs) == mapStamp,
            "unrelated packs must not invalidate the vanilla texture map");

        auto pack = root / "pack";
        auto assets = pack / "assets/minecraft";
        json states = json::object();
        int color = 0;
        for (auto const* name : {"stone", "dirt"}) {
            auto texture = color++ == 0 ? "block/a/b" : "block/a_b";
            write(assets / "blockstates" / (std::string(name) + ".json"),
                json{{"variants", {{"", {{"model", std::string("block/") + name}}}}}}.dump());
            json element = {{"from", {0, 0, 0}}, {"to", {16, 16, 16}},
                {"faces", {{"east", {{"texture", texture}}}}}};
            write(assets / "models/block" / (std::string(name) + ".json"),
                json{{"elements", json::array({element})}}.dump());
            auto png = assets / "textures" / (std::string(texture) + ".png");
            fs::create_directories(png.parent_path());
            unsigned char pixels[16 * 16 * 4];
            for (int i = 0; i < 16 * 16; ++i) {
                pixels[i*4] = color == 1 ? 255 : 0;
                pixels[i*4+1] = 0;
                pixels[i*4+2] = color == 1 ? 0 : 255;
                pixels[i*4+3] = 255;
            }
            check(stbi_write_png(png.string().c_str(), 16, 16, 4, pixels, 64) != 0, "write fixture PNG");
            states[std::string("minecraft:") + name + "[]"] = std::string("minecraft:") + name + "[]";
        }
        write(assets / "blockstates/bad.json", R"({"variants":{"":{"model":"block/bad"}}})");
        write(assets / "models/block/bad.json", R"({"elements":[{"from":[0],"to":[16,16,16]}]})");
        states["minecraft:bad[]"] = "minecraft:bad[]";
        write(root / "states.json", states.dump());
        jpb::ConvertOptions options;
        options.pack = pack;
        options.stateMap = root / "states.json";
        options.outPack = root / "result/resource_pack";
        options.outModels = root / "result/models.json";
        options.keyTag = "test";
        options.name = "regression";
        options.packUuid = jpb::uuidFromHex(jpb::sha1Hex("regression"), 0);
        options.moduleUuid = jpb::uuidFromHex(jpb::sha1Hex("regression"), 8);
        auto result = jpb::convertPack(options);
        check(result.ok, "a malformed block must not abort the pack conversion");
        check(result.bedrockBlocks == 2, "both valid blocks must survive");
        bool diagnostic = false;
        for (auto const& note : result.notes) diagnostic |= note.find("minecraft:bad") != std::string::npos;
        check(diagnostic, "malformed block must produce an identifiable diagnostic");
        auto terrain = read(options.outPack / "textures/terrain_texture.json");
        check(terrain["texture_data"].size() == 2, "distinct texture paths must retain distinct atlas entries");
        auto models = read(options.outModels);
        auto first = models["variants"][0][0]["elements"][0]["faces"]["east"]["tex"];
        auto second = models["variants"][1][0]["elements"][0]["faces"]["east"]["tex"];
        check(first != second, "model faces must reference different textures");
        check(jpb::inferPackOrder({"native", "java"}, "native") == jpb::PackOrder::HighToLow,
            "engine winner at the front must reverse the traversal");
        check(jpb::inferPackOrder({"native", "java"}, "java") == jpb::PackOrder::LowToHigh,
            "engine winner at the back must retain the traversal");
        check(jpb::inferPackOrder({"native", "java"}, "") == jpb::PackOrder::Unknown,
            "missing provenance must not guess priority");
        using Order = jpb::PackOrder;
        check(jpb::inferPackOrder({"builtin", "native", "java"}, "native") == Order::Unknown
            && jpb::inferResourceOrder({"native", "java"}, "native") == Order::HighToLow,
            "a layer without the probe file must not mask the first provider");
        check(jpb::inferResourceOrder({"manifest"}, "manifest") == Order::Unknown
            && jpb::inferResourceOrder({"same", "same"}, "same") == Order::Unknown,
            "single-provider and duplicate reader results do not establish direction");
        check(jpb::combinePackOrderEvidence({Order::Unknown, Order::LowToHigh}) == Order::LowToHigh
            && jpb::combinePackOrderEvidence({Order::HighToLow, Order::LowToHigh}) == Order::Unknown,
            "independent resource lookups must not override contradictory order evidence");
        auto native = jpb::nativeBlockLayers({{"minecraft:stone"}, {}, {"stone", "dirt"}, {}});
        check(native.at("minecraft:stone") == 2 && native.at("minecraft:dirt") == 2,
            "native claims must use the highest layer and normalize the namespace");
        check(!jpb::acceptsJavaState(1, false, native.at("minecraft:stone"), false),
            "higher native block definition must mask a lower Java state");
        check(jpb::acceptsJavaState(3, false, native.at("minecraft:stone"), false)
            && !jpb::acceptsJavaState(3, true, native.at("minecraft:stone"), false),
            "higher Java can replace the states it authored without masking native fallback for other states");
        check(!jpb::acceptsJavaState(3, true, std::nullopt, true)
            && jpb::acceptsJavaState(3, false, std::nullopt, true)
            && jpb::acceptsJavaState(3, true, std::nullopt, false),
            "a lower authored state survives a higher inherited state, while a higher authored state wins");

        // Use the upper Bedrock image through the shared atlas key instead of pinning Java's own key.
        write(root / "bedrock/vanilla/textures/terrain_texture.json",
            R"({"texture_data":{"native_stone":{"textures":"textures/blocks/a_b"}}})");
        jpb::TextureMap map{{"textures/blocks/a_b", {"block/a_b"}}};
        options.textureMap = &map;
        options.bedrockPacks = root / "bedrock";
        options.outPack = root / "mixed/resource_pack";
        options.outModels = root / "mixed/models.json";
        auto mixed = jpb::convertPack(options);
        check(mixed.ok && mixed.overridden == 1, "mapped Java image must be exported to the native path");
        auto mixedModels = read(options.outModels);
        bool boundNative = false;
        for (auto const& variant : mixedModels["variants"])
            for (auto const& model : variant)
                for (auto const& element : model["elements"])
                    for (auto const& face : element["faces"])
                        boundNative |= face["tex"] == "native_stone";
        check(boundNative, "canonical textures must reference the native atlas key");
        check(fs::exists(options.outPack / "textures/blocks/a_b.png"), "native texture override must exist");
        check(read(options.outPack / "jpb/model-owner.json")["uuid"] == options.packUuid,
            "priority probe must identify the generated pack");
        auto ownImage = assets / "textures/block/a_b.png";
        auto baseImage = root / "vanilla/assets/minecraft/textures/block/a_b.png";
        fs::create_directories(baseImage.parent_path());
        fs::copy_file(ownImage, baseImage);
        fs::rename(ownImage, ownImage.string() + ".unused");
        options.textureMap = nullptr;
        options.vanillaJar = root / "vanilla";
        options.outPack = root / "inherited/resource_pack";
        options.outModels = root / "inherited/models.json";
        auto inherited = jpb::convertPack(options);
        check(inherited.ok, "inherited texture fixture must convert");
        auto inheritedModels = read(options.outModels);
        bool inheritsNative = false;
        for (auto const& variant : inheritedModels["variants"])
            for (auto const& model : variant)
                for (auto const& element : model["elements"])
                    for (auto const& face : element["faces"])
                        inheritsNative |= face["tex"] == "native_stone";
        check(inheritsNative, "unmodified Java vanilla images must inherit the native texture");
        json targetVariants = json::object();
        for (int power = 0; power <= 15; ++power) {
            auto name = "block/target_" + std::to_string(power);
            targetVariants["power=" + std::to_string(power)] = {{"model",name}};
            write(assets / "models" / (name + ".json"),
                json{{"elements",json::array({{{"from",{0,0,0}}, {"to",{16,power+1,16}},
                    {"faces",{{"east",{{"texture","block/a_b"}}}}}}})}}.dump());
        }
        write(assets / "blockstates/target.json",json{{"variants",targetVariants}}.dump());
        write(root / "target-states.json", R"({"minecraft:target":"minecraft:target[power=0]"})");
        options.stateMap = root / "target-states.json";
        options.outPack = root / "target/resource_pack";
        options.outModels = root / "target/models.json";
        auto targetResult = jpb::convertPack(options);
        check(targetResult.ok && targetResult.states == 16, "target must convert all sixteen output strengths");
        auto target = read(options.outModels)["bedrock"]["minecraft:target"];
        for (int power = 0; power <= 15; ++power)
            check(target.contains("jpb_power=" + std::to_string(power)), "target strength variant must remain addressable");
        check(target["jpb_power=0"] != target["jpb_power=15"], "powered target model must differ from idle model");
        auto dust = root / "dust-pack";
        write(dust / "assets/minecraft/blockstates/redstone_wire.json",
            R"({"variants":{"":{"model":"block/dust"}}})");
        write(dust / "assets/minecraft/models/block/dust.json", R"({"elements":[
            {"from":[0,0,0],"to":[16,1,16],"faces":{"up":{"texture":"block/dust"}}}
        ]})");
        auto dustTexture = dust / "assets/minecraft/textures/block/dust.png";
        fs::create_directories(dustTexture.parent_path());
        fs::copy_file(baseImage, dustTexture);
        auto dustOptions = options;
        dustOptions.pack = dust;
        dustOptions.stateMap = root / "dust-states.json";
        dustOptions.outPack = root / "dust/resource_pack";
        dustOptions.outModels = root / "dust/models.json";
        write(dustOptions.stateMap, R"({"minecraft:redstone_wire":"minecraft:redstone_wire"})");
        auto dustResult = jpb::convertPack(dustOptions);
        check(dustResult.ok && dustResult.states == 1 && dustResult.textures == 1,
            "Java redstone geometry must keep its own atlas texture");
        for (auto const* texture : {"redstone_dust_cross.png", "redstone_dust_line.png"})
            check(!fs::exists(dustOptions.outPack / "textures/blocks" / texture),
                "a Java model must not emit a transparent override for Bedrock redstone dust");
        std::cout << "PASS: Java redstone model leaves the Bedrock fallback textures available\n";
        write(pack / "pack.mcmeta", R"({"pack":{"description":"Root metadata"},"overlays":{"entries":[
            {"directory":"legacy","formats":{"min_inclusive":18,"max_inclusive":64}},
            {"directory":"modern","min_format":75,"max_format":75,"formats":[75,75]},
            {"directory":"minor","min_format":[75,1],"max_format":[75,2],"formats":[75,75]},
            {"directory":"future","min_format":76,"max_format":76,"formats":[76,76]}
        ]}})");
        for (auto [name, height] : {std::pair{"legacy", 5}, {"modern", 7}, {"minor", 9}, {"future", 11}}) {
            auto layer = pack / name / "assets/minecraft";
            write(layer / "blockstates/overlay_test.json", R"({"variants":{"":{"model":"block/overlay_test"}}})");
            write(layer / "models/block/overlay_test.json",
                json{{"elements",json::array({{{"from",{0,0,0}}, {"to",{16,height,16}},
                    {"faces",{{"east",{{"texture","block/a_b"}}}}}}})}}.dump());
        }
        write(pack / "minor/pack.mcmeta", R"({"pack":{"description":"Ignored overlay metadata"}})");
        fs::create_directories(pack / "minor/assets/minecraft/textures/block");
        fs::copy_file(baseImage, pack / "minor/assets/minecraft/textures/block/a_b.png");
        options.textureMap = &map;
        options.stateMap = root / "overlay-states.json";
        write(options.stateMap, R"({"minecraft:stone":"minecraft:overlay_test"})");
        options.outPack = root / "overlay/resource_pack";
        options.outModels = root / "overlay/models.json";
        for (auto [metadata,height] : {
                 std::pair{R"({"pack_version":{"resource":64}})",5},
                 {R"({"pack_version":{"resource_major":75,"resource_minor":0}})",7},
                 {R"({"pack_version":{"resource_major":75,"resource_minor":1}})",9},
                 {R"({"pack_version":{"resource_major":75,"resource_minor":3}})",7}}) {
            write(options.vanillaJar / "version.json",metadata);
            auto overlay = jpb::convertPack(options);
            check(overlay.ok && overlay.states == 1, "active overlay-only blockstate must be discovered");
            auto overlayModel = read(options.outModels);
            check(overlayModel["variants"][0][0]["elements"][0]["to"][1] == height,
                "only matching overlays apply and later entries take precedence");
            check(overlay.overridden == (height == 9 ? 1 : 0),
                "overlay textures must participate in native texture replacement");
            auto description = read(options.outPack / "manifest.json")["header"]["description"].get<std::string>();
            check(description.starts_with("Root metadata\n"),
                "overlay metadata must not replace the root metadata");
        }
        std::cout << "PASS: Java overlay version boundaries, precedence, new models and native textures\n";
        write(assets / "blockstates/partial_variant.json", R"({"variants":{
            "axis=x":{"model":"block/missing"},
            "axis=y":{"model":"block/target_0"},
            "axis=z":[{"model":"block/target_0","weight":2},{"model":"block/missing"}]
        }})");
        write(assets / "blockstates/partial_multipart.json", R"({"multipart":[
            {"apply":{"model":"block/target_0"}},
            {"when":{"axis":"x"},"apply":{"model":"block/missing"}}
        ]})");
        options.stateMap = root / "partial-states.json";
        write(options.stateMap, R"({
            "minecraft:partial_variant[axis=x]":"minecraft:partial_variant[axis=x]",
            "minecraft:partial_variant[axis=y]":"minecraft:partial_variant[axis=y]",
            "minecraft:partial_variant[axis=z]":"minecraft:partial_variant[axis=z]",
            "minecraft:partial_multipart[axis=x]":"minecraft:partial_multipart[axis=x]",
            "minecraft:partial_multipart[axis=y]":"minecraft:partial_multipart[axis=y]"
        })");
        options.outPack = root / "partial/resource_pack";
        options.outModels = root / "partial/models.json";
        auto partial = jpb::convertPack(options);
        check(partial.ok && partial.states == 2, "invalid components must only reject the states that require them");
        auto partialStates = read(options.outModels)["bedrock"];
        check(partialStates["minecraft:partial_variant"].contains("axis=y"), "valid variant must survive a missing sibling");
        check(!partialStates["minecraft:partial_variant"].contains("axis=z"), "incomplete weighted variant must fall back");
        check(partialStates["minecraft:partial_multipart"].contains("axis=y"), "unmatched broken part must not reject a valid state");
        check(!partialStates["minecraft:partial_multipart"].contains("axis=x"), "matched broken part must not produce incomplete geometry");
        check(std::any_of(partial.notes.begin(), partial.notes.end(), [](auto const& note) {
            return note.find("minecraft:block/missing") != std::string::npos;
        }), "missing model diagnostics must identify the resource");
        std::cout << "PASS: broken variants and multipart models affect only the states that use them\n";
        std::vector<unsigned char> strip(16 * 48 * 4, 255);
        auto stripPath = assets / "textures/block/timed.png";
        check(stbi_write_png(stripPath.string().c_str(), 16, 48, 4, strip.data(), 64) != 0, "write animation fixture");
        write(assets / "textures/block/timed.png.mcmeta",
            R"({"animation":{"frametime":2,"frames":[{"index":2,"time":6},0,{"index":1,"time":4},9]}})");
        write(assets / "blockstates/timed.json", R"({"variants":{"":{"model":"block/timed"}}})");
        write(assets / "models/block/timed.json", R"({"elements":[{"from":[0,0,0],"to":[16,16,16],
            "faces":{"east":{"texture":"block/timed"},"west":{"texture":"block/timed","rotation":90}}}]})");
        options.stateMap = root / "animation-states.json";
        write(options.stateMap, R"({"minecraft:stone":"minecraft:timed"})");
        options.outPack = root / "animation/resource_pack";
        options.outModels = root / "animation/models.json";
        auto animation = jpb::convertPack(options);
        check(animation.ok && animation.states == 1, "timed animation fixture must convert");
        auto flipbooks = read(options.outPack / "textures/flipbook_textures.json");
        check(flipbooks.size() == 2, "original and rotated tiles must both animate");
        for (auto const& flipbook : flipbooks) {
            check(flipbook["ticks_per_frame"] == 2, "Bedrock tick interval must preserve Java durations");
            check(flipbook["frames"] == json::array({2,2,2,0,1,1}),
                "timed animation must preserve frame order and holds and drop invalid indices");
        }
        std::cout << "PASS: timed Java frames preserve order and duration for both atlas orientations\n";
        auto irregular = options;
        irregular.stateMap = root / "irregular-states.json";
        irregular.outPack = root / "irregular/resource_pack";
        irregular.outModels = root / "irregular/models.json";
        write(irregular.stateMap, R"({"minecraft:stone":"minecraft:irregular"})");
        write(assets / "blockstates/irregular.json", R"({"variants":{"":{"model":"block/irregular"}}})");
        write(assets / "models/block/irregular.json", R"({"elements":[{"from":[0,0,0],"to":[16,16,16],
            "faces":{"up":{"texture":"block/irregular"}}}]})");
        auto irregularPng = assets / "textures/block/irregular.png";
        unsigned char endpoints[]{255,0,0,255, 0,0,255,0};
        check(stbi_write_png(irregularPng.string().c_str(),1,2,4,endpoints,4) != 0, "write interpolation fixture");
        write(assets / "textures/block/irregular.png.mcmeta",
            R"({"animation":{"interpolate":true,"frames":[{"index":0,"time":2},{"index":1,"time":4}]}})");
        check(jpb::convertPack(irregular).states == 1, "variable-duration animation must convert");
        auto irregularFlip = read(irregular.outPack / "textures/flipbook_textures.json")[0];
        check(irregularFlip["ticks_per_frame"] == 2 && irregularFlip["blend_frames"] == true
            && irregularFlip["frames"] == json::array({0,1,2}), "the bridge must keep interpolation and total duration");
        auto outImage = irregular.outPack / (irregularFlip["flipbook_texture"].get<std::string>() + ".png");
        int iw=0, ih=0, ich=0;
        auto ipx = stbi_load(outImage.string().c_str(), &iw, &ih, &ich, 4);
        bool sampleOk = ipx && iw == 1 && ih == 3 && ipx[8] == 128 && ipx[9] == 0 && ipx[10] == 128 && ipx[11] == 128;
        stbi_image_free(ipx);
        check(sampleOk, "the intermediate frame must blend RGBA through the loop boundary");
        auto irregularModel = read(irregular.outModels);
        check(irregularModel["variants"][0][0]["elements"][0]["faces"]["up"]["blend"] == true,
            "animated alpha must select the translucent rendering stage");
        std::cout << "PASS: variable-duration Java interpolation keeps cadence and intermediate RGBA\n";
        auto nativeAnimation = options;
        nativeAnimation.pack = root / "texture-only";
        nativeAnimation.bedrockPacks = root / "animation-native-packs";
        nativeAnimation.stateMap = root / "texture-only-states.json";
        nativeAnimation.outPack = root / "texture-only-result/resource_pack";
        nativeAnimation.outModels = root / "texture-only-result/models.json";
        write(nativeAnimation.stateMap, "{}");
        auto nativeTexture = nativeAnimation.bedrockPacks / "vanilla/textures";
        write(nativeTexture / "terrain_texture.json", R"({"texture_data":{
            "animated":{"textures":["textures/blocks/static","textures/blocks/animated"]},
            "alias":{"textures":"textures/blocks/animated"},
            "base_only":{"textures":"textures/blocks/base_only"}
        }})");
        write(nativeTexture / "flipbook_textures.json", R"([{
            "atlas_tile":"animated","atlas_index":1,"atlas_tile_variant":1,
            "flipbook_texture":"textures/blocks/animated","replicate":2,"ticks_per_frame":10
        }])");
        auto textureOnly = nativeAnimation.pack / "assets/minecraft/textures/block";
        fs::create_directories(textureOnly);
        fs::copy_file(stripPath, textureOnly / "animated.png");
        write(textureOnly / "animated.png.mcmeta",
            R"({"animation":{"frametime":2,"frames":[{"index":2,"time":6},0,{"index":1,"time":4}]}})");
        auto vanillaTexture = nativeAnimation.vanillaJar / "assets/minecraft/textures/block";
        fs::copy_file(stripPath, vanillaTexture / "base_only.png");
        write(textureOnly / "base_only.png.mcmeta", R"({"animation":{"frametime":9,"frames":[2,0]}})");
        jpb::TextureMap animationPaths{
            {"textures/blocks/animated", {"block/animated"}}, {"textures/blocks/base_only", {"block/base_only"}}
        };
        nativeAnimation.textureMap = &animationPaths;
        auto nativeAnimationResult = jpb::convertPack(nativeAnimation);
        check(nativeAnimationResult.ok && nativeAnimationResult.states == 0 && nativeAnimationResult.overridden == 2,
            "texture-only packs must export animated overrides, including metadata-only changes");
        auto nativeFlip = read(nativeAnimation.outPack / "textures/flipbook_textures.json");
        check(nativeFlip.size() == 3, "the replacement must animate every matching terrain tile");
        check(nativeFlip[0]["atlas_tile"] == "alias" && nativeFlip[0]["frames"] == json::array({2,2,2,0,1,1})
            && nativeFlip[1]["atlas_tile"] == "animated" && nativeFlip[1]["atlas_index"] == 1
            && nativeFlip[1]["atlas_tile_variant"] == 1 && nativeFlip[1]["replicate"] == 2
            && nativeFlip[1]["ticks_per_frame"] == 2 && nativeFlip[1]["frames"] == nativeFlip[0]["frames"],
            "native playback must use Java timing and preserve Bedrock variant and replication");
        check(nativeFlip[2]["atlas_tile"] == "base_only" && nativeFlip[2]["ticks_per_frame"] == 9
            && nativeFlip[2]["frames"] == json::array({2,0}), "metadata-only playback must use the selected vanilla image");
        std::cout << "PASS: texture-only animations retain native tiles, variants, replication and Java timing\n";
        auto upper = root / "upper";
        auto upperAssets = upper / "assets/minecraft";
        auto upperTexture = upperAssets / "textures/block/timed.png";
        fs::create_directories(upperTexture.parent_path());
        fs::copy_file(baseImage, upperTexture);
        // A model in the upper pack inherits geometry from a lower pack.
        write(upperAssets / "models/block/timed.json",
            R"({"parent":"block/timed_parent","textures":{"surface":"block/timed"}})");
        auto lowerModel = read(assets / "models/block/timed.json");
        for (auto& face : lowerModel["elements"][0]["faces"].items())
            face.value()["texture"] = "#surface";
        write(assets / "models/block/timed_parent.json", lowerModel.dump());
        auto stacked = options;
        stacked.pack = upper;
        stacked.lowerPacks = {{pack, {}}};
        stacked.outPack = root / "stacked/resource_pack";
        stacked.outModels = root / "stacked/models.json";
        auto stackResult = jpb::convertPack(stacked);
        check(stackResult.ok && stackResult.states == 1, "lower blockstate and parent must resolve in the shared stack");
        auto stackModels = read(stacked.outModels);
        auto stackTerrain = read(stacked.outPack / "textures/terrain_texture.json");
        auto tile = stackModels["variants"][0][0]["elements"][0]["faces"]["east"]["tex"].get<std::string>();
        auto texture = stackTerrain["texture_data"][tile]["textures"].get<std::string>();
        std::ifstream image(stacked.outPack / (texture + ".png"), std::ios::binary);
        std::ifstream original(upperTexture, std::ios::binary);
        check(image && original && std::string(std::istreambuf_iterator<char>(image), {})
            == std::string(std::istreambuf_iterator<char>(original), {}), "lower model must use upper image");
        check(!fs::exists(stacked.outPack / "textures/flipbook_textures.json"),
            "a higher image must not inherit lower image metadata");
        // A distinct upper model can still reference a lower image, using upper metadata.
        lowerModel["textures"]["surface"] = "block/lower_strip";
        write(upperAssets / "models/block/timed.json", lowerModel.dump());
        fs::copy_file(stripPath, assets / "textures/block/lower_strip.png");
        write(upperAssets / "textures/block/lower_strip.png.mcmeta", R"({"animation":{"frametime":5}})");
        stacked.outPack = root / "metadata-stack/resource_pack";
        stacked.outModels = root / "metadata-stack/models.json";
        check(jpb::convertPack(stacked).states == 1, "upper model must resolve the lower image");
        auto metadataStack = read(stacked.outPack / "textures/flipbook_textures.json");
        check(metadataStack.size() == 2 && metadataStack[0]["ticks_per_frame"] == 5
            && metadataStack[1]["ticks_per_frame"] == 5, "metadata above the selected image must apply");
        std::cout << "PASS: Java stack combines blockstates, model inheritance, textures and metadata by priority\n";
        auto filteredTop = root / "filtered-top";
        auto filteredBottom = root / "filtered-bottom";
        auto topAssets = filteredTop / "assets/minecraft";
        auto bottomAssets = filteredBottom / "assets/minecraft";
        write(filteredTop / "pack.mcmeta", R"json({"filter":{"block":[
            {"namespace":"mine","path":"blockstates/(removed|replaced)"},
            {"namespace":"unused","path":"textures/block/filtered_strip[.]png[.]mcmeta$"},
            {"namespace":"minecraft","path":"textures/block/filtered_image[.]png$"}
        ]}})json");
        for (auto const* name : {"removed", "replaced", "filtered_animation"})
            write(bottomAssets / "blockstates" / (std::string(name) + ".json"),
                R"({"variants":{"":{"model":"block/filtered_parent"}}})");
        write(topAssets / "blockstates/replaced.json", R"({"variants":{"":{"model":"block/filtered_parent"}}})");
        auto filteredModel = lowerModel;
        filteredModel["textures"]["surface"] = "block/filtered_strip";
        write(bottomAssets / "models/block/filtered_parent.json", filteredModel.dump());
        fs::create_directories(bottomAssets / "textures/block");
        fs::copy_file(stripPath, bottomAssets / "textures/block/filtered_strip.png");
        fs::copy_file(baseImage, bottomAssets / "textures/block/filtered_image.png");
        write(bottomAssets / "textures/block/filtered_strip.png.mcmeta", R"({"animation":{"frametime":3}})");
        auto filtered = stacked;
        filtered.pack = filteredTop;
        filtered.lowerPacks = {{filteredBottom, {}}};
        filtered.stateMap = root / "filtered-states.json";
        filtered.outPack = root / "filter/resource_pack";
        filtered.outModels = root / "filter/models.json";
        auto filterMap = jpb::TextureMap{{"textures/blocks/filtered_image", {"block/filtered_image"}}};
        filtered.textureMap = &filterMap;
        write(filtered.stateMap, R"({
            "minecraft:removed":"minecraft:removed",
            "minecraft:replaced":"minecraft:replaced",
            "minecraft:filtered_animation":"minecraft:filtered_animation"
        })");
        auto filterResult = jpb::convertPack(filtered);
        auto filterModels = read(filtered.outModels)["bedrock"];
        check(filterResult.ok && filterResult.states == 2 && !filterModels.contains("minecraft:removed")
            && filterModels.contains("minecraft:replaced"), "filters must hide lower blockstates and retain their own replacements");
        check(filterResult.textures == 2 && !fs::exists(filtered.outPack / "textures/flipbook_textures.json"),
            "a metadata-only filter must keep the image and block animation metadata");
        check(filterResult.overridden == 0 && !fs::exists(filtered.outPack / "textures/blocks/filtered_image.png"),
            "a filtered image must not reappear as a Bedrock override");
        std::cout << "PASS: Java pack filters respect regex lookup, same-pack replacements and metadata-only masks\n";


        for (auto [frameWidth,frameHeight,side] : {std::array{16,16,16}, std::array{6,4,12}}) {
            int sourceWidth = frameWidth * 2, sourceHeight = frameHeight * 2;
            std::vector<unsigned char> grid(sourceWidth * sourceHeight * 4, 255);
            for (int y = 0; y < sourceHeight; ++y)
                for (int x = 0; x < sourceWidth; ++x) {
                    int offset = (y * sourceWidth + x) * 4;
                    grid[offset] = 30 * (2 * (y / frameHeight) + x / frameWidth);
                    grid[offset + 1] = static_cast<unsigned char>(x % frameWidth);
                    grid[offset + 2] = static_cast<unsigned char>(y % frameHeight);
                }
            check(stbi_write_png(stripPath.string().c_str(), sourceWidth, sourceHeight, 4, grid.data(), sourceWidth * 4) != 0,
                "write grid animation fixture");
            write(assets / "textures/block/timed.png.mcmeta", json{{"animation",
                {{"width",frameWidth},{"height",frameHeight},{"frames",{3,0,2,1}}}}}.dump());
            auto gridAnimation = jpb::convertPack(options);
            check(gridAnimation.ok && gridAnimation.states == 1, "grid animation must convert");
            flipbooks = read(options.outPack / "textures/flipbook_textures.json");
            check(flipbooks.size() == 2, "grid must animate in each atlas orientation");
            for (auto const& flipbook : flipbooks) {
                check(flipbook["frames"] == json::array({3,0,2,1}), "frame sequence uses Java row-major indices");
                auto path = flipbook["flipbook_texture"].get<std::string>();
                std::ifstream file(options.outPack / (path + ".png"), std::ios::binary);
                std::string bytes{std::istreambuf_iterator<char>(file), {}};
                int w = 0, h = 0, channels = 0;
                std::unique_ptr<unsigned char, decltype(&stbi_image_free)> pixels(
                    stbi_load_from_memory(reinterpret_cast<unsigned char const*>(bytes.data()), int(bytes.size()), &w, &h, &channels, 4),
                    stbi_image_free);
                check(pixels && w == side && h == 4 * side, "Bedrock flipbook must use a vertical strip");
                bool rotated = path.ends_with("_r90");
                for (int frame = 0; frame < 4; ++frame)
                    for (int y = 0; y < side; ++y)
                        for (int x = 0; x < side; ++x) {
                            auto* pixel = pixels.get() + ((frame * side + y) * side + x) * 4;
                            int sourceX = (rotated ? y : x) * frameWidth / side;
                            int sourceY = rotated ? frameHeight - 1 - x * frameHeight / side : y * frameHeight / side;
                            check(pixel[0] == 30 * frame && pixel[1] == sourceX && pixel[2] == sourceY,
                                "frame must preserve all source pixel boundaries after rotation and scaling");
                        }
            }
        }
        std::cout << "PASS: square and rectangular Java grids preserve all pixels in rotated Bedrock strips\n";
        options.stateMap = root / "planes-states.json";
        write(options.stateMap, R"({"minecraft:stone":"minecraft:planes"})");
        options.outPack = root / "planes/resource_pack";
        options.outModels = root / "planes/models.json";
        write(assets / "blockstates/planes.json", R"({"variants":{"":{"model":"block/planes"}}})");
        fs::copy_file(baseImage, assets / "textures/block/plate.png");
        auto plate = [](float x0, float x1, float height, char const* neighbor) {
            return json{{"from",{x0,height,0}},{"to",{x1,height,16}},
                {"faces",{{"up",{{"texture","block/plate"},{"cullface",neighbor}}}}}};
        };
        for (auto const& second : {plate(4,16,8,"up"), plate(4,16,8,"north"),
                                   plate(4,17,8,"up"), plate(4,16,8.00025f,"up")}) {
            write(assets / "models/block/planes.json", json{{"elements",json::array({plate(0,12,8,"up"), second})}}.dump());
            check(jpb::convertPack(options).states == 1, "fixture planes must convert");
            auto elements = read(options.outModels)["variants"][0][0]["elements"];
            bool compatible = second["to"][0] == 16 && second["to"][1] == 8 && second["faces"]["up"]["cullface"] == "up";
            check(elements.size() == (compatible ? 1 : 2), "only overlapping planes with compatible geometry and culling may merge");
            check(elements[0]["faces"]["up"]["cull"] == "up", "merged face must retain its culling rule");
        }
        std::cout << "PASS: combining overlapping planes preserves culling, overhangs and distinct heights\n";
        write(assets / "blockstates/negation.json", R"({"multipart":[
            {"apply":{"model":"block/target_0"}},
            {"when":{"AND":[{"axis":"!x|y"},{"OR":[{"enabled":true},{"power":3}]}]},"apply":{"model":"block/target_1"}},
            {"when":{"unknown":"!x"},"apply":{"model":"block/target_2"}},
            {"when":{"AND":true},"apply":{"model":"block/target_3"}}
        ]})");
        options.stateMap = root / "negation-states.json";
        write(options.stateMap, R"({
            "minecraft:negation[axis=x]":"minecraft:negation[axis=x,enabled=true,power=0]",
            "minecraft:negation[axis=y]":"minecraft:negation[axis=y,enabled=true,power=0]",
            "minecraft:negation[axis=z]":"minecraft:negation[axis=z,enabled=false,power=3]",
            "minecraft:negation":"minecraft:negation[axis=z,enabled=false,power=0]"
        })");
        options.outPack = root / "negation/resource_pack";
        options.outModels = root / "negation/models.json";
        for (int format : {46,55}) {
            write(options.vanillaJar / "version.json", json{{"pack_version",{{"resource",format}}}}.dump());
            check(jpb::convertPack(options).states == 4, "negation fixture must convert all states");
            auto model = read(options.outModels);
            auto elementCount = [&](char const* key) {
                int variant = model["bedrock"]["minecraft:negation"][key].get<int>();
                return model["variants"][variant][0]["elements"].size();
            };
            check(elementCount("axis=x") == 1 && elementCount("axis=y") == (format == 55 ? 2 : 1),
                "term and list negation must follow the Java resource format");
            check(elementCount("axis=z") == 2 && elementCount("") == 1,
                "nested AND/OR must combine boolean and numeric properties");
        }
        std::cout << "PASS: legacy multipart negation, per-term negation and nested logical predicates\n";
        std::vector<unsigned char> mask(16 * 16 * 4, 255);
        mask[(5 * 16 + 11) * 4 + 3] = 0;
        auto masked = assets / "textures/block/masked_crop.png";
        check(stbi_write_png(masked.string().c_str(), 16, 16, 4, mask.data(), 64) != 0, "write UV lock mask");
        write(assets / "models/block/rotate_z.json", R"({"elements":[{"from":[2,3,4],"to":[6,8,10],"faces":{
            "up":{"texture":"block/masked_crop","uv":[1,2,8,12],"cullface":"north"},
            "north":{"texture":"block/plate","uv":[1,2,8,12],"cullface":"north"},
            "south":{"texture":"block/plate","uv":[1,2,8,12],"rotation":90},
            "down":{"texture":"block/plate","uv":[8,12,1,2]}
        }}]})");
        write(assets / "blockstates/rotate_z.json", R"({"variants":{
            "axis=x":{"model":"block/rotate_z","z":90},
            "axis=y":{"model":"block/rotate_z","z":90,"uvlock":true},
            "axis=z":{"model":"block/rotate_z","x":90,"y":90,"z":90}
        }})");
        options.stateMap = root / "rotation-states.json";
        write(options.stateMap, R"({
            "minecraft:rotate_z[axis=x]":"minecraft:rotate_z[axis=x]",
            "minecraft:rotate_z[axis=y]":"minecraft:rotate_z[axis=y]",
            "minecraft:rotate_z[axis=z]":"minecraft:rotate_z[axis=z]"
        })");
        options.outPack = root / "rotation/resource_pack";
        options.outModels = root / "rotation/models.json";
        check(jpb::convertPack(options).states == 3, "Z rotation fixture must convert all states");
        auto rotatedModel = read(options.outModels);
        auto elementFor = [&](char const* state) {
            int index = rotatedModel["bedrock"]["minecraft:rotate_z"][state].get<int>();
            return rotatedModel["variants"][index][0]["elements"][0];
        };
        auto zOnly = elementFor("axis=x");
        check(zOnly["from"] == json::array({3,10,4}) && zOnly["to"] == json::array({8,14,10}),
            "Z rotates geometry clockwise about block center");
        auto faces = zOnly["faces"];
        check(faces["east"]["uv"] == json::array({4,1,14,8}) && faces["north"]["uv"] == json::array({2,8,12,15}),
            "Z rotates the top and north UVs in the appropriate directions");
        auto locked = elementFor("axis=y")["faces"];
        check(locked["east"]["uv"] == json::array({4,1,14,8}) && locked["north"]["uv"] == json::array({2,8,12,15})
            && locked["east"]["tex"] != faces["east"]["tex"] && locked["north"]["tex"] != faces["north"]["tex"],
            "UV lock rotates the crop around the image center without rotating the image");
        check(locked["south"]["uv"] == json::array({8,4,15,14})
            && locked["south"]["tex"].get<std::string>().ends_with("_r90"),
            "UV lock must preserve an explicit face texture rotation");
        check(locked["west"]["uv"] == json::array({14,8,4,1}), "UV lock must retain reversed UV endpoints");
        check(!faces["east"].value("cutout", false) && locked["east"].value("cutout", false),
            "transparency must come from the new crop selected by UV lock");
        auto allAxes = elementFor("axis=z");
        check(allAxes["from"] == json::array({4,8,2}) && allAxes["to"] == json::array({10,13,6})
            && allAxes["faces"]["down"]["cull"] == "west", "X/Y/Z order must rotate vertices and cull direction consistently");
        std::cout << "PASS: Z rotation preserves geometry, culling and UV orientation after X and Y\n";
        auto eulerModel = read(assets / "models/block/rotate_z.json");
        auto& euler = eulerModel["elements"][0]["rotation"];
        euler = {{"x",22.5},{"y",45},{"z",-30},{"origin",{4,5,6}}};
        write(assets / "models/block/euler.json", eulerModel.dump());
        euler["rescale"] = true;
        write(assets / "models/block/euler_rescale.json", eulerModel.dump());
        euler = {{"z",30},{"origin",{4,5,6}}};
        write(assets / "models/block/euler_one_axis.json", eulerModel.dump());
        write(assets / "blockstates/rotate_z.json", R"({"variants":{
            "axis=x":{"model":"block/euler"},
            "axis=y":{"model":"block/euler_rescale","x":90,"y":90,"z":90},
            "axis=z":{"model":"block/euler_one_axis"}
        }})");
        check(jpb::convertPack(options).states == 3, "Euler rotation fixture must convert all states");
        rotatedModel = read(options.outModels);
        auto checkMatrix = [&](char const* state, std::array<float,9> const& expected, char const* message) {
            auto matrix = elementFor(state)["rotation"]["matrix"].get<std::array<float,9>>();
            for (size_t i = 0; i < matrix.size(); ++i)
                check(std::abs(matrix[i] - expected[i]) < 0.00001f, message);
        };
        // Reference from the Java 1.21.11 rotation order and its JOML matrix.
        checkMatrix("axis=x", {0.6123724f,0.69628453f,0.37441656f,
            -0.35355338f,0.6648041f,-0.65805435f,-0.70710677f,0.27059805f,0.65328145f},
            "Euler rotations must apply X, Y, then Z");
        checkMatrix("axis=y", {0.9927469f,-0.3886314f,-0.99999994f,
            0.99999994f,0.95478797f,0.49999997f,0.5689751f,-0.99999994f,0.8660253f},
            "Rescale must apply in element space and follow the variant axes");
        check(elementFor("axis=y")["rotation"]["origin"] == json::array({6,11,4}),
            "Euler pivot must follow the complete variant rotation");
        checkMatrix("axis=z", {0.8660254f,-0.5f,0,0.5f,0.8660254f,0,0,0,1},
            "Omitted Euler angles must default to zero");
        std::cout << "PASS: Euler element rotation, rescale, and variant-transformed pivot\n";
        std::cout << "PASS: target block conversion retains all signal strength models\n";
        std::cout << "PASS: cache edits, stable stamp, rename, texture collision, malformed model isolation\n";
        std::cout << "PASS: native/Java block priority, unrelated packs, shared atlas binding, priority probe\n";
        std::cout << "PASS: vertex UV projection, reversed UV, out-of-block geometry, Java face orientation\n";
        // Redstone Tweaks places two sculk tendrils on each unrotated Z plane.
        float leftFrom[3]{-1,8,3}, leftTo[3]{7,16,3};
        float rightFrom[3]{9,8,3}, rightTo[3]{17,16,3};
        float edgeFrom[3]{7,8,3}, edgeTo[3]{15,16,3};
        float overlayFrom[3]{5,8,3}, overlayTo[3]{10,16,3};
        check(!jpb::overlapsOnFace(leftFrom,leftTo,rightFrom,rightTo,2)
            && !jpb::overlapsOnFace(leftFrom,leftTo,edgeFrom,edgeTo,2),
            "separate tendrils and shared edges must not receive a surface offset");
        check(jpb::overlapsOnFace(leftFrom,leftTo,overlayFrom,overlayTo,2),
            "a true coplanar overlap must retain its surface offset");
        std::cout << "PASS: separate sculk tendrils keep their intended positions\n";
        write(assets / "blockstates/weighted_multipart.json", R"({"multipart":[
            {"apply":[{"model":"block/weighted_left","weight":2},{"model":"block/weighted_right","weight":3}]},
            {"when":{"axis":"x"},"apply":[{"model":"block/weighted_right","weight":4},{"model":"block/weighted_left","weight":4}]},
            {"apply":{"model":"block/weighted_cap"}}
        ]})");
        for (auto [name, height] : {std::pair{"left", 2}, {"right", 3}, {"cap", 4}})
            write(assets / "models/block" / (std::string("weighted_") + name + ".json"),
                json{{"elements",json::array({{{"from",{0,0,0}},{"to",{16,height,16}},
                    {"faces",{{"up",{{"texture","block/plate"}}}}}}})}}.dump());
        options.stateMap = root / "weighted-states.json";
        write(options.stateMap, R"({
            "minecraft:weighted_multipart[axis=x]":"minecraft:weighted_multipart[axis=x]",
            "minecraft:weighted_multipart[axis=y]":"minecraft:weighted_multipart[axis=y]"
        })");
        options.outPack = root / "weighted/resource_pack";
        options.outModels = root / "weighted/models.json";
        check(jpb::convertPack(options).states == 2, "weighted multipart must survive conversion");
        auto weighted = read(options.outModels);
        auto const& weightedStates = weighted["bedrock"]["minecraft:weighted_multipart"];
        auto const& xParts = weighted["variants"][weightedStates["axis=x"].get<size_t>()]["parts"];
        auto const& yParts = weighted["variants"][weightedStates["axis=y"].get<size_t>()]["parts"];
        check(weighted["version"] == 3 && xParts.size() == 3 && yParts.size() == 2,
            "weighted model and its matching parts must be represented separately");
        check(xParts[0][0]["weight"] == 2 && xParts[0][1]["weight"] == 3
            && xParts[0][0]["elements"][0]["to"][1] == 2 && xParts[0][1]["elements"][0]["to"][1] == 3
            && xParts[1][0]["weight"] == 4 && xParts[2][0]["elements"][0]["to"][1] == 4,
            "all candidate weights and geometry must be retained in selector order");
        // Reference values from Java's position seed and java.util.Random.
        struct RandomFixture { int x, y, z; uint64_t seed, part; uint32_t first, second; };
        for (auto [x,y,z,seed,part,first,second] : {
            RandomFixture{0,64,0,0x285b82ULL,0xf863f6bd6f8fe7ebULL,2,3},
            RandomFixture{483,71,174,0xffffd4cbdfdbdf0aULL,0xd2815f0907bd2eb2ULL,1,1},
            RandomFixture{-30000000,-64,30000000,0xffffdee82b151b9cULL,0x38b26dc288e2ea02ULL,3,4}
        }) {
            check(jpb::javaBlockModelSeed(x,y,z) == seed && jpb::JavaModelRandom(seed).nextLong() == part,
                "multipart seed must match Java across signed coordinates and overflow");
            check(jpb::JavaModelRandom(part).nextIndex(5) == first && jpb::JavaModelRandom(part).nextIndex(8) == second,
                "each weighted multipart selector must restart from the same Java seed");
        }
        std::cout << "PASS: weighted multipart retains all parts and uses Java's position random\n";
        auto topStates = root / "priority-top";
        auto bottomStates = root / "priority-bottom";
        auto statePath = fs::path("assets/minecraft/blockstates");
        write(topStates / statePath / "priority.json", R"({"variants":{"axis=x":{"model":"block/weighted_cap"}}})");
        write(bottomStates / statePath / "priority.json", R"({"variants":{
            "axis=x":{"model":"block/weighted_left"},"axis=y":{"model":"block/weighted_right"},
            "axis=unmapped":{"model":"block/unmapped"}
        }})");
        write(bottomStates / "assets/minecraft/models/block/unmapped.json", R"({"elements":[{
            "from":[0,0,0],"to":[16,16,16],"faces":{"up":{"texture":"block/unused","rotation":90}}
        }]})");
        auto unusedImage = bottomStates / "assets/minecraft/textures/block/unused.png";
        fs::create_directories(unusedImage.parent_path());
        fs::copy_file(baseImage, unusedImage);
        write(options.vanillaJar / statePath / "priority.json",
            R"({"variants":{"axis=z":{"model":"block/vanilla_state"}}})");
        write(options.vanillaJar / "assets/minecraft/models/block/vanilla_state.json",
            read(assets / "models/block/weighted_left.json").dump());
        write(topStates / statePath / "mixed.json", R"({
            "variants":{"axis=x":{"model":"block/weighted_cap"}},
            "multipart":[
                {"when":{"axis":"y"},"apply":{"model":"block/weighted_right"}},
                {"when":{"axis":"x|z"},"apply":{"model":"block/intentionally_empty"}}
            ]
        })");
        write(topStates / "assets/minecraft/models/block/intentionally_empty.json",
            R"({"parent":"block/weighted_left","elements":[]})");
        options.lowerPacks = {{pack, {}}, {bottomStates, {}}};
        options.pack = topStates;
        options.stateMap = root / "layered-state-map.json";
        write(options.stateMap, R"({
            "minecraft:priority[axis=x]":"minecraft:priority[axis=x]",
            "minecraft:priority[axis=y]":"minecraft:priority[axis=y]",
            "minecraft:priority[axis=z]":"minecraft:priority[axis=z]",
            "minecraft:mixed[axis=x]":"minecraft:mixed[axis=x]",
            "minecraft:mixed[axis=y]":"minecraft:mixed[axis=y]",
            "minecraft:mixed[axis=z]":"minecraft:mixed[axis=z]"
        })");
        options.outPack = root / "layered-state/resource_pack";
        options.outModels = root / "layered-state/models.json";
        auto selectedResult = jpb::convertPack(options);
        check(selectedResult.ok && selectedResult.states == 6, "each layer must supply its uncovered states");
        auto selectedAtlas = read(options.outPack / "textures/terrain_texture.json")["texture_data"];
        check(selectedResult.textures == 1 && selectedAtlas.size() == 1
            && selectedAtlas.dump().find("unused") == std::string::npos, "unmapped models must not export rotated atlas textures");
        auto layeredStates = read(options.outModels);
        check(layeredStates["inherited_variants"] == json::array({layeredStates["bedrock"]["minecraft:priority"]["axis=z"]}),
            "only the vanilla definition with vanilla geometry may be marked as inherited");
        auto elementsFor = [&](char const* block, char const* state) {
            auto i = layeredStates["bedrock"][block][state].get<size_t>();
            return layeredStates["variants"][i][0]["elements"];
        };
        check(elementsFor("minecraft:priority", "axis=x")[0]["to"][1] == 4
            && elementsFor("minecraft:priority", "axis=y")[0]["to"][1] == 3
            && elementsFor("minecraft:priority", "axis=z")[0]["to"][1] == 2,
            "upper, lower, and vanilla variants must be chosen independently by state");
        check(elementsFor("minecraft:mixed", "axis=x")[0]["to"][1] == 4
            && elementsFor("minecraft:mixed", "axis=y")[0]["to"][1] == 3,
            "a variant in the same definition takes precedence over multipart");
        check(elementsFor("minecraft:mixed", "axis=z").empty(),
            "explicit empty child geometry must hide the inherited shape");
        std::cout << "PASS: upper blockstate variants overlay lower states and take priority over multipart\n";
        auto itemPack = root / "item-pack";
        auto itemAssets = itemPack / "assets/minecraft";
        write(itemAssets / "items/diamond.json", R"({"model":{"type":"minecraft:model","model":"example:item/icon"}})");
        write(itemPack / "assets/example/models/item/icon.json", R"({
            "parent":"example:item/icon_parent","textures":{"layer0":"#base","base":"example:item/recolored"}
        })");
        write(itemPack / "assets/example/models/item/icon_parent.json", R"({
            "parent":"minecraft:builtin/generated","textures":{"layer1":"example:item/overlay"}
        })");
        write(itemAssets / "items/emerald.json", R"({"model":{"type":"model","model":"example:item/simple"}})");
        write(itemPack / "assets/example/models/item/simple.json", R"({
            "parent":"builtin/generated","textures":{"layer0":"example:item/recolored"}
        })");
        write(itemAssets / "items/apple.json", R"({"model":{"type":"minecraft:composite","models":[
            {"type":"minecraft:model","model":"example:item/simple"},
            {"type":"composite","models":[{"type":"minecraft:empty"},
                {"type":"minecraft:model","model":"example:item/shine",
                 "tints":[{"type":"minecraft:constant","value":65280}]}]}
        ]}})");
        write(itemAssets / "items/carrot.json", R"({"model":{
            "type":"minecraft:model","model":"example:item/shine",
            "tints":[{"type":"constant","value":[0.0,0.0,1.0]}]
        }})");
        write(itemPack / "assets/example/models/item/shine.json", R"({
            "parent":"builtin/generated","textures":{"layer0":"example:item/shine"}
        })");
        write(itemAssets / "items/compass.json", R"({"model":{"type":"composite","models":[
            {"type":"model","model":"example:item/simple"}, {"type":"minecraft:condition"}
        ]}})");
        auto imageDir = itemPack / "assets/example/textures/item";
        fs::create_directories(imageDir);
        fs::create_directories(itemAssets / "textures/item");
        uint8_t red[]{255,0,0,255}, green[]{0,255,0,255}, blueOverlay[]{0,0,255,128, 0,0,0,0};
        uint8_t whiteOverlay[]{255,255,255,128, 255,255,255,0};
        check(stbi_write_png((imageDir / "recolored.png").string().c_str(),1,1,4,red,4) != 0
            && stbi_write_png((imageDir / "overlay.png").string().c_str(),2,1,4,blueOverlay,8) != 0
            && stbi_write_png((imageDir / "shine.png").string().c_str(),2,1,4,whiteOverlay,8) != 0
            && stbi_write_png((itemAssets / "textures/item/compass.png").string().c_str(),1,1,4,green,4) != 0,
            "write generated item fixtures");
        auto itemOptions = options;
        itemOptions.pack = itemPack;
        itemOptions.lowerPacks.clear();
        itemOptions.stateMap = root / "item-state-map.json";
        write(itemOptions.stateMap, "{}");
        itemOptions.outPack = root / "item-result/resource_pack";
        itemOptions.outModels = root / "item-result/models.json";
        jpb::TextureMap iconMap{
            {"textures/items/diamond", {"item/diamond"}},
            {"textures/items/emerald", {"item/emerald"}},
            {"textures/items/apple", {"item/apple"}},
            {"textures/items/carrot", {"item/carrot"}},
            {"textures/items/compass_item", {"item/compass"}}
        };
        itemOptions.textureMap = &iconMap;
        auto iconResult = jpb::convertPack(itemOptions);
        check(iconResult.ok && iconResult.overridden == 5, "generated and ordinary item icons must all export");
        auto checkIcon = [&](char const* file, std::vector<uint8_t> const& expected) {
            int w=0,h=0,channels=0;
            auto path = (itemOptions.outPack / "textures/items" / file).string();
            auto pixels = stbi_load(path.c_str(), &w, &h, &channels, 4);
            bool matches = pixels && h == 1 && size_t(w) * 4 == expected.size()
                && std::equal(expected.begin(), expected.end(), pixels);
            stbi_image_free(pixels);
            check(matches, "icon pixels must preserve model references and layer order");
        };
        checkIcon("diamond.png",{127,0,128,255, 255,0,0,255});
        checkIcon("emerald.png",{255,0,0,255});
        checkIcon("apple.png",{127,128,0,255, 255,0,0,255});
        checkIcon("carrot.png",{0,0,255,128, 0,0,0,0});
        checkIcon("compass_item.png",{0,255,0,255});
        std::cout << "PASS: generated item models resolve inherited sprites, composites, constant tints and raw fallback\n";

        auto noJarBedrock = root / "item-bedrock";
        write(noJarBedrock / "vanilla/textures/blocks/planks_oak.png", "texture path fixture");
        write(noJarBedrock / "vanilla/textures/items/carrot.png", "texture path fixture");
        write(noJarBedrock / "vanilla/textures/entity/carrot.png", "texture path fixture");
        std::vector<std::string> textureNotes;
        auto noJarMap = jpb::buildTextureMap({}, noJarBedrock, textureNotes);
        check(noJarMap.at("textures/blocks/planks_oak").front() == "block/oak_planks"
                && noJarMap.at("textures/items/carrot").front() == "item/carrot"
                && !noJarMap.contains("textures/entity/carrot"),
            "jar-free mapping must use block aliases and exact item names");
        write(itemPack / "pack.mcmeta", R"({"pack":{"pack_format":75},"overlays":{
            "entries":[{"directory":"modern","min_format":[75,0],"max_format":[75,0]}]}})");
        write(itemPack / "modern/assets/example/models/item/shine.json", R"({
            "parent":"minecraft:item/generated","textures":{"layer0":"example:item/recolored"}
        })");
        itemOptions.vanillaJar.clear();
        itemOptions.textureMap = &noJarMap;
        itemOptions.bedrockPacks = noJarBedrock;
        auto noJarResult = jpb::convertPack(itemOptions);
        check(noJarResult.ok && noJarResult.overridden == 1, "self-contained item pack must convert without a jar");
        checkIcon("carrot.png",{0,0,0,255});
        check(!fs::exists(itemOptions.outPack / "textures/terrain_texture.json"),
            "a texture-only pack must leave the existing terrain atlas definition in place");
        std::cout << "PASS: jar-free conversion uses known paths, declared overlays and built-in item sprites\n";
        auto archiveOptions = options;
        archiveOptions.lowerPacks.clear();
        archiveOptions.textureMap = nullptr;
        archiveOptions.stateMap = root / "archive-states.json";
        archiveOptions.outPack = root / "archive-result/resource_pack";
        archiveOptions.outModels = root / "archive-result/models.json";
        write(archiveOptions.stateMap, R"({"minecraft:stone":"minecraft:sample"})");
        std::ifstream packImage(baseImage, std::ios::binary);
        std::string pngData{std::istreambuf_iterator<char>(packImage), {}};
        for (auto mode : {0, 1, 2, 3}) {
            auto zipPath = root / ("archive-" + std::to_string(mode) + ".ZIP");
            mz_zip_archive archive{};
            check(mz_zip_writer_init_heap(&archive, 0, 0), "initialize pack ZIP fixture");
            auto add = [&](std::string const& name, std::string_view contents) {
                return mz_zip_writer_add_mem(&archive, name.c_str(), contents.data(), contents.size(), 0);
            };
            std::string prefix = mode == 0 ? "github-main/" : "";
            bool entries = true;
            if (mode != 3) {
                entries &= add(prefix + "assets/minecraft/blockstates/sample.json", R"({"variants":{"":{"model":"block/sample"}}})");
                entries &= add(prefix + "assets/minecraft/models/block/sample.json", R"({"elements":[{
                    "from":[0,0,0],"to":[16,16,16],"faces":{"up":{"texture":"block/sample"}}
                }]})");
                entries &= add(prefix + "assets/minecraft/textures/block/sample.png", pngData);
            }
            if (mode == 0) {
                entries &= add("README.md", "Example repository");
                entries &= add("github-main/pack.mcmeta", R"({"pack":{"description":"Wrapped test"}})");
                entries &= add("__MACOSX/github-main/pack.mcmeta", "ignored");
            } else if (mode == 2) {
                // Top-level pack resources must take precedence over nested examples.
                entries &= add("pack.mcmeta", R"({"pack":{"description":"Root test"}})");
                entries &= add("examples/helper/pack.mcmeta", "{}");
            } else if (mode == 3) {
                entries &= add("first/pack.mcmeta", "{}");
                entries &= add("second/pack.mcmeta", "{}");
            }
            void* zipData = nullptr;
            size_t zipSize = 0;
            bool finalized = mz_zip_writer_finalize_heap_archive(&archive, &zipData, &zipSize);
            mz_zip_writer_end(&archive);
            std::string zip;
            if (zipData) zip.assign(static_cast<char const*>(zipData), zipSize);
            mz_free(zipData);
            check(entries && finalized, "finish pack ZIP fixture");
            write(zipPath, zip);
            archiveOptions.pack = zipPath;
            auto result = jpb::convertPack(archiveOptions);
            if (mode == 3) check(!result.ok && !result.error.empty(), "multiple pack roots must be diagnosed");
            else check(result.ok && result.states == 1 && result.textures == 1, "one ZIP pack root must resolve its models and textures");
        }
        std::cout << "PASS: nested ZIP packs, legacy root assets and root precedence\n";
        auto uvPack = root / "uv-guard";
        write(uvPack / "assets/minecraft/blockstates/sample.json", R"({"variants":{"":{"model":"block/sample"}}})");
        write(uvPack / "assets/minecraft/models/block/sample.json", R"({"textures":{"0":"block/sample","1":"block/sample"},"elements":[{
            "from":[0,0,0],"to":[16,16,16],"faces":{
                "up":{"texture":"0","uv":[20,1,-1,15]},
                "down":{"texture":"#0"},
                "north":{"texture":"1"}
            }
        }]})");
        write(uvPack / "assets/minecraft/textures/block/sample.png", pngData);
        write(uvPack / "assets/minecraft/textures/1.png", pngData);
        archiveOptions.pack = uvPack;
        auto uvResult = jpb::convertPack(archiveOptions);
        check(uvResult.ok && uvResult.states == 1, "out-of-range UV must keep the model usable");
        std::ifstream uvFile(archiveOptions.outModels);
        auto uvModel = json::parse(uvFile);
        auto const& uvFaces = uvModel["variants"][0][0]["elements"][0]["faces"];
        check(uvFaces["up"]["uv"] == json::array({16,1,0,15}),
            "clipped UV must stay within the tile and keep its mirrored orientation");
        check(uvResult.textures == 2 && uvFaces["up"]["tex"] == uvFaces["down"]["tex"]
                && uvFaces["north"]["tex"] != uvFaces["up"]["tex"],
            "bare numeric slots must resolve while existing numeric texture files take precedence");
        std::cout << "PASS: numeric texture slots and literal numeric texture paths\n";
        std::cout << "PASS: out-of-tile UV clips without sampling the adjacent tile\n";

        {
            // Connected textures: tile choice and ctm_compact expansion
            auto none = [](int, int, int) { return false; };
            auto all  = [](int, int, int) { return true; };
            jpb::ctm::Rule rule;
            for (int i = 0; i < 47; ++i) rule.tiles.push_back(i);
            check(jpb::ctm::choose(rule, none, 2, 0, 0, 0) == 0, "an isolated face uses tile 0");
            check(jpb::ctm::choose(rule, all, 2, 0, 0, 0) == 26, "a surrounded face uses tile 26");
            jpb::ctm::Rule line;
            line.method = jpb::ctm::Method::Horizontal;
            line.tiles  = {0, 1, 2, 3};
            // North face: image left is +x
            auto east = [](int dx, int dy, int dz) { return dx == 1 && dy == 0 && dz == 0; };
            check(jpb::ctm::choose(line, east, 2, 0, 0, 0) == 2, "horizontal: left neighbour only");
            check(jpb::ctm::choose(line, east, 3, 0, 0, 0) == 0, "horizontal: right neighbour only on the south face");
            check(jpb::ctm::choose(line, east, 1, 0, 0, 0) == 0, "up face: +x is image right");

            auto ctmPack = root / "ctm-pack";
            auto ctmAssets = ctmPack / "assets/minecraft";
            write(ctmAssets / "blockstates/glass.json", R"({"variants":{"":{"model":"block/glass"}}})");
            write(ctmAssets / "models/block/glass.json",
                R"({"elements":[{"from":[0,0,0],"to":[16,16,16],"faces":{"north":{"texture":"block/glass"},"south":{"texture":"block/glass"}}}]})");
            auto solid = [&](fs::path const& file, int shade) {
                fs::create_directories(file.parent_path());
                unsigned char pixels[16 * 16 * 4];
                for (int i = 0; i < 16 * 16; ++i) {
                    pixels[i * 4] = (unsigned char)(shade * 40);
                    pixels[i * 4 + 1] = pixels[i * 4 + 2] = 0;
                    pixels[i * 4 + 3] = 255;
                }
                check(stbi_write_png(file.string().c_str(), 16, 16, 4, pixels, 64) != 0, "write CTM fixture");
            };
            solid(ctmAssets / "textures/block/glass.png", 6);
            for (int i = 0; i < 5; ++i) solid(ctmAssets / "optifine/ctm/glass" / (std::to_string(i) + ".png"), i);
            write(ctmAssets / "optifine/ctm/glass/glass.properties", "method=ctm_compact\ntiles=0-4\nconnect=block\n");
            write(ctmAssets / "optifine/ctm/glass/overlay.properties", "method=overlay\ntiles=0-16\n");
            write(root / "ctm-states.json", R"({"minecraft:glass":"minecraft:glass"})");
            auto ctmOptions = options;
            ctmOptions.pack = ctmPack;
            ctmOptions.lowerPacks.clear();
            ctmOptions.stateMap = root / "ctm-states.json";
            ctmOptions.outPack = root / "ctm-result/resource_pack";
            ctmOptions.outModels = root / "ctm-result/models.json";
            auto ctmResult = jpb::convertPack(ctmOptions);
            check(ctmResult.ok, "CTM pack must convert");
            auto ctmModels = read(ctmOptions.outModels);
            check(ctmModels.contains("ctm") && ctmModels["ctm"].size() == 1, "one CTM rule (overlay is reported, not kept)");
            auto const& ctmRule = ctmModels["ctm"][0];
            check(ctmRule["tiles"].size() == 47, "ctm_compact expands to 47 tiles");
            check(ctmRule["match_tiles"].size() == 1 && ctmRule["connect_tile"] == false, "glass.properties matches its tile");
            auto ctmTerrain = read(ctmOptions.outPack / "textures/terrain_texture.json");
            auto pixel = [&](int tile, int x) {
                auto rel = ctmTerrain["texture_data"][ctmRule["tiles"][tile].get<std::string>()]["textures"].get<std::string>();
                int w, h, ch;
                auto file = (ctmOptions.outPack / (rel + ".png")).string();
                auto* px = stbi_load(file.c_str(), &w, &h, &ch, 4);
                check(px != nullptr, "read CTM tile");
                int r = px[x * 4];
                stbi_image_free(px);
                return r / 40;
            };
            check(pixel(0, 0) == 0 && pixel(0, 15) == 0, "tile 0 is compact tile 0");
            check(pixel(26, 0) == 1 && pixel(26, 15) == 1, "tile 26 is compact tile 1");
            check(pixel(3, 0) == 3 && pixel(3, 15) == 0, "tile 3 joins on the left only");
            bool overlayNote = false;
            for (auto const& note : ctmResult.notes) overlayNote |= note.find("overlay") != std::string::npos;
            check(overlayNote, "unsupported CTM methods are reported");
            std::cout << "PASS: connected textures pick OptiFine tiles and expand compact sets\n";
        }

        {
            // Item icon rules: a 1.21.4 definition and an OptiFine CIT rule
            auto itemPack = root / "item-pack";
            auto ia = itemPack / "assets/minecraft";
            auto solidItem = [&](fs::path const& file, int shade) {
                fs::create_directories(file.parent_path());
                unsigned char pixels[16 * 16 * 4];
                for (int i = 0; i < 16 * 16; ++i) {
                    pixels[i * 4] = (unsigned char)(shade * 40);
                    pixels[i * 4 + 1] = pixels[i * 4 + 2] = 0;
                    pixels[i * 4 + 3] = 255;
                }
                check(stbi_write_png(file.string().c_str(), 16, 16, 4, pixels, 64) != 0, "write item fixture");
            };
            for (auto const* n : {"sword_new", "sword_worn", "sword_broken"}) {
                write(ia / "models/item" / (std::string(n) + ".json"),
                    json{{"parent", "builtin/generated"}, {"textures", {{"layer0", std::string("item/") + n}}}}.dump());
            }
            solidItem(ia / "textures/item/sword_new.png", 1);
            solidItem(ia / "textures/item/sword_worn.png", 2);
            solidItem(ia / "textures/item/sword_broken.png", 3);
            write(ia / "items/diamond_sword.json", R"({"model":{"type":"minecraft:condition","property":"minecraft:broken",
                "on_true":{"type":"minecraft:model","model":"item/sword_broken"},
                "on_false":{"type":"minecraft:range_dispatch","property":"minecraft:damage",
                    "entries":[{"threshold":0.5,"model":{"type":"minecraft:model","model":"item/sword_worn"}}],
                    "fallback":{"type":"minecraft:model","model":"item/sword_new"}}}})");
            solidItem(ia / "optifine/cit/excalibur/excalibur.png", 4);
            write(ia / "optifine/cit/excalibur/excalibur.properties",
                "type=item\nitems=diamond_sword\nnbt.display.Name=ipattern:*excalibur*\nenchantmentIDs=minecraft:sharpness\n");
            write(root / "item-states.json", "{}");
            auto itemOptions = options;
            itemOptions.pack = itemPack;
            itemOptions.lowerPacks.clear();
            itemOptions.stateMap = root / "item-states.json";
            itemOptions.outPack = root / "item-result/resource_pack";
            itemOptions.outModels = root / "item-result/models.json";
            check(jpb::convertPack(itemOptions).ok, "item pack must convert");
            auto itemModels = read(itemOptions.outModels);
            check(itemModels.contains("items") && itemModels["items"].contains("minecraft:diamond_sword"), "sword rules written");
            std::vector<jpb::items::Case> cases;
            for (auto const& c : itemModels["items"]["minecraft:diamond_sword"]) {
                jpb::items::Case itemCase;
                itemCase.icon = c["icon"].get<std::string>();
                for (auto const& p : c["when"]) itemCase.when.push_back(jpb::items::predFromJson(p));
                cases.push_back(std::move(itemCase));
            }
            check(cases.size() == 4, "CIT + broken + worn + fallback");
            auto atlas = read(itemOptions.outPack / "textures/item_texture.json");
            auto shadeOf = [&](jpb::items::Stack const& stack) {
                auto const* c = jpb::items::pick(cases, stack);
                check(c && !c->icon.empty(), "a case must match");
                auto rel = atlas["texture_data"][c->icon]["textures"].get<std::string>();
                int w, h, ch;
                auto* px = stbi_load((itemOptions.outPack / (rel + ".png")).string().c_str(), &w, &h, &ch, 4);
                check(px != nullptr, "read item icon");
                int r = px[0] / 40;
                stbi_image_free(px);
                return r;
            };
            jpb::items::Stack stack;
            stack.maxDamage = 1561;
            check(shadeOf(stack) == 1, "new sword");
            stack.damage = 1000;
            check(shadeOf(stack) == 2, "worn sword");
            stack.damage = 1560;
            check(shadeOf(stack) == 3, "broken sword");
            stack.damage = 0;
            stack.hasName = true;
            stack.name = "The EXCALIBUR";
            check(shadeOf(stack) == 1, "CIT needs the enchantment too");
            stack.enchants = {{9, 5}};
            check(shadeOf(stack) == 4, "CIT matches the name pattern and sharpness");
            std::cout << "PASS: item definitions and CIT rules pick icons per stack\n";
        }

        {
            // labPBR companions become a Bedrock texture set
            auto pbrPack = root / "pbr-pack";
            auto pa = pbrPack / "assets/minecraft";
            write(pa / "blockstates/glass.json", R"({"variants":{"":{"model":"block/pbr"}}})");
            write(pa / "models/block/pbr.json",
                R"({"elements":[{"from":[0,0,0],"to":[16,16,16],"faces":{"north":{"texture":"block/pbr"}}}]})");
            unsigned char px[16 * 16 * 4];
            auto fill = [&](fs::path const& f, unsigned char r, unsigned char g, unsigned char b, unsigned char a) {
                fs::create_directories(f.parent_path());
                for (int i = 0; i < 256; ++i) px[i * 4] = r, px[i * 4 + 1] = g, px[i * 4 + 2] = b, px[i * 4 + 3] = a;
                check(stbi_write_png(f.string().c_str(), 16, 16, 4, px, 64) != 0, "write PBR fixture");
            };
            fill(pa / "textures/block/pbr.png", 200, 200, 200, 255);
            fill(pa / "textures/block/pbr_n.png", 128, 128, 255, 255);
            fill(pa / "textures/block/pbr_s.png", 255, 255, 0, 127);
            write(root / "pbr-states.json", R"({"minecraft:glass":"minecraft:glass"})");
            auto pbrOptions = options;
            pbrOptions.pack = pbrPack;
            pbrOptions.lowerPacks.clear();
            pbrOptions.stateMap = root / "pbr-states.json";
            pbrOptions.outPack = root / "pbr-result/resource_pack";
            pbrOptions.outModels = root / "pbr-result/models.json";
            check(jpb::convertPack(pbrOptions).ok, "PBR pack must convert");
            auto set = read(pbrOptions.outPack / "textures/jpb/test/minecraft/block/pbr.texture_set.json");
            check(set["minecraft:texture_set"]["color"] == "pbr" && set["minecraft:texture_set"]["normal"] == "pbr_normal"
                && set["minecraft:texture_set"]["metalness_emissive_roughness"] == "pbr_mer", "texture set names");
            int w, h, ch;
            auto* mer = stbi_load((pbrOptions.outPack / "textures/jpb/test/minecraft/block/pbr_mer.png").string().c_str(), &w, &h, &ch, 4);
            check(mer && mer[0] == 255 && mer[1] > 120 && mer[1] < 135 && mer[2] == 0, "metal, half emissive, smooth");
            stbi_image_free(mer);
            check(read(pbrOptions.outPack / "manifest.json")["capabilities"][0] == "pbr", "pbr capability");
            std::cout << "PASS: labPBR maps become Bedrock texture sets\n";
        }

        {
            // Without the jar, vanilla parents resolve from the built-in stand-ins
            auto standIn = root / "standin-pack";
            auto sa = standIn / "assets/minecraft";
            write(sa / "blockstates/stone.json", R"({"variants":{"":{"model":"block/stone"}}})");
            write(sa / "models/block/stone.json", R"({"parent":"minecraft:block/cube_column","textures":{"end":"block/s_end","side":"block/s_side"}})");
            write(sa / "blockstates/dirt.json", R"({"variants":{"":{"model":"block/dirt"}}})");
            write(sa / "models/block/dirt.json", R"({"parent":"block/slab","textures":{"bottom":"block/s_end","top":"block/s_end","side":"block/s_side"}})");
            unsigned char px[4 * 4 * 4] = {};
            for (auto const* t : {"s_end", "s_side"}) {
                fs::create_directories(sa / "textures/block");
                check(stbi_write_png((sa / "textures/block" / (std::string(t) + ".png")).string().c_str(), 4, 4, 4, px, 16) != 0, "fixture");
            }
            write(root / "standin-states.json", R"({"minecraft:stone":"minecraft:stone","minecraft:dirt":"minecraft:dirt",
                "minecraft:cobblestone":"minecraft:cobblestone"})");
            write(standIn / "assets/kiln/state_textures.json",
                R"({"rules":[{"block":"cobblestone","faces":{"up":"block/s_end","side":"block/s_side"}}]})");
            auto standOptions = options;
            standOptions.pack = standIn;
            standOptions.lowerPacks.clear();
            standOptions.vanillaJar.clear();
            standOptions.stateMap = root / "standin-states.json";
            standOptions.outPack = root / "standin-result/resource_pack";
            standOptions.outModels = root / "standin-result/models.json";
            auto standResult = jpb::convertPack(standOptions);
            check(standResult.ok && standResult.bedrockBlocks == 3, "stand-in parents and the state_textures rule");
            auto standModels = read(standOptions.outModels);
            auto const& stoneFaces = standModels["variants"][standModels["bedrock"]["minecraft:stone"][""].get<size_t>()][0]["elements"][0]["faces"];
            check(stoneFaces.size() == 6 && stoneFaces["up"]["tex"] != stoneFaces["north"]["tex"], "cube_column ends and sides");
            auto const& slab = standModels["variants"][standModels["bedrock"]["minecraft:dirt"][""].get<size_t>()][0]["elements"][0];
            check(slab["to"][1].get<double>() == 8.0, "slab is half height");
            auto const& ruleFaces = standModels["variants"][standModels["bedrock"]["minecraft:cobblestone"][""].get<size_t>()][0]["elements"][0]["faces"];
            check(ruleFaces.size() == 5 && !ruleFaces.contains("down"), "state_textures.json faces (no texture for down)");
            std::cout << "PASS: built-in stand-in parent models and state_textures.json rules\n";
        }
        return 0;
    } catch (std::exception const& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
}
