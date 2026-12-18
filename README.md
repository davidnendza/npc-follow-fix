# NPC Follow Fix

Following NPCs ("Follow me") stop getting stuck and stop giving up on you.

- A breadcrumb straight above or below the NPC counts as reached (the game needs it within 0.5 m including height,
  so a step up of 1 m made the NPC run back and forth under it).
- Stuck for 1 s: the NPC jumps toward the next breadcrumb, the way you would (rails, fences, kerbs).
- Stuck on a breadcrumb for 2 s: the NPC is lifted onto it (small hops only, up to 2.5 m up / 3 m across, or up to
  6 m across when the breadcrumb is more than 1 m below, because you jumped down off something). This works on boats
  too (an NPC that fell through a hatch); there it is set 25 cm above the deck so it can't start inside it.
- Still stuck at 3.5 s: that breadcrumb is skipped. After 3 skips in a row with nothing reached, the NPC is moved
  onto the next breadcrumb instead.
- The same breadcrumb in front for 8 s (for example the seat you got out of again): it's skipped.
- Shortcut: when a later breadcrumb is within 2.5 m of the NPC (at about its height) and the path in between is a real
  detour (at least 6 m, and 2.5 times the straight distance), the older ones are dropped, so it heads on from there
  instead of retracing the whole way you went. Walking round a hatch doesn't count, so it won't cut across the hole.
- More than 8 m behind: the NPC walks after you along the path you walked; if it makes no progress for 10 s it's
  moved to the next spot you stood on. If you drove, sailed, swam or flew off, it waits where it is and carries on
  when you're back on foot nearby.
- Swimming: breadcrumbs more than 2 m below a swimming NPC (your sunk boat) are dropped at once, and no lift or move
  ever puts an NPC below sea level.
- The game's own "give up" never ends the follow. Telling the NPC to stop, carrying it, or a mission still does.

Multiplayer: switches itself off while other players are connected (follow state isn't synced between players yet).

Install: in the SWML launcher open the Community tab, find NPC Follow Fix and install it, then start the game through
SWML. Or download `npc_follow-<version>.zip` from the releases (https://github.com/davidnendza/npc-follow-fix/releases),
click Add Mods... in the SWML window and pick the zip.

Settings: change them in the SWML launcher (each one explains itself there); they take effect the next time the game
starts. Defaults are in `settings.default.ini`, allowed values in `settings.schema.json`.
Log: `%LOCALAPPDATA%\swml\logs\mods\npc_follow.log`.

Made for game build 0x6b21ad68 (Stormworks v1.15.33, 2026-12-16; v1.15.32 needs version 0.2.2). From 0.2.4 it finds the
game code it needs at start, so it keeps working after a game update unless that code changed. It checks that code and
switches itself off if it can't find it or it looks different.

Changes:
- 0.2.5: the mod no longer asks Windows for the game's module handle (GetModuleHandle) when it starts its address
  search; it uses the SWML SDK's game_base() instead, which SWML's publishing checks require. Nothing else changed.
- 0.2.4: game addresses are now found at run time, so the mod keeps working after a game update unless the code it
  relies on changed.

Licence: MIT. See LICENSE.
