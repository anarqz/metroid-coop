# Metroid Dread Online Co-op

<p align="center">
  <a href="https://discord.gg/d6fARnrnvF"><img src="https://img.shields.io/badge/Discord-Join%20the%20community-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join the Discord"></a>
</p>
<p align="center"><b>💬 Find co-op partners, get help and hear about new releases first. <a href="https://discord.gg/d6fARnrnvF">Join us on Discord</a>.</b></p>

Play Metroid Dread together online, up to 4 players. A mod for the Metroid Dread (v2.1.0) PC recompilation, using
its plugin API.

## Features
- Each player has a colour: red, blue, yellow or green. You see the other players as Samus, animated as they play:
  beams, missiles, free aim, laser sight and Morph Ball.
- Doors, enemies and boss fights are shared. Friendly fire is optional.
- Teleport to a player: on the map, press A on their marker (once a minute).
- Room rules set by the host: friendly fire, what happens on death (each on their own, shared death, hardcore),
  teleport on or off.
- Cutscenes: a scene another player already watched is skipped. Players arriving during someone's cutscene wait at
  the door until it ends.

## Requirements
- Metroid Dread v2.1.0 running on the recompilation build with the plugin API, on Windows or Linux (Steam Deck
  included). One zip serves both: each system loads only its own files.

## Install
1. Download `MetroidCoop-<version>.zip` from [Releases](../../releases).
2. Extract it into `<game>_data/mods/coop/`.
3. Start the game and enable the mod in the MODS tab. The game code is rebuilt once with the mod's hook points.

Later updates install from the MODS tab. Under Options, **Updates** picks the channel: Alpha (release candidates
included) or Stable (final releases only).

## Play
Press F1 in game and open the **ONLINE** tab: set your name and player slot, then host or join a room. The host sets
the room rules there.

## Report a bug
Turn on **Debug mode** (MODS tab > Online Co-op > Options), play until the problem happens, then use
**Found a bug?** on the same page. It packs the logs and opens a new issue here.

## Build
The `mod/` folder holds the source:
- `mod.json`: the manifest and hook points.
- `coop_plugin.c`: the plugin, built as `plugin/coop.dll` (Windows) or `plugin/coop.so` (Linux).
- `dread_coop.c`: the co-op module, built as `impl/dread_coop_impl.dll` or `impl/dread_coop_impl.so` and reloaded
  while the game runs.
- `plat.h`: the few system calls the mod makes, for Windows and Linux.

Both builds use the recompilation's `runtime` folder as an include path.

Windows, with the clang that ships with the recompilation:

```
clang -shared -O2 -I <recompiler>/runtime -I mod mod/dread_coop.c -o dread_coop_impl.dll -lws2_32
clang -shared -O2 -I <recompiler>/runtime -I mod mod/coop_plugin.c -o coop.dll
```

Linux, with gcc. Build on a system whose glibc is no newer than the players' (Ubuntu 24.04 works for the Steam Deck):

```
gcc -shared -fPIC -O2 -fvisibility=hidden -pthread -I <recompiler>/runtime -I mod mod/dread_coop.c -o dread_coop_impl.so -lm
gcc -shared -fPIC -O2 -fvisibility=hidden -pthread -I <recompiler>/runtime -I mod mod/coop_plugin.c -o coop.so -ldl
```

## License
GPL-3.0-or-later. See [LICENSE](LICENSE).

Made by Alexandre.
