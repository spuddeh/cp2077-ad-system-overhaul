Ad System Overhaul 1.2.0

Keeps world ads showing the live ad instead of the blurry district fallback image, and draws ads and street signs at a resolution matched to your screen.

Requires
- Cyberpunk 2077 2.5 or 2.51
- RED4ext
- ArchiveXL, for AdSystemOverhaul_DuplicateBoards.xl and the settings menu's text
Optional
- Mod Settings 0.2.31 or newer, for a settings menu in the game

Install
Extract into the game folder, or install the zip with a mod manager. The plugin goes to red4ext/plugins/AdSystemOverhaul, and these files go to archive/pc/mod:
- AdSystemOverhaul_AdFixes.archive: fixes mistakes in the game's own ads. The Burrito XXL end card no longer runs off tall screens.
- AdSystemOverhaul_AdFixes.archive.xl: the settings menu's text.
- AdSystemOverhaul_DuplicateBoards.xl: removes 33 extra copies of ad boards the game places more than once in the same spot.
The optional "Typo" Fix download adds AdSystemOverhaul_TypoFix.archive: it fixes a typo I found in some ads while working on this.
Upgrading from an Advert Resolution test build: delete the red4ext/plugins/AdvertResolution folder and the three AdvertResolution_ files in archive/pc/mod. While that folder is there, this mod hooks nothing and says so in its log.

Other ad mods
- Enable Advert Animations is not needed: AnimatedAds does the same. Remove it, otherwise AnimatedAds=0 does not turn animations off.
- World Advert Configurator is not needed for ad variety or district ads (AdVariety and DistrictGroups). If you keep it, set its distance to 1: at its default of 5, boards load far past the point where the game swaps in their low detail stand-in, and the two flicker against each other. Its Override Randomizer option also replaces every ad the game sets on a board, venue and company ads included. Turn it off and reload your save if you want OverrideSetAds to decide.

Below 1440p
At a window height under 1440, the game uses half-size ad images. Always Best Quality makes it use the full-size ones. At 1440p and above the game already uses the full-size images.

