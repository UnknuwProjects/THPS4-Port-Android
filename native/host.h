#pragma once
// What the Android host's parts share: the window, the app's lifecycle and the shared folder.
// THPS4's folder layout is defined here.
#include <cstdint>
#include <string>
#include <vector>

struct SDL_Window;
union SDL_Event;

namespace host {

// the shared storage's folder for the game, readable and writable with all files access
// (game_files.cpp): the game (.iso or default.xbe + data), the saves (hdd) and the logs live here
inline constexpr const char* kShared = "/storage/emulated/0/THPS4";

SDL_Window* Window();
// the app is in front with a window to draw to; the renderer and the game wait while it is not
bool Foreground();
// counts the times the app came back to the front: the renderer makes its surface again when this changes
uint32_t SurfaceEpoch();
// the window's size in pixels
void WindowPixels(int& w, int& h);
// this phone's own address on the local network (the Wi-Fi LAN address a System
// Link host shares with its guests), dotted IPv4; empty when there is none
std::string LocalAddress();

}  // namespace host

namespace input {
struct Pad;
// main thread: a controller plugged in or out (native/input.cpp keeps the pads)
void OnPadEvent(const SDL_Event& e);
// when a gamepad, keyboard or mouse last produced input, in SDL ticks (the touch controls
// hide for whichever device was used most recently)
uint64_t LastExternalActivity();
}  // namespace input

// The in-game UI's input side (native/ui.cpp): SDL's touches, mouse and keys into ImGui's
// IO, fed from the main thread's event dispatch. NewFrame runs on the render thread inside
// the renderer's RenderUi (native/vulkan.cpp), itself gated on a UI being up.
namespace ui {
void OnEvent(const SDL_Event& e);
void NewFrame(float width, float height);
// the device that last drove the UI: 0 touch, 1 gamepad, 2 keyboard/mouse (the panel
// shows each device its own hints)
int LastDevice();
// a UI sprite's ImGui texture id (the Vulkan descriptor set, as an integer), loaded
// from the app's assets/touch by the renderer at startup; 0 when the sprite is
// missing, and the caller draws its own fallback
uint64_t UiImage(const char* name);
// the renderer registers its sprite lookup here at startup (its registry
// lives in an unnamed namespace no other file can name)
void SetImageLookup(uint64_t (*fn)(const char*));
}  // namespace ui

namespace app {
// Builds the patched qb.prx (the main menu's Exit item, plus the Indonesian
// texts when the language setting asks) and registers it as the in-memory
// substitute the game reads instead of its own file (native/game_files.cpp,
// src/common/translation.cpp). Runs when the game is found and again when the
// panel's language changes; the game reads the file as it boots, so a change
// applies from the next start.
void PrepareTranslation();

// The mod loader (native/game_files.cpp, docs/MODS.md): files in a Mods
// folder beside the game, laid out like the disc (data/...), are served
// from memory in place of the game's own files. LoadMods runs once when
// the game is found, before the translation patch is registered (the
// patch keeps data\pre\qb.prx); ModsSummary is the panel's one-line
// report of what was loaded.
void LoadMods();
std::string ModsSummary();
// The mod set's fingerprint (section 137): a hash over the enabled packs
// in priority order - names, every loaded file's path, size and content
// CRC, skater.ini contents, texture listings. Two phones with the same
// mods produce the same value; rooms carry it so players can see a
// mismatch before they join. 0 until LoadMods has run.
uint32_t ModsSetHash();
// The base game's fingerprint: for an ISO, its size plus content samples;
// for extracted files, the data listing (names + sizes). The XBE itself
// is already pinned by SHA-1 at boot, so this covers the rest of the disc.
uint32_t BaseDataHash();
// For mod sharing (section 137): the Mods folder itself, the enabled
// packs as (key, folder) in load order, and every pack key on disk
// (enabled or not).
std::string ModsRoot();
std::vector<std::pair<std::string, std::string>> ModPackDirs();
std::vector<std::string> AllPackKeys();

// The music import (native/soundtrack.cpp): builds the Xbox dashboard
// soundtrack database (ST.DB) and song tree on the emulated E: drive
// from the .wma files in the shared folder's Music folder, so the game's
// own Soundtrack option plays them. Runs when the game is found.
void PrepareSoundtrack();
std::string SoundtrackSummary();

// Texture mods (native/vulkan.cpp): replacements are PNGs named by the
// original texture's content hash in the Mods folder's Textures folder;
// dumps (game::Opt().dump_textures) land in the shared folder's
// Textures/Dump. Set once from FindGame; the summary feeds the panel.
void SetTextureModDirs(const std::vector<std::string>& replacements, const std::string& dump);
std::string TextureModSummary();
std::string GpuDriverSummary();  // the active Vulkan driver (system or a custom .so)
}  // namespace app

// The on-screen controls (native/touch.cpp): a floating left stick, a D-pad, the face
// buttons, the shoulders and Start/Back, drawn over the picture and merged into the pad
// of whichever port the player assignment gave them (native/input.cpp).
namespace touch {
// main thread, every input event; true when the touch controls took it
bool OnEvent(const SDL_Event& e);
// the touch controls' buttons and stick onto a pad, before the game reads it
void Apply(int port, input::Pad& pad);
// inside the ImGui frame: the controls over the picture
void Draw();
// forget every finger the controls think is down: the stick, the
// buttons and the tap candidates. Used when the layout editor opens
// or closes, so a button held (or stranded) across the transition
// cannot fire into the menu underneath
void ResetTouchState();
}  // namespace touch
