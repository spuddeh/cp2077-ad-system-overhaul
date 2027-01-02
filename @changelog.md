# Changelog

## [1.3.0] - 2027-01-02

### Added
- `PoolSize` Ultra: a 16384x8192 page, 512 MB.
- The log counts street signs apart from ads, and room checks apart from effect draws, and names the camera position where texture space ran lowest.
- `AdSystemOverhaul_LiveStats` exports the live ad numbers for an overlay in another plugin.

### Changed
- `PoolSize` values are Auto, Low, Medium, High and Ultra. A saved Small or Large falls back to Auto.
- Auto takes the smallest page that holds the busiest place at the screen's resolution with 10% free: Medium at 1080p, High at 1440p, Ultra at 4K.

### Removed
- `LiveAdCap` (512) and `LiveAdTarget` (300). An ad stays live until its sector unloads, and texture space is the limit: under 10% free, ads out of view give textures back.
- `LiveSignCap` (120), and the release of out-of-view street signs near it. Ads and signs share one cap check, so signs have no cap either.
- The game's limit of 20 live message screens (`StreetSignsLayer::CanSpawnComponent`, signs with an LCD screen). Refused ones stayed on their fallback picture.

### Fixed
- `FindCompatibleInstanceForRemoval` (layer vtable `+0x208`) returned the first live ad with the same file and layout, often another board's, so the ad of an unloaded board stayed live for good. It now answers with the ad that lists the board.

## [1.2.0] - 2026-12-31

### Added
- Settings page in Mod Settings (`Menu.hpp`), when Mod Settings 0.2.31 or newer is installed: 14 settings, whose saved values replace the ini's. Without it the ini is used.