Settings (AdSystemOverhaul.ini, beside the DLL)
With Mod Settings installed, change AnimatedAds, AdVariety, UnusedAds, SameAdOnReturn, DistrictGroups, OwnAdPerBoard, OverrideSetAds, TestPattern, LiveAdCap, PoolSize, AnimateAbove, LiveSignCap, SignMinSize and Diagnostics in its menu. Their lines in the ini are ignored. The other settings are always read from the ini.
Saved changes apply while the game runs, except Diagnostics, PoolSize, TileBudget, UpdateBudget and the EffectTextures settings, which are read when the game starts. After changing TestPattern, load a save or restart. The ad textures are sized for the resolution set when the game starts: restart after changing resolution.
- Diagnostics: 1 writes a summary to the log every 20 seconds, for bug reports. Costs a little performance. 0 logs only start-up and errors.
- LiveAdCap: the most ads drawn live at once, up to 1024. The game's own limit is 50.
- LiveAdTarget: above this many live ads, ads out of view for a few seconds are let go, longest gone first, until 20 under it. 300 by default, 0 turns it off.
- RetryRefusedBoxes: 1 keeps ads from getting stuck on the fallback image after loading, teleporting or fast travel.
- IgnoreOcclusion: 1 draws every ad in view live, including ones behind buildings. Costs more. Off by default.
- SpawnsPerFrame: how many ads may go live in one frame, 1 to 64. 32 by default, the game uses 7.
- RedrawsPerFrame and RedrawsPerFrameMax: the least and most live ads redrawn each frame, 1 to 128 and 1 to 255. Each frame redraws every ad waiting, kept between the two. 14 and 255 by default, the game uses 7.
- AnimatedAds: 1 shows every ad that has an animated version as the animated one. 0 lets the game pick the static or the animated version.
- AdVariety: 1 gives every ad of a board's list the same chance, and picks the ad whose closest copy is farthest away. An ad already showing on a board nearby is picked last. Nearby grows with board size. 0 uses the game's order.
- UnusedAds: 1 adds two finished ads the game never shows, Football and Skull, to the ad lists. Needs AdVariety.
- TestPattern: 1 replaces every ad with a test pattern, for playing with no ads on screen: boards, posters and vending machines. Neon shop signs and some distant boards keep theirs. Off by default.
- DistrictGroups: 1 gives a board placed with another district's ads the ads, district image and tint of the district it stands in. Boards on the city-wide list and boards set to one ad keep theirs. Changes apply to boards that load after them.
- RecoverStuckAds: 1 gives an ad to boards the game gives up on and leaves on the blurry district image: boards set to show a single ad with none filled in, boards set to a Kiroshi or All Foods ad the game does not have, and ads whose file or layout is missing. 0 leaves them blurry, as the game does.
- SameAdOnReturn: 1 shows the same ad again when an ad that went back to the fallback image goes live again. 0 lets the game pick a new one each time.
- OwnAdPerBoard: 1 lets boards the game places as copies of one board, such as a bank of screens, each pick their own ad. More ads are live at once. 0 lets a copy that loads later show the same ad, as the game does. Boards set to one ad keep it.
- OverrideSetAds: 1 lets boards the game sets to one ad, such as walls of the same drink ad, pick from their ad list instead. Ads for a venue, district or company with a place of its own (Lizzie's, Arasaka, Dynalar) stay, and so do ads in no list, such as a shop's own. A mission board set to an ordinary ad changes. 2 changes all of them, so a shop, venue or mission can show the wrong ad. Vending machines keep theirs. Off by default.
- ShrinkTextures: 1 moves an ad on screen to a smaller texture when it needs one two or more sizes smaller and another ad on screen needs the size it holds.
- DrawBeforeShow: 1 shows an ad's new texture only once the ad has been drawn into it.
- RedrawNewFirst: 1 draws an ad or street sign that comes into view before the others waiting.
- PoolSize: the video memory set aside for ad and street sign textures. Small 64 MB, Medium 128 MB, Large 256 MB. A larger page holds more textures of every size, so more ads stay sharp in busy places. Auto uses Medium, or a larger page when your resolution needs one.
- TileBudget: 1 shares the page between every size: each ad gets a square the size it needs, cut when it asks and joined again when free. 0 keeps a fixed number of textures of each size, as the game does.
- UpdateBudget: how many ads and street signs the game updates each frame, counted in boards. 0 keeps the game's 128.
- AnimateAbove: the share of the screen, in percent, an animated ad in view needs to keep playing. 0 by default: every animated ad in view plays. The game uses 8. Set 8 if you lose frames in busy areas.
- EffectTextures, EffectTexturesFull and EffectTexturesHalf: how many textures ad effects such as glitches and wipes can use, small, full-size and half-size: 4 to 64, 3 to 16 and 4 to 32. Too few, and parts of an ad flicker. 24, 8 and 8 by default, the game uses 4, 3 and 4.
- LiveSignCap: the most street signs drawn live at once, up to 255. The game's own limit is 40.
- SignMinSize: the smallest texture a street sign uses, in pixels. 256 by default, so signs should stay readable when you drive past. 0 uses the size the game picks.

Reporting
Turn on the detailed log: with Mod Settings, "Detailed log" under Bug reports on the Ad System Overhaul page. Without it, Diagnostics=1 in the ini. Restart the game, play until it happens, then send the newest adsystemoverhaul log from red4ext/logs in the game folder. With MO2 it is in the overwrite folder.
If an ad still looks blurry or flickers, say where it was and include a screenshot.
Expected on game 2.5: ArchiveXL before 1.29 writes a few [error] lines naming AdSystemOverhaul_DuplicateBoards.xl to its log. The file covers 2.5 and 2.51, and the entries for the other version are skipped.
If a board still flickers between two different ads, send its location (the teleport line from the CET console or World Builder) and a short video.
On a different game version the plugin changes nothing and its log says so.
