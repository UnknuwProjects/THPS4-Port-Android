# Changelog

[English](CHANGELOG.md) · [Bahasa Indonesia](CHANGELOG.id.md) · [Español](CHANGELOG.es.md) · [Português](CHANGELOG.pt.md)

What changed in each public release of THPS4 Android, newest first.

## 1.2.1 - 29 December 2026

- **4:3 aspect ratio fixed.** Choosing 4:3 now gives a true 4:3 picture instead of a squeezed widescreen image. Restart the game once after changing the aspect ratio.

## 1.2.0 - 7 December 2026

- **Custom 3D models for character packs.** A pack can ship its own model for every part of the skater: head, torso, legs, body, shoes and the board shape. The original skater is never touched.
- **Texture overrides that stick.** Packs can point a stock skater's repaint texture at their own art with head_texture, shirt_texture, pants_texture and shoes_texture.
- **OBJ model converter.** tools/model_converter.py turns a Wavefront OBJ into a game model, with bone groups for animation and PNG texture baking. See docs/MODS.md.
- **Example mods included.** ModPohonSawit.zip is a palm tree skater riding a log raft; ModContohLengkap.zip shows numbered rainbow textures, a reshaped body and a custom skater voice. Both carry their own guide inside.

## 1.1.0 - 30 November 2026

- **Spanish and Brazilian Portuguese.** The whole game, all 2,632 texts, plus the panel and launcher, now speak Spanish and Brazilian Portuguese alongside English and Indonesian.
- **Level texts translated.** Goal dialogs, names and descriptions in every level, 610 texts, are translated too.
- **Every setting lives inside the game.** Port Settings in the Options menu holds graphics, controls, button mapping, touch layout, music, cheats and about, in its own submenus.
- **Play Online from the game's own menu.** Create or join a named room before picking your skater, with a Server or LAN choice. No addresses to type.
- **System Link, up to 8 players** over LAN and Wi-Fi. The guest presses Start once and lands in the host's level.
- **Built for weaker phones.** A low-end preset, dynamic resolution and a 90 FPS cap.
- **Crash records.** If the game closes on its own, it writes a crash record into thps4.log first.
- **Repacked copies no longer boot.** The game checks its own signature at startup and stops if it is not the official one.

## 1.0.3 - 19 November 2026

- **Unlock All Levels works.** It now flips the same switch the game's own cheat code flips.
- **New cheats: Infinite Cash and Full Pro Points.** Cash held at 999,999, Pro Points at the full 190. Choices are saved.
- **Touch controls behave in 2-player games.** On-screen buttons stay for the player who needs them, each with its own transparency.
- **The mouse is a real right stick**, with captured movement and a sensitivity slider.
- **Panel scrolling and gamepad navigation** work the way they should.
- **Updates download inside the launcher**, with a progress bar and live speed, then hand over to the phone's installer.

## 1.0.2 - 19 November 2026

- **2P Online no longer splits mid-session.** The game waits for the other phone instead of guessing its inputs. A session only ends after 20 seconds of silence, and the panel says why.
- **Sharing a game is one tap.** Copy buttons for your host code and IP, and a Paste button where you enter a code.
- **30 FPS mode keeps the game's speed.** The cap limits what reaches the screen, not the game itself. The FPS meter counts frames that reach the screen.
- **Cheat settings are saved** between sessions.

## 1.0.1 - 19 November 2026

- **Fixed a black screen on Vulkan 1.1 phones**, for example the Galaxy S9. The renderer required a Vulkan 1.2 function it never used; it now sticks to the Vulkan 1.1 baseline.

## 1.0.0 - 19 November 2026

First public release.

- The full game: career, free skate, create-a-skater, split-screen 2P. Game data is not included; the port reads your own game data or ISO from the THPS4 folder.
- **Launcher: Import ISO** finds an ISO on your storage and moves it into the THPS4 folder.
- **In-game Port Settings** in the game's own Options menu: graphics, language, credits.
- **Full Indonesian translation**, 2,632 texts, plus English.
- Settings panel and performance overlay (L3+R3): FPS, GPU, CPU, RAM, battery.
- Mod support: character packs, texture packs, custom music.
- Cheat panel with all 19 of the game's own cheats plus unlock extras.
- Save protection: saves made with a mod skater keep loading after the mod is removed.
- System Link multiplayer plus experimental 2P Online.
