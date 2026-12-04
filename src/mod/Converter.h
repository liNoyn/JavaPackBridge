#pragma once

// Java resource pack -> Kiln data (models.json and a Bedrock resource pack).
// The conversion runs inside the mod, so dropping a zip into place is enough.

#include <filesystem>
#include <map>
#include <vector>
#include <string>
#include <string_view>

namespace jpb {

inline std::string pathUtf8(std::filesystem::path const& path) {
    auto text = path.generic_u8string();
    return {text.begin(), text.end()};
}

// Adds the \\?\ prefix to an absolute path so file operations are not limited to MAX_PATH (260 characters).
// Packs with deep folders fail to copy into long game folders without it.
inline std::filesystem::path longPath(std::filesystem::path const& path) {
    auto const text = path.native();
    if (!path.is_absolute() || text.starts_with(L"\\\\")) return path;
    auto normal = path.lexically_normal().native();
    for (auto& c : normal)
        if (c == L'/') c = L'\\';
    return std::filesystem::path(L"\\\\?\\" + normal);
}

// Texture-only overrides: Bedrock texture path (no extension, "textures/blocks/stone") -> Java texture candidates
// ("block/stone" is the current name; the legacy name "blocks/stone" (1.12 and older) follows. The first one found in the pack is used)
using TextureMap = std::map<std::string, std::vector<std::string>>;

// Matches the Java client jar against Bedrock vanilla textures by image content and name to build the map (slow, so the result is cached)
TextureMap buildTextureMap(
    std::filesystem::path const& vanillaJar,
    std::filesystem::path const& bedrockPacks,
    std::vector<std::string>&    notes
);
bool       saveTextureMap(std::filesystem::path const& file, std::string const& stamp, TextureMap const& map);
bool       loadTextureMap(std::filesystem::path const& file, std::string const& stamp, TextureMap& map);

struct PackInput {
    std::filesystem::path path;
    std::filesystem::path options;
};

struct ConvertOptions {
    std::filesystem::path pack;         // Java pack (zip or folder)
    std::filesystem::path vanillaJar;   // Java client jar (not used when empty)
    std::filesystem::path bedrockPacks; // Bedrock data/resource_packs (used to translate vanilla texture names)
    std::filesystem::path stateMap;     // Table mapping Bedrock block states to Java block states
    std::filesystem::path outModels;    // models.json to write
    std::filesystem::path outPack;      // Folder of the generated Bedrock resource pack (recreated from scratch)
    std::string           name;         // Pack name written to models.json
    std::string           keyTag;       // Per-pack tag added to texture names (alphanumeric)
    std::string           packTitle;    // Name in the manifest
    std::string           packUuid;
    std::string           moduleUuid;
    int                   versionPatch = 0; // Third component of the manifest version (bumped when the content changes)
    TextureMap const*     textureMap   = nullptr; // Used for texture-only overrides (skipped when null)
    std::filesystem::path packOptions; // Respackopts settings file (created from the pack defaults when missing)
    std::vector<PackInput> lowerPacks; // Ordered bottom to top; `pack` is layered last
};

struct ConvertResult {
    bool                     ok = false;
    std::string              error;
    size_t                   javaBlocks    = 0;
    size_t                   skipped       = 0; // Blocks left as Bedrock because the pack does not change them
    size_t                   bedrockBlocks = 0;
    size_t                   states        = 0;
    size_t                   textures      = 0;
    size_t                   overridden    = 0; // Number of Bedrock textures overridden
    std::vector<std::string> notes;
};

ConvertResult convertPack(ConvertOptions const& opt);

// Detects input changes from relative paths, timestamps and file contents.
std::string fileStamp(std::filesystem::path const& path);
std::string textureMapInputStamp(std::filesystem::path const& java, std::filesystem::path const& bedrock);

// Deterministic UUID derived from a name (first 32 hex digits of its SHA-1)
std::string sha1Hex(std::string_view data);
std::string uuidFromHex(std::string_view hex, size_t offset);

} // namespace jpb
