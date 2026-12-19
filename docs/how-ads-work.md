# How world ads work in Cyberpunk 2077, and where they break

## The short story

An ad is not a picture stored on the billboard. The game draws it live, every so often, into a texture
borrowed from a small shared pool. Until that happens the billboard shows a generic district picture
(the **fallback**). Every problem players see comes from one step of that chain being slow, full or skipped.

## The life of one ad

```text
  Far away: baked proxy mesh (a fixed picture, streams to ~700 m)
        |
        v
  Ad node streams in (each has its own distance; 79% within 100 m)
        |
        v
  +--> Shows the district FALLBACK picture <----------------------+
  |     |                                                         |
  |     v                                                         |
  |   Renderer says "visible"? ---- no -------------------------->+
  |     | yes                                                     |
  |     v                                                         |
  |   Free live slot? (game: 50, mod: 512) ---- no -------------->+
  |     | yes                                                     |
  |     v                                                         |
  |   Pick an ad from the district's group (mod: AdVariety)       |
  |     |                                                         |
  |     v                                                         |
  |   Borrow a texture sized to its area on screen -- pool empty->+
  |     |
  |     v
  |   Wait in the redraw queue (game: 7 drawn a frame, mod: 14 to 255)
  |     |
  |     v
  |   LIVE AD ON SCREEN --- grows 2x on screen --> asks for a bigger texture
  |     |
  |     v
  +-- Sector unloads: ad gone. Next time, a new random pick.
```

Three things to notice:

1. **The ad is chosen only at the "pick" step.** Before that, no ad is chosen, so the fallback cannot
   show it. Each time it goes live it can be a different one.
2. **Every arrow back to the fallback is a way to break.**
3. **Distance is not one of the tests.** Ads go live at 25 m or 300 m alike once they are streamed and seen.

## The texture pool

All ads and street signs on screen share one pool. Big textures are rare, small ones plentiful.

```text
  size:   2048   1024   512   256   128    64    32  px
  count:     1      2     4     8    16    32    64      (the game's 127 textures)
```

Ad System Overhaul keeps three 2048 px textures and plans the rest for the screen: at 2560x1440 the default 128 MB
page holds 8 / 40 / 176 / 128 / 64 / 64 textures from 1024 to 32 px. With `TileBudget` (on by default) the page is
cut into squares of the size each ad needs, so no size runs out while another sits unused. `docs/game-vs-mod.md` has every plan.

- An ad asks for the size that matches its area on screen. A small far ad wants 32 or 64 px.
  A billboard filling the windscreen wants 1024 or 2048.
- If that size is taken, it gets **the next smaller free one**, up to six sizes down. That is a blurry ad.
- If nothing is free, it shows the fallback.
- It asks again for a bigger one **only when it has doubled in size on screen**. An approaching ad steps
  64, 128, 256, 512, and looks soft just before each step.

## Where it breaks

**1. Ad stuck on the district picture, even up close.**
After a load the renderer gets more visibility-box moves than its limit (16,384 a frame) and refuses the
rest. A refused ad's box stays at the world origin, so it never counts as "visible" until its sector
reloads. *Fixed: `RetryRefusedBoxes`.*

**2. Ads take longer to load the longer you play; dense areas stay on the fallback.**
The game holds 50 live ads and in 2.5 never releases one that is out of view, so the slots fill and stay
full. *Eased: `LiveAdCap` 512 (up to 1024). When the cap is full and an ad you are looking at is waiting, the
farthest ad out of view gives up its slot. Above `LiveAdTarget` (300), ads out of view for a few seconds are let go
too, longest gone first, until 20 under it.*

**3. Big ads soft at 1440p and 4K.**
The size thresholds are set for 1920x1080 and never updated for the real screen, so ads ask for textures
that are too small. *Fixed: sized from the real screen.*

**4. Ads soft in busy spots.**
The few big textures are taken, so ads get smaller ones. *Eased: `PoolSize` (a 64, 128 or 256 MB page), `TileBudget`
(one page shared by every size), and out-of-view ads give a texture back after about 2 s out of view when an ad in view needs one.*

**5. Ad sharpens in visible steps as you approach.**
The game only re-picks at double the size. *Measured: the game already upgrades an ad as soon as it crosses a size boundary, so this step is not visible in
practice.*

**6. Ad shows a lower resolution or the fallback for a moment, then catches up.**
Only 7 ads are drawn a frame. Animated ads and big ad counts queue up behind that. *Eased: `RedrawsPerFrame`
14 to `RedrawsPerFrameMax` 255 a frame, following the queue, and `RedrawNewFirst` draws ads that came into view first.*

**7. Billboard changes picture twice on approach.**
A far billboard is a baked proxy. Up close it becomes the ad node, shows the fallback, then a random ad.
*Streaming design, outside this mod.*

**8. Ad is different after looking away and back.**
A released or reloaded ad is picked again at random. *Fixed: `SameAdOnReturn` brings back the same ad.*

Already tried: a node ad goes live only after one frame on screen, since the renderer answers for the
last frame. Spawning from the game's predicted turning view made no visible difference and tripled live
ads, so the plugin does not do it.

## What happens in a busy street

```text
  +------------------ 512 live slots: FULL ------------------+
  |  ads that asked first, some of them far away             |
  +----------------------------------------------------------+
            |  released when out of view: at the cap, or above LiveAdTarget
            v
       a slot frees  ------>  the near ad you are looking at goes live

  Until then the near ad shows the fallback.
```

Slots go to whichever ads asked first, not the nearest ones. In a dense spot that is why a far ad can be
live and sharp while a near one still shows the fallback.
