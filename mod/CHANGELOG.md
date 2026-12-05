# Changelog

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