### Changed
- `GroupAds` reads an ad list again when it is a second old, so a list another mod changes while playing (Advert Controller) applies to the next picks. `SameAdOnReturn` drops an ad its board's list no longer has.
- Still and animated versions of ads other mods add are paired by name (`_Animated` or `_animated` on the still ad's id), so they count as one ad and `AnimatedAds` swaps them.
- `UnusedAds`: Football and Skull join five district lists each and the city-wide list, not every list (`kUnusedAds`), so they come up about as often as other ads.

### Fixed
- Broseph 21x9 v2 and 3.3x1 v2 use the game's own logo picture (`broseph_logo_fix.py`); the archive no longer adds one.

## [1.1.0] - 2026-12-22

### Added
- `OwnAdPerBoard` (default 1): boards placed as copies of one `world::AdvertisementNode` each pick their own ad. Copies share the node's definition, and the game writes the first copy's pick there, so a copy that loaded later started with that ad. Boards set to one ad keep it.
- `OverrideSetAds` (default 0): 1 lets a board the game sets to one ad pick from its ad list. Ads of a venue, district or company with a place of its own (`kKeptSetAds`) and ads in no list stay. 2 replaces every set ad. Ad components, such as vending machines, keep theirs, and so do boards with an empty list.
- The log starts with notes on how to read it and what a report needs (`ReportNotes.hpp`).

### Fixed
- Waits in the log leave out time in a menu or a loading screen.

## [1.0.0] - 2026-12-19

First release.

### Added
- RED4ext plugin for game 2.5 and 2.51 in one DLL. Every hook checks the game's bytes first and hooks nothing on a mismatch; on any other game version the plugin changes nothing and logs it.
- Ads stuck on the district fallback after a load, fast travel or teleport are fixed: a visibility-box move the renderer refuses is pushed again (`RetryRefusedBoxes`).
- Live ad cap 512 by default, up to 1024 (game 50) (`LiveAdCap`). Above `LiveAdTarget` (300), ads out of view for a few seconds are let go, longest gone first, until 20 under it; at the cap, the farthest ad out of view gives its slot to an ad in view that is waiting.
- Each ad is sized from the real screen resolution, not the 1920x1080 the game builds its size bounds from.
- Texture page of 64, 128 or 256 MB (`PoolSize`, Auto picks it from the resolution). Every size below 2048 px is cut from it on demand and joined again when free (`TileBudget`); squares go back below 10% free, farthest first. The three 2048 px textures stay separate.
- Ads keep their texture out of view and give it up only after about 2 s out of view, when another ad needs it; an ad that comes back keeps its picture and its size.
- An ad on screen that needs a texture two or more sizes smaller gives the bigger one back when another ad needs that size (`ShrinkTextures`).
- A new texture shows only once the ad has been drawn into it (`DrawBeforeShow`); ads and signs that come into view are redrawn first (`RedrawNewFirst`).
- Redraws follow the queue between `RedrawsPerFrame` (14) and `RedrawsPerFrameMax` (255) a frame (game 7). Up to `SpawnsPerFrame` (32) ads go live a frame (game 7).
- The same ad comes back at a place when it goes live again, remembered by node position and rotation (`SameAdOnReturn`).
- Every ad with an animated version shows it (`AnimatedAds`). Vargas and Tampons, which have no animated layout, show the still ad. Animated ads keep playing at any size in view (`AnimateAbove`, 0).
- Ad variety (`AdVariety`): every ad of a board's list comes up equally often, and each board takes the ad whose closest copy is farthest away; ads showing within 15 m + 2.5 x board size (250 m at most) come last.
- Football and Skull, finished ads the game never shows, join the ad lists (`UnusedAds`, needs `AdVariety`).
- A board on another district's ad list takes the list of the district area it stands in: ads, fallback and tint (`DistrictGroups`). Boards on the city-wide list and boards set to one ad keep theirs.
- Boards the game gives up on get an ad (`RecoverStuckAds`): an empty override, an ad with no layout or file, and `Adverts.Kiroshi` and `Adverts.All_Foods`, which do not exist and show that brand's real ad.
- More effect textures, so parts of an ad are not drawn without their glitch, wipe or mask (`EffectTextures` 24, `EffectTexturesFull` 8, `EffectTexturesHalf` 8; game 4, 3 and 4).
- Street signs: up to 120 live (game 40, `LiveSignCap` up to 255), kept out of view like ads, and at least 256 px (`SignMinSize`). A vehicle's own displays use at most 1024 px.
- `TestPattern`: a test pattern in place of live ads, boards set to one ad, district pictures, stand-ins and printed pictures (vending machines, posters, banners), made from the game's own test screen.
- Record fixes at the running state, each skipped when another mod has changed the record: `FixSwappedShapes` (Combat Cab, Matapang Coffee and Budget Arms 01 shapes with each other's proportions) and `FixIconAmericaWide` (a trailing space that kept the widest Icon America ad off every board).
- `archive/pc/mod/AdSystemOverhaul_DuplicateBoards.xl` (needs ArchiveXL): 33 extra copies removed at 32 spots where the game places an ad board more than once. Entries for 2.5, 2.51 and games without Phantom Liberty, chosen by `$game` and `$dlc`.
- Fixes to the game's own ads in `archive/pc/mod/AdSystemOverhaul_AdFixes.archive`, 49 files made from the game's own files, plus the 5 test pattern files:
  - `burrito_animated`: the "BURRITO XXL" end card fits its screen on every shape.
  - `champaradise`, `champaradise_animated` (`champaradise_fix.py`): the 3x4 carries the full small print Broseph's atlas prints, and the fees line ends "on your location." In the still 3.3x1 the nudity censorship bar gets the `inkCensorshipController` it has in the animated file: without one nothing hides it, and every board drew it as a solid strip.
  - `skull_animated` (`skull_fix.py`): the 3.3x1 samurai symbol had the 21x9's position and sat below the screen; moved up 129 px. The 16x9 and 21x9 start their glitch at intensity 0 like the other seven shapes; at 1 the 21x9 picture was a smear until the animation first touches it at 59.8 s. The 16x9 looks the same either way.
  - `football_animated` (`football_fix.py`): the controller asked for an animation named `football`; its file names it `animation`.
  - `vargas`, `jinguji_clothing_sets_2_4`, `dynalar_animated`, `delamain_animated` and its animations, `mrstud_animated_animations` (`settled_layout_fixes.py`): layouts that settled in the wrong place. Vargas 3x4 was drawn at 0.662; Jinguji 3x4's background sat 15 px low; the logo of Dynalar's second 3.3x1 sat 46 px left, past the edge; Delamain's picture ended 50 px (4x3) and 21 px (16x9) above the bottom; mrstud 9x16's photo settled at 0.57 where its layout has 0.8, and the move of its two shading strips was attached to no widget. Night Corp 3.3x1 and Tiancha 16x9, 21x9 and 1x3.3 had every size in the animation at 0.7 of what the layout was made for.
  - `budget_arms01`, `budget_arms01_animated`, `leelou_beans_vending` (`piece_names_fix.py`): atlas pieces asked for by a name the atlas does not have. The game prints its vending ads on the machine (`ParalaxTexture`); only Immersive Vending Machines shows the Leelou Beans layout.
  - `blastdance_animated_animations` (`blastdance_fix.py`): every poster and panel waited behind a wipe that had not started, which flashes when no effect texture is free. Each is transparent until its wipe starts and again once the next poster covers it.
  - `board_shape_fixes.py`: Skull's black kanji at one distance from the corner on all nine shapes; US Cracks 3.3x1 and 21x9 panel slides 400 px, past its slant, instead of 200; a strip over Moonchies 1x3.3 and four spare pulses on Relic 3.3x1 hidden; SPC 1x3.3 sky continued by its mirror image; Malorian 3.3x1 gets the 21x9's gun and background, and the animated one the 21x9's whole animation; Budget Arms 01 3x4 picture reaches the top edge; Delamain, Jinguji, Netwatch, Maxiwear, Icon America and North Oak 2 (3.3x1) and All Foods Meat (3x4) widened to their board's proportions.
  - `piece_slip_fixes.py`: Cirrus 4x3 v2 and v3 hide the still `feel_free2` over the animated words; Broseph 21x9 v2 and 3.3x1 v2 cut-outs start 9 and 3 px lower; Arasaka 3 3.3x1 panel tint 0 to 0.196, as its siblings; Dynalar 3 light sweeps at 0.5 (3x4 and 9x16 were 2, 3.3x1 and 21x9 1.14), Dynalar 1 9x21 background covers the board; Nicola 1x3.3 v1 can group 20 px lower; Avante 1 16x9 (animated) background takes the still ad's scale and place (0.7 to 0.8, so it reaches the right edge), and two spare copies of the whole still ad behind it are hidden.
  - `poster_digital_old_movies_g`, `poster_digital_old_movies_j` (`movie_poster_fix.py`): the 3:4 art was padded with black to a square and drawn on a 9:16 board. The padding is off and the art fills the texture.
  - `moonchies`, `spc`, `dynalar`: the still versions get the animated ones' fixes for the strip on 1x3.3, the sky on 1x3.3 and the dark bar on 9x21.
  - `joe_tiel_animated`: the 8 shards in each layout get `white_mask_atlas`, so the ad plays past its first picture.
  - `full_check_fixes.py`: Squirtaquisitor 1x3.3 still hides three toys printed over the others; DTR's "A Member of the MetaCorp Family" line (and the 21x9 headline) moves in from the edge; Matapang 9x16 still picture covers the top of the board; Eji 4x3's picture is 6% larger, so its slide never shows the red behind it; Mr. Stud 21x9's photo slides 330 px instead of 350; Foreign Body 9x16's slogan settles at the size its layout gives it.
- Optional file "Typo" Fix (`optional/TypoFix`).
- `Diagnostics` (0): a summary in the log every 20 seconds, for bug reports.
- The plugin hooks nothing while `red4ext/plugins/AdvertResolution/` holds an Advert Resolution test build, and logs that the folder must go.
