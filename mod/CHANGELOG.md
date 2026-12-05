# Changelog

## 0.2.0-rc.3
- New room rule, "Stronger enemies per player" (off by default): enemies get 25% more energy and deal 25% more
  damage per player in the session. 2 players: x1.5, 3: x1.75, 4: x2 (an enemy that takes 3 shots takes 6, and
  hits twice as hard). Damage from heat, lava and other players is not changed.
- Servers on your network show under CONNECT (ONLINE > Connection, Join): name, address, players and whether they
  are in a game. JOIN connects. The game looks on UDP 27100 across your network (every address of its /24) while
  that page is open, and a host answers only from the local network.
- Linux: the mod runs natively on the Linux build of the game (Steam Deck included). The release zip carries both
  the Windows and the Linux files; each system loads its own.
- Joining plays on the host's save. Connect from the main menu; a join screen follows:
  - "Waiting for host to start a game" while the host is at the menu,
  - "Syncing game state..." while the host's save comes over,
  - "Joining host game...", and you are in.
  B leaves the join screen (you stay connected); press A on the title to come back to it. While you are connected,
  SAMUS FILES does not open: your own saves are put aside and come back when you leave the session (after a crash
  too, at the next start).
- When the host saves, the players in the game get that save: a Continue or a Game Over takes them to the host's
  save point.
- One colour per player. Picking a colour someone else has asks them: they hold - to swap, or it stays theirs.
  A player who joins with a taken colour gets a free one.
- Fixed: starting the game (or the mod reloading) at the main menu could count as a death and, with shared death,
  take the other players down.
- Fixed: enemies near a cutscene (the melee tutorial, for example) stayed out of the sync for good, so each game ran
  its own. They are synced again 2 s after the cutscene; only tutorial enemies keep a copy per game.
- Fixed: a tutorial's enemy (the Bigfist of the melee counter tutorial) could stand frozen: the tutorial was shared
  like a cutscene (skipped for a player when someone else had done it). Each player now plays their own tutorials.
- Fixed: a crash ("Unsupported instruction 00000000 at 0") when the mod updated itself during a session: the other
  players' Samus are now kept instead of made again.
- Fixed: with 3 or more players the minimap made the players' name labels again every second.
- Fixed: with 3 or more players an enemy could ignore the player next to it: the game running it compared its own
  player with only one other player. Each enemy now goes to the game of the nearest player in the room, and every
  game listens to whichever game runs it.
- Fixed: a player loading a room no longer shows as "left" and "joined" again.
## 0.2.0-rc.2
- Up to 4 players on screen: every other player has their own Samus and Morph Ball, HUD card and minimap marker.
  Teleport goes to the player whose marker you pick.
- The ONLINE tab has pages: Player (name, colour), Connection and Room rules.
  - Host: open or close a server. Nothing goes online until you do.
  - Join: type the server's address:port and connect.
  - Lobby: everyone in the session. The host can kick or ban a player (and let them back or unban later); anyone
    can mute a player's chat.
- Friendly fire: a shot or missile stops on the first player it reaches. With friendly fire off, shots pass through
  players as before.
- Enemies go after the nearest player.
- Fixed: a crash after a shared death with 3 or more players.
- Fixed: wrong text in some room rule labels and notices.
## 0.2.0-rc.1
- Online co-op for up to 4 players. Each player has a colour: red, blue, yellow or green.
- You see the other players as Samus, animated as they play: beams, missiles, free aim and the laser sight, Morph Ball.
- Doors, enemies (each one runs in one player's game and is mirrored in the others) and boss fights are shared.
- Friendly fire is optional.
- Teleport to a player: on the map, press A on their marker, once a minute. It's a room rule and on by default.
  Turning it off can leave a player stuck behind a path someone else closed.
- On death, one of: each on their own, shared death (one falls, everyone goes back to their checkpoint), or
  hardcore (for now it plays like shared death).
- Cutscenes:
  - A scene already watched by another player is skipped.
  - Players arriving during someone's cutscene are held at the door until it ends.
  - The other players are hidden during your own cutscene.
- The ONLINE tab in the F1 menu sets up the session and the room rules; player cards show on the HUD.
- Debug mode (Mods > Online Co-op > Options) logs everything to metroidcoop.log; the last 4 runs are kept.
- Fixed: a crash after loading the last checkpoint.
