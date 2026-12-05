# Changelog

## 0.1.0 - 2026-12-05

- The resource pack screen is now Kiln's own window in ModMenu's look, built on ModMenu's renderer: two lists (Available and Active), pack icons and descriptions, a Java tag on converted packs, arrow buttons, double-click and drag and drop, and keyboard control. Kiln registers with ModMenu and ModMenuBE, whose Config button opens this screen, and ships a `modmenu.json` with its description and links. A reload without a world open finishes at once.
- `jpbconv` can write an HTML report with a texture preview (`--report`) and package the result as an `.mcpack` (`--mcpack`).
- Added `assets/kiln/state_textures.json` rules (textures on Bedrock block states as full cubes) and a C API for other mods (`include/kiln_api.h`).
- Java files inside Bedrock resource packs are converted. Without the Java jar, common vanilla parent models are replaced by built-in stand-ins.
- labPBR `_n` and `_s` maps are converted to Bedrock texture sets, and the pack declares the `pbr` capability.
- Items whose Java model has `elements` (not block items) are drawn in 3D in hand with generated attachables.
- Item icons follow Java 1.21.4 item definitions and OptiFine CIT per stack (damage, count, name, enchantments). Checked in game for a held item; inventory icons do not switch yet.
- Grass, mycelium and podzol `snowy`, vine `up` and repeater `locked` are derived from neighbours while drawing. Comparators are `powered` while their output is on, and sea pickles that are alive are `waterlogged`.
- OptiFine connected textures (CTM) are drawn. Kiln reads `optifine/ctm` properties, builds the 47 tiles from `ctm_compact` sets, and picks a tile for each face from its neighbours. Vanilla blocks a rule matches are drawn by Kiln.
- Torches and other light sources keep lighting the terrain after switching packs inside a world (the renderer kept a pointer to the lighting config the reload replaced).
- Elements with `"shade": false` are drawn without Bedrock's directional shading.
- Leaves `distance`, jukebox `has_record`, and door states that Bedrock keeps on the other half are now derived while drawing, when a pack's blockstate file uses them.
- Java water textures are also written to Bedrock's grey water images, and flow textures are rearranged to Bedrock's layout.
- F3+R reloads resources and F3+P opens the resource pack screen. The screen is translated into Simplified and Traditional Chinese.
- The block state table now ships with the mod. It is generated from Chunker's mappings (MIT), so the ViaBedrock `blockstate_mappings.json` (GPL) no longer has to be downloaded. Blocks added after 1.21 (sulfur, cinnabar, poplar, wool and concrete stairs) are now mapped. A few states map differently from the old table: hopper enabled/disabled, idle levers, leaves (no longer all treated as decaying), crafters, scaffolding, bells, TNT and some crop ages. Idle floor levers were checked in game and now match the Bedrock look.
- Renamed the mod from JavaPackBridge to Kiln. Kiln copies the old packs folder and settings on first start and stays off while the old mod is still enabled. Pack UUIDs are unchanged.
- Generated packs are placed with long (`\\?\`) paths, so packs with deep folders no longer fail to copy into long game folders.
- Added an in-game resource pack screen (F6) that switches and orders global resource packs inside a world, following Tessera's reload approach.
- Added support for pack-qualified Respackopts conditions, ordered fallback arrays, and dotted Java overlay directory names.
- Preserved Unicode paths in the offline converter and the in-game pack importer.
- Clipped converted face UVs to their atlas tile to avoid sampling neighboring textures.
- Baked static Java 1.21.4 item composites and constant RGB tints into flat Bedrock item icons.
- Enabled jar-free conversion with known aliases, matching Bedrock texture names, and self-contained item models.
- Omitted an empty terrain atlas definition from texture-only Bedrock packs.
