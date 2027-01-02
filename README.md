# Ad System Overhaul

A RED4ext plugin for Cyberpunk 2077 2.5 and 2.51 that changes how the game draws, loads and picks its world ads: ads stay off the blurry district picture, draw at a size matched to the screen, and more of them stay live at once. It also fixes mistakes in the game's own ads and removes ad boards the game places twice in one spot.

Part of the Ultra+ mod family. Works with or without Ultra+.

## Requirements

- Cyberpunk 2077 2.5 or 2.51
- [RED4ext](https://www.nexusmods.com/cyberpunk2077/mods/2380)
- [ArchiveXL](https://www.nexusmods.com/cyberpunk2077/mods/4198), for `AdSystemOverhaul_DuplicateBoards.xl` and the settings menu's text
- Optional: [Mod Settings](https://www.nexusmods.com/cyberpunk2077/mods/4885) 0.2.31 or newer, for a settings menu in the game

Game 2.31 has its own complete file, `AdSystemOverhaul_Game_2.31`, installed instead of the main one. It needs RED4ext 1.30.0 and ArchiveXL 1.27.5. It stays at version 1.2.0: new features are for 2.5 and 2.51 only. Its source is in `compat/2.31/`.

## Install

Download from Nexus Mods or from this repo's Releases, then install with a mod manager or extract into the game folder. Settings are in `red4ext/plugins/AdSystemOverhaul/AdSystemOverhaul.ini`, each one explained there and in that folder's `README.txt`.

## Layout

| Path | What |
| --- | --- |
| `red4ext/plugins/AdSystemOverhaul/` | The plugin, its ini and the player README |
| `archive/pc/mod/` | The ad fixes and the duplicate boards file |
| `optional/TypoFix/` | The optional 'Typo' Fix file |
| `plugin/` | Plugin source and build (`pwsh -File plugin/build.ps1`, RED4ext.SDK commit pinned in `plugin/builds.json`) |
| `symbols/` | The DLL and PDB of each release |
| `docs/` | How ads work in the game, and each game rule against this mod's |

## License

MIT. See `LICENSE`.