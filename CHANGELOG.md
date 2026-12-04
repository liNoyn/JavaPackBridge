# Changelog

## Unreleased

- Renamed the mod from JavaPackBridge to Kiln. Kiln copies the old packs folder and settings on first start and stays off while the old mod is still enabled. Pack UUIDs are unchanged.
- Generated packs are placed with long (`\\?\`) paths, so packs with deep folders no longer fail to copy into long game folders.- Added an in-game resource pack screen (F6) that switches and orders global resource packs inside a world, following Tessera's reload approach.
- Added support for pack-qualified Respackopts conditions, ordered fallback arrays, and dotted Java overlay directory names.
- Preserved Unicode paths in the offline converter and the in-game pack importer.
- Clipped converted face UVs to their atlas tile to avoid sampling neighboring textures.
- Baked static Java 1.21.4 item composites and constant RGB tints into flat Bedrock item icons.
- Enabled jar-free conversion with known aliases, matching Bedrock texture names, and self-contained item models.
- Omitted an empty terrain atlas definition from texture-only Bedrock packs.
