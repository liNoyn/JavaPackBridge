# Kiln

*Formerly JavaPackBridge.*

A [LeviLamina](https://github.com/LiteLDev/LeviLamina) **client** mod for Minecraft Bedrock Edition on Windows that draws the block models of **Java Edition resource packs**.

Drop a Java resource pack (`.zip` or folder) into the mod's `packs` folder. At startup the mod converts it into block models and a Bedrock resource pack, and you switch it on from the game's own resource pack screen.

> **Status: experimental.** It works with the packs it has been developed against, but it is not a complete reimplementation of Java rendering. Read [Limitations](#limitations) first.

## What it handles

- Block models from `blockstates` and `models`: variants, multipart, weighted random models, element rotations, `uvlock`
- Java face UVs, tinting, cutout and translucent faces, and `"shade": false` elements
- Animated block textures (frame order, timing and interpolation)
- labPBR normal (`_n`) and specular (`_s`) maps become Bedrock texture sets (normal and MER) for Vibrant Visuals and ray tracing. Not checked in game yet.
- OptiFine connected textures (`optifine/ctm` and `mcpatcher/ctm`): `ctm`, `ctm_compact`, `horizontal`, `vertical`, `horizontal+vertical`, `vertical+horizontal`, `top`, `random`, `repeat` and `fixed`, matched by block or by texture. `overlay` is not supported, and `connect=tile` joins blocks that use the matched texture.
- Texture-only packs: changed textures are placed at the matching Bedrock texture paths
- Stacking several packs, including overlays, `filter.block` and nested ZIPs
- Bedrock resource packs that carry Java files (`assets/minecraft/...` next to `manifest.json`) in `development_resource_packs` or `resource_packs` are converted too and listed as Java packs
- Without the Java jar, common vanilla parent models (`cube_all`, `cube_column`, `cube_bottom_top`, `orientable`, `leaves`, `cross`, slabs, carpet, `item/generated`) come from Kiln's own stand-ins
- [Respackopts](https://modrinth.com/mod/respackopts) conditional files, configured with a JSON file
- Block states that Bedrock does not have, derived while drawing: connections, redstone, pistons, note blocks, sculk sensors, target blocks, leaves `distance`, jukebox `has_record`, grass, mycelium and podzol `snowy`, vine `up`, repeater `locked`, and door values that Bedrock stores on only one half. Comparators use Bedrock's output flag for `powered`, and live sea pickles are `waterlogged`
- Block items (inventory, held, dropped) keep their 3D Bedrock shape
- Other items whose Java model has `elements` are drawn in 3D when held, through generated Bedrock attachables. The position in the hand is approximate.
- Item icons chosen per stack from Java 1.21.4 item definitions (`condition`, `select`, `range_dispatch` on damage, count, custom name, enchantments and display context) and OptiFine CIT (`items`, `damage`, `stackSize`, `enchantmentIDs`, `enchantmentLevels`, `nbt.display.Name`). In testing this applied to held items; inventory and hotbar icons still show the default case.

## Requirements

- Windows, Minecraft Bedrock 1.26.60
- LeviLamina client 26.60.x (built against 26.60.0)
- A Java Edition client jar adds vanilla models and image-based texture matching. It is found automatically in `%APPDATA%\.minecraft\versions` or in the Prism Launcher libraries. With no jar, matching uses existing Bedrock block and item names and known aliases. Set `"javaJar": "-"` in `config.json` to skip discovery.

## Install

1. Build the mod (see [Build](#build)) and copy `bin/Kiln` into your game's `mods` folder.
2. Put Java resource packs into `mods/Kiln/packs/`.
3. Start the game. The first launch takes longer because textures are matched and packs are converted.
4. On the home screen, open **Settings → Global Resources** and activate the packs whose names start with `Java:`.

### Upgrading from JavaPackBridge

Remove the old `mods/JavaPackBridge` folder (or disable that mod) before starting Kiln; Kiln stays off while the old mod is enabled. On its first start Kiln copies the old `packs` folder and `config.json` when its own are missing. The ViaBedrock `blockstate_mappings.json` is no longer needed; you can delete it. Converted packs keep their UUIDs, so packs you had active stay active.

### Switching packs inside a world

Press **F6** (or **F3+P**) in a world to open the resource pack screen. It lists the same global resource packs as Settings → Global Resources. Move packs between **Available** and **Active** (Space), order the active ones (top has priority), and press **Done**. The game reloads its resources without leaving the world; the choice is saved for the next start. **Reload resources** (or **F3+R**) reloads the current packs. The screen follows the system language (English, Japanese, Simplified and Traditional Chinese).

Java packs are converted at startup, so a pack newly dropped into the `packs` folder appears after the next launch.

## Configuration

| File | Purpose |
| --- | --- |
| `mods/Kiln/data/config.json` | `enabled`, `javaJar`, `developmentPacks`, and the face orientation table |
| `mods/Kiln/packs/<pack file name>.options.json` | Respackopts settings for one pack. Created with the pack's defaults; edit it and restart the game |

## Limitations

- Converts Java blocks, block textures, and flat icons for mapped vanilla items. For Java 1.21.4 item definitions, static generated models, composites of those models, and constant RGB tints can be baked into a Bedrock item texture. Item 3D geometry, runtime item conditions, entity models, GUI, fonts, sounds, shaders, and mod-specific extensions remain unsupported.
- Switching packs inside a world is new and has been tested on few setups. Adding a pack shows the game's own loading screen for about 20 seconds; removing one takes about 2 seconds. Restart the game if textures look wrong after a switch.
- On Bedrock 1.26.60.05, switching worlds in the same session can crash with converted Bedrock packs. The crash reproduced with a converted Faithful 32x pack active and the mod unloaded. The same worlds switched successfully with their resource packs removed. The underlying cause is still unknown.
- Offline checks against 105 distributed packs found problems that are still open:
  - some packs reference textures or models absent from both the selected packs and vanilla,
  - faces with out-of-range texture coordinates are clipped to the tile and may look different.
- Java `light_emission` on model elements is not drawn: Bedrock 1.26 lights blocks from a light volume, not from the per-vertex value Kiln can change.
- Java water textures are written to Bedrock's grey water images, but Bedrock 1.26.60 kept drawing its own water in testing (other animated textures such as magma do change).
- A jukebox's model updates within about half a second after a disc is inserted or removed; this has not been checked in game yet.
- Not every converted block has been checked in game.

## For pack authors and mod developers

### `state_textures.json`

A pack can put textures on a Bedrock block without writing models. Add `assets/kiln/state_textures.json`:

```json
{"rules": [
  {"block": "minecraft:stone", "texture": "block/my_stone"},
  {"block": "minecraft:barrel", "states": {"open_bit": "1"},
   "faces": {"up": "block/barrel_top_open", "down": "block/barrel_bottom", "side": "block/barrel_side"}, "tint": false}
]}
```

`block` and `states` use Bedrock names and values. Each rule draws a full cube; faces with no texture are left out. Rules are applied after the pack's blockstates, so they win.

### C API

Kiln.dll exports a few C functions for other mods; see [`include/kiln_api.h`](include/kiln_api.h). Look them up with `GetProcAddress`, so your mod still loads without Kiln. They report whether Kiln is on, which Java packs are active, and whether Kiln draws a given Bedrock block, and they can ask for a resource reload.

## Build

Requires [xmake](https://xmake.io) and LLVM (`clang-cl`) with the Visual Studio build tools.

```bash
xmake f -y -p windows -a x64 -m release
xmake
```

The mod is written to `bin/Kiln/`.

### Tests

The tests run without the game. The argument is a scratch directory that must not exist yet.

```bash
xmake build jpbtests
xmake run jpbtests <new scratch directory>
```

### Offline converter

`jpbconv` converts a pack without starting the game, which is useful for debugging.

```bash
xmake build jpbconv
xmake run jpbconv <pack> <out> <Java client jar> <Bedrock data/resource_packs> <state_map.json> [lower packs, bottom to top]
```

Pass `-` in the Java jar position to convert a self-contained pack using the
pack's declared resource format for overlays.

Use absolute paths; `xmake run` starts the program in the build output directory.

Pack authors can add two options at the end:

- `--report` writes `<out>/report.html`: the conversion summary, every note (missing models and textures, unsupported CTM or CIT rules), and a preview of the textures each converted block uses.
- `--mcpack <file>` packages the generated Bedrock resource pack as an `.mcpack` for import.

## Legal

- This project is not affiliated with or endorsed by Mojang or Microsoft.
- No game assets or resource packs are included. Respect the license of every resource pack you convert; do not redistribute converted output without the author's permission.
- The Bedrock to Java block state table (`data/state_map.json`, shipped with the mod) is generated from the block mappings of [Chunker](https://github.com/HiveGamesOSS/Chunker) by Hive Games (MIT). See [`data/NOTICE.md`](data/NOTICE.md) and `tools/statemap/` to regenerate it.
- The connected texture tile tables follow [Continuity](https://github.com/PepperCode1/Continuity) by PepperCode1 (LGPL-3.0), which matches OptiFine.
- The in-world pack switching follows the approach of [Tessera](https://github.com/AFAlimru/Tessera) by AFAlimru (LGPL-3.0): replacing the full stack the loader serves, running the game's own reload routine, waiting for the terrain atlas, and refreshing player skins afterwards.
- Dependencies fetched at build time: LeviLamina, [miniz](https://github.com/richgel999/miniz) and [stb](https://github.com/nothings/stb), each under its own license.

## License

[LGPL-3.0](LICENSE)
