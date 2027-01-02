# Game rules against Ad System Overhaul's rules

How the game handles world ads, street signs and in-world screens, and what the plugin changes. Addresses, offsets and
measurements are on the wiki page `learnings/world-ads-render-into-a-fixed-pool-of-textures-sized-by-screen-coverage`.
Settings are in `[Ads]`, `[Signs]` or `[Plugin]` of `AdSystemOverhaul.ini`.

## Systems

| System | Game | Ad System Overhaul | Setting |
| --- | --- | --- | --- |
| Live ad cap | 50 | none; texture space is the limit | none |
| Ad of an unloaded board | the game looks up a live ad by file and layout and can find another board's; the right one stays live with no board | the lookup answers with the ad that lists the board, so it goes with its board | none |
| Ads going live | in-view pending ads, 7 a frame, under the cap, only with a free texture | 1 to 64 a frame, with no cap | `SpawnsPerFrame` (32) |
| Ad on return | a new random ad | the ad last shown at that place (node position and rotation) | `SameAdOnReturn` (1) |
| Texture pool | 1, 2, 4, 8, 16, 32, 64 textures from 2048 to 32 px; the sizes below 2048 share one 2048 px page | three 2048 px textures; the smaller sizes in one page, sized per plan at 2560x1440 and shifted a size per doubling of the screen's pixel edge (table below) | `PoolSize` (Auto) |
| Page use | a fixed number of rectangles per size | each ad gets a square of the size it needs, cut when it asks and joined again when free; squares given back below 10% free, farthest first | `TileBudget` (1) |
| Wanted size | tier bounds from the screen size when the pool is built, never updated | from the real screen pixels; street sign floor; vehicle display cap | `SignMinSize` (256) |
| Pick | stops at the first free texture smaller than wanted | free list sorted largest first; picks refused when no bigger texture is needed, or the ad is out of view | none |
| Free-size check before a pick | an index test that assumes the game's own pool layout | answered from each free texture's own size | none |
| Upgrades | picked whenever held and wanted differ | only for an ad in view that needs a bigger texture | none |
| Downgrades | the bigger texture is kept | an ad two or more sizes too big moves to a free size between, when another ad needs its size | `ShrinkTextures` (1) |
| Leaving view | the texture is handed back the frame the ad leaves view | ads and signs keep it; it goes only to the passes below, after 119 ticks out of view (about 2 s) | none |
| Texture swaps | the new texture is bound at once and shows its last picture until the ad's draw | the bind is held until the ad's draw; the old texture is held 2 frames | `DrawBeforeShow` (1) |
| Redraws | 7 a frame, first in first out | between the two settings, following the queue; ads that came into view first | `RedrawsPerFrame` (14), `RedrawsPerFrameMax` (255), `RedrawNewFirst` (1) |
| Update budget | 128 boards a frame | unchanged unless set | `UpdateBudget` (0) |
| Animated ads | pause below 8% of the screen | pause below the setting; 0 lets every animated ad in view play | `AnimateAbove` (0) |
| Static or animated | either, by the pick; twins listed twice | the animated twin whenever one exists; Vargas and Tampons, which have none, the static ad | `AnimatedAds` (1) |
| Ad pick | steps through the group's list, skipping ads in use | every ad once; the ad whose closest copy is farthest away; ads showing within 15 m + 2.5 x board size (250 m at most) come last | `AdVariety` (1) |
| Unused ads | Football and Skull are in no list | added to five district lists each and the city-wide list | `UnusedAds` (1, needs `AdVariety`) |
| Copies of one board | the first copy's ad is saved in the shared definition; copies that load later show it | each copy picks its own | `OwnAdPerBoard` (1) |
| Boards set to one ad | always that ad | the same; 1 lets them pick from their list except for the ads of venues, districts and companies with a place of their own, 2 for all | `OverrideSetAds` (0) |
| Board's district | the group the board was placed with | the group of the district area it stands in: ads, fallback and tint; boards on the city-wide list and boards set to one ad keep theirs | `DistrictGroups` (1) |
| Boards the game gives up on | an empty override, an ad id that does not exist, or an ad with no layout or file: the fallback for good | another ad; `Adverts.Kiroshi` and `Adverts.All_Foods` show that brand's real ad | `RecoverStuckAds` (1) |
| Effect textures | 4 small, 3 full-screen, 4 half-screen | 24, 8 and 8 | `EffectTextures`, `EffectTexturesFull`, `EffectTexturesHalf` |
| Test pattern | none | a test pattern in place of live ads, district pictures, stand-ins and printed ads | `TestPattern` (0) |
| Visibility boxes | a node's box move the renderer refuses is marked done: the ad stays on the fallback until its sector reloads | the move is pushed again | `RetryRefusedBoxes` (1) |
| Occlusion | an ad the renderer reports hidden does not go live | optional world-box frustum test instead | `IgnoreOcclusion` (0) |
| Street signs | cap 40, and 20 for signs with an LCD message screen; released out of view but still shown; sized as if square | no cap on either; kept until the sector unloads; floor size | `SignMinSize` (256) |
| In-world screens (elevator panels, computers, vending machine purchase panels) | same pool as ads, no live cap found | same, with the no-need refusals, the scarce scan and the held bind | none |
| Vehicle displays | near full screen from the driver's seat, so a 2048 px texture for the whole drive | at most 1024 px | none |
| Fallback images | shown with no texture or at the cap | unchanged images; bound on an ad whose texture a pass takes | none |
| Ad distance | a box limit of 16000, squared before use, so distance never hides an ad | unchanged | none |

## Pool plans at 2560x1440

| `PoolSize` | Page | 1024 | 512 | 256 | 128 | 64 | 32 px |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Low | 4096x4096, 64 MB | 4 | 12 | 96 | 128 | 128 | 128 |
| Medium | 8192x4096, 128 MB | 8 | 40 | 176 | 128 | 64 | 64 |
| High | 8192x8192, 256 MB | 24 | 72 | 280 | 160 | 96 | 96 |
| Ultra | 16384x8192, 512 MB | 56 | 144 | 400 | 192 | 96 | 96 |

The busiest place seen uses 40 M pixels at 2560x1440. Auto scales that by the screen's pixel count and takes the smallest page that holds it with 10% free: Medium at 1080p, High at 1440p and 3440x1440, Ultra at 4K.

The three 2048 px textures are separate in every plan. With `TileBudget` on, the counts are the page's records and the squares are cut on demand. A plan larger than its page is scaled down to fit. The smallest size keeps at least 64 textures and the next at
least 32.

## Passes that take a texture from an ad out of view

Each ad layer draw runs these in order, then the game's own release. Every pass takes only from
an ad out of view for 119 ticks or more (the in-view demand pass also from a street sign), and binds the fallback on the
ad it takes from.

| Pass | Runs when | Gives to | Limit |
| --- | --- | --- | --- |
| Scarce | every 250 ms, an in-view ad, sign or screen wants 2048 or 1024 px, holds smaller, and none is free | that requester | 2 a scan |
| Low-water | a size below 1024 px with 4 or more textures has fewer free than its mark (count / 32, at least 1) | the free list | 8 a pass, 3 s wait when still short |
| In-view demand | a pick by an in-view ad or sign got nothing, or a spawn found the pool empty | that requester: its exact size for an upgrade, else the closest size | 16 a pass |

## Known gaps

- A shrink frees its texture onto the list, not to the ad that needed the size.
- Screens never note demand and never give a texture up; they reach the big sizes only through the scarce scan.
- Setting the ad layer's release flag also runs the release for the street sign layer. The plugin returns at once there, so
  live signs leave only when their sector unloads.
