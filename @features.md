# Features

## Implemented
- Ads no longer get stuck on the blurry district image after loading, fast travel or a teleport.
- No limit on how many ads are live at once (the game allows 50).
- Each ad is drawn at a size that matches how big it is on your screen.
- More ad textures: a 64, 128, 256 or 512 MB page, picked from the screen's resolution by default.
- Ads keep their texture when you look away, and give it up only after about 2 seconds out of view, when another ad needs it.
- An ad goes away when its board unloads. The game often leaves it live.
- An ad that comes back into view keeps its picture until it is redrawn, instead of flashing the district image.
- An ad that gave its texture up comes back at the size it had, not at the size of the sliver of screen it first covers.
- The same ad comes back when you look at a spot again.
- A new ad shows only once it has been drawn, so a board never shows another ad's picture.
- Ads that come into view are drawn first.
- More ads redrawn each frame when many are waiting.
- Animated ads keep playing at any size on screen (adjustable).
- No limit on how many road name and highway signs are live at once (the game allows 40). Each is at least 256 px so the text stays readable.
- No limit on how many message screens are live at once (the game allows 20), such as the LED panels on road barriers.
- A vehicle's own displays use at most a 1024 px texture.
- A 20 second summary in the log for bug reports (Diagnostics).
- The game's texture tick no longer asks for a new texture every frame for ads and signs that cannot get one.

- Tile budget: every texture size comes out of one shared page, cut to the size each ad needs and joined again when free, so one size no longer runs out while another sits unused.
- Every ad with an animated version shows it (AnimatedAds), so Enable Advert Animations is not needed.
- Joe Tiel's animation, which freezes on its first picture in the game, plays.
- The Vargas and Tampons ads show their static ad: the game has no animated version of them.
- Ad variety (AdVariety): every ad of a board's list comes up equally often, each board takes the ad whose closest copy is farthest away, and an ad already showing on a board nearby is picked last; the larger the board, the farther it looks.
- Boards placed as copies of one board, such as a bank of screens, each pick their own ad (OwnAdPerBoard).
- Boards the game sets to one ad can pick from their ad list instead, off by default (OverrideSetAds). 1 keeps the ads of venues, districts and companies with a place of their own; 2 replaces all of them.
- Boards on another district's ad list show the ads of the district they stand in (DistrictGroups), using the game's own district areas. Boards on the city-wide list, and pinned boards, keep theirs.
- Boards the game gives up on get an ad (RecoverStuckAds): boards set to show one ad with none filled in, and ads whose file or layout is missing.
- The whole ad shows: the game cuts 1% off every side of every ad.
- 33 extra copies of ad boards placed more than once in the same spot are removed (`AdSystemOverhaul_DuplicateBoards.xl`, needs ArchiveXL).
- Boards set to a Kiroshi or All Foods ad id the game lacks show that brand's real ad (`RecoverStuckAds`).
- `TestPattern`: a test pattern in place of live ads, district pictures, stand-ins and printed ads.
- Optional settings menu through Mod Settings: 12 settings, the rest stay in the ini.
- One DLL for game 2.5 and 2.51.
- Optional file, "Typo" Fix: fixes a typo in some ads.
- Two finished ads the game never shows, Football and Skull, join the ad lists (`UnusedAds`).
- More textures for ad effects, so a part of an ad is not drawn without its glitch, wipe or mask (`EffectTextures`, `EffectTexturesFull`, `EffectTexturesHalf`).
- Fixes to the game's own ads, in the main file: the Burrito XXL end card that ran off its screen, Champaradise's small print and the censor bar stuck on its wide still ad, the Samurai skull ad's cut-off symbol and smeared 21:9 picture, a football ad that never played, black strips or a shrunken picture on Vargas, Delamain, Jinguji, Mr. Stud, Night Corp and Tiancha, the cut-off logo of the widest Dynalar, the widest Icon America that never appeared, and a missing picture on a Budget Arms ad and on the live Leelou Beans screens of Immersive Vending Machines.

## Planned

## Known issues
- On game 2.5, ArchiveXL before 1.29 logs `[error]` lines naming `AdSystemOverhaul_DuplicateBoards.xl`: entries for the other game version, skipped.
- The ad texture pool is sized for the resolution set when the game starts: after changing resolution, restart the game.