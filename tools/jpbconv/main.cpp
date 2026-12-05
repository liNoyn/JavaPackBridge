// jpbconv <pack> <out> <Java jar> <Bedrock data/resource_packs> <state map> [lower packs] [--report] [--mcpack file]
// --report writes out/report.html (summary, notes and a preview of every converted block's textures).
// --mcpack packages the generated Bedrock resource pack for import.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include <miniz.h>
#include <nlohmann/json.hpp>

#include "mod/Converter.h"

namespace fs = std::filesystem;
using json   = nlohmann::ordered_json;

namespace {
std::string html(std::string const& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        default: out += c;
        }
    }
    return out;
}

json readJson(fs::path const& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return json::object();
    auto j = json::parse(in, nullptr, false);
    return j.is_discarded() ? json::object() : j;
}

void writeReport(fs::path const& out, std::string const& packName, jpb::ConvertResult const& r) {
    auto models  = readJson(out / "models.json");
    auto terrain = readJson(out / "resource_pack" / "textures" / "terrain_texture.json");
    auto items   = readJson(out / "resource_pack" / "textures" / "item_texture.json");
    std::string page = "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>Kiln report: " + html(packName)
        + "</title><style>body{font-family:system-ui,sans-serif;margin:2em;background:#1e1f22;color:#ddd}"
          "table{border-collapse:collapse}td,th{border:1px solid #444;padding:4px 8px;text-align:left}"
          "img{width:32px;height:32px;image-rendering:pixelated;background:#333;margin:1px}"
          ".grid{display:flex;flex-wrap:wrap;gap:8px}.cell{border:1px solid #444;padding:6px;width:220px}"
          ".name{font-size:12px;word-break:break-all}.native{font-size:11px;color:#999}</style></head><body>";
    page += "<h1>" + html(packName) + "</h1><table>";
    auto row = [&](char const* k, size_t v) { page += "<tr><th>" + std::string(k) + "</th><td>" + std::to_string(v) + "</td></tr>"; };
    row("Java blocks converted", r.javaBlocks);
    row("Java blocks left to Bedrock", r.skipped);
    row("Bedrock blocks drawn with Java models", r.bedrockBlocks);
    row("Bedrock states", r.states);
    row("Textures", r.textures);
    row("Texture-only overrides", r.overridden);
    row("Connected texture rules", models.contains("ctm") ? models["ctm"].size() : 0);
    row("Items with icon rules", models.contains("items") ? models["items"].size() : 0);
    page += "</table><h2>Notes (" + std::to_string(r.notes.size()) + ")</h2><ul>";
    for (auto const& n : r.notes) page += "<li>" + html(n) + "</li>";
    page += "</ul><h2>Blocks</h2><div class=\"grid\">";
    auto texture = [&](std::string const& key) {
        auto const& data = terrain.contains("texture_data") ? terrain["texture_data"] : json::object();
        if (data.contains(key) && data[key].contains("textures") && data[key]["textures"].is_string())
            return "<img title=\"" + html(key) + "\" src=\"resource_pack/" + html(data[key]["textures"].get<std::string>()) + ".png\">";
        return "<span class=\"native\">" + html(key) + "</span> ";
    };
    if (models.contains("bedrock") && models.contains("variants"))
        for (auto const& [name, states] : models["bedrock"].items()) {
            if (!states.is_object() || states.empty()) continue;
            auto index = states.begin().value().get<size_t>();
            auto const& variant = models["variants"][index];
            json const* choices = &variant;
            if (variant.is_object() && variant.contains("parts") && !variant["parts"].empty()) choices = &variant["parts"][0];
            if (!choices->is_array() || choices->empty()) continue;
            std::set<std::string> keys;
            for (auto const& el : (*choices)[0]["elements"])
                for (auto const& [_, f] : el["faces"].items()) keys.insert(f.value("tex", std::string{}));
            page += "<div class=\"cell\"><div class=\"name\">" + html(name) + " (" + std::to_string(states.size()) + " states)</div>";
            for (auto const& k : keys) page += texture(k);
            page += "</div>";
        }
    page += "</div>";
    if (items.contains("texture_data") && !items["texture_data"].empty()) {
        page += "<h2>Item icons</h2><div class=\"grid\">";
        for (auto const& [key, value] : items["texture_data"].items())
            page += "<img title=\"" + html(key) + "\" src=\"resource_pack/" + html(value.value("textures", std::string{})) + ".png\">";
        page += "</div>";
    }
    page += "</body></html>";
    std::ofstream(out / "report.html", std::ios::binary) << page;
}

bool writeMcpack(fs::path const& folder, fs::path const& file) {
    mz_zip_archive zip{};
    auto target = file.u8string();
    if (!mz_zip_writer_init_file(&zip, reinterpret_cast<char const*>(target.c_str()), 0)) return false;
    bool ok = true;
    std::error_code ec;
    for (auto const& e : fs::recursive_directory_iterator(folder, ec)) {
        if (!e.is_regular_file()) continue;
        auto name = e.path().lexically_relative(folder).generic_u8string();
        std::ifstream in(e.path(), std::ios::binary);
        std::string data((std::istreambuf_iterator<char>(in)), {});
        ok &= mz_zip_writer_add_mem(&zip, reinterpret_cast<char const*>(name.c_str()), data.data(), data.size(), MZ_DEFAULT_COMPRESSION) != 0;
    }
    ok &= mz_zip_writer_finalize_archive(&zip) != 0;
    mz_zip_writer_end(&zip);
    return ok;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    bool report = false;
    fs::path mcpack;
    std::vector<wchar_t*> args(argv, argv + argc);
    for (size_t i = 1; i < args.size();) {
        std::wstring_view a = args[i];
        if (a == L"--report") {
            report = true;
            args.erase(args.begin() + i);
        } else if (a == L"--mcpack" && i + 1 < args.size()) {
            mcpack = args[i + 1];
            args.erase(args.begin() + i, args.begin() + i + 2);
        } else {
            ++i;
        }
    }
    argc = (int)args.size();
    argv = args.data();
    if (argc < 6) {
        std::puts("jpbconv <pack> <out> <jar or -> <bedrock resource_packs> <state_map.json> [lower packs, bottom to top]"
                  " [--report] [--mcpack file.mcpack]");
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
    if (report) {
        writeReport(out, opt.name, r);
        std::printf("report: %s\n", jpb::pathUtf8(out / "report.html").c_str());
    }
    if (!mcpack.empty()) {
        if (!writeMcpack(opt.outPack, mcpack)) {
            std::printf("failed to write %s\n", jpb::pathUtf8(mcpack).c_str());
            return 1;
        }
        std::printf("mcpack: %s\n", jpb::pathUtf8(mcpack).c_str());
    }
    return 0;
}
