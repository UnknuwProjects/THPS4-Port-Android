#pragma once
#include <cstdint>
#include <string>

// "My Music", a playlist of the player's own beside the game's soundtrack: every
// song the phone's own codecs can read in the shared folder's Music folder (mp3,
// m4a/aac, ogg, opus, flac, wav - not .wma, which stays the game's own custom
// soundtrack's format, native/soundtrack.cpp), played by the host itself
// (native/mymusic.cpp) and added to the DirectSound mix. While it plays, the
// game's own soundtrack is ducked to silence through the game's own music
// volume (game::MusicDuckFrame, section 74), so the two never play together.
// Which of the two plays is
// game::Opt().music_source; the launcher's switched-off tracks (music_disabled)
// are honoured here too.
namespace mymusic {

constexpr uint32_t kSourceGame = 0, kSourceMine = 1;  // game::Opt().music_source's values

void Start(const std::string& dir);  // finds the songs and starts the decoder thread
void OpenGate();  // the game's main menu was reached: playback may be heard from
                  // here on (section 156 - nothing plays while the app boots,
                  // through the intro and the loading screens)
bool HasSongs();
std::string NowPlaying();  // the song playing, "Artist - Title" when the name says both
std::string Summary();     // one line for the panel: how many songs, of what kind
void Next();               // end the song being decoded now, play the next

// The mini player's view and controls (the panel's Music page, section 81):
// the playlist is the Music folder's enabled songs in play order - the game's
// own Soundtracks screen cannot list them (the guest only knows its WMA
// database), so this page is My Music's playlist.
struct TrackInfo {
    std::string label;  // "Artist - Title", or the file's stem
    bool current = false;
};
std::vector<TrackInfo> Tracks();  // a snapshot of the playlist
int CurrentIndex();               // the playing track's index in Tracks(), or -1
double PositionSeconds();  // seconds of the playing song heard so far (section 170)
double DurationSeconds();  // the playing song's length in seconds, 0 when unknown
void PlayIndex(int index);        // end the song being decoded, play Tracks()[index]
void Prev();                      // end the song being decoded, play the previous one
void SetPaused(bool paused);      // pause holds the decoder and fades the mix out
bool Paused();
void Mix(float* out, uint32_t frames);  // audio thread: adds interleaved stereo frames
                                        // at audio::kRate to the mix, faded by its ramp
void SetGameMusicLevel(float level);    // the game's own Music Volume as 0..1, published
                                        // by game::MusicDuckFrame each frame; Mix follows it

// The game soundtrack's now-playing (section 196): the game streams
// its songs out of music_wma.wad, and the file layer reports every
// read's offset (NoteGameWadRead, from NtReadFile). Each song owns
// a fixed range of the archive (its entry in music_wma.dat), so
// the range the reads are streaming through names the song.
// GameTrackIndex returns the song's place in the panel's game
// playlist (the order in menu.cpp's table), or -1 when the reads
// are in one of the archive's non-song streams or none have come.
void NoteGameWadRead(uint32_t offset);
int GameTrackIndex();

}  // namespace mymusic

struct X86Context;

namespace game {

// Per frame from D3DDevice_Swap (sdk/runtime/xdk/d3d8.cpp, LOCAL_PATCHES
// section 74), on the sister port's MusicFrame pattern: while My Music is the
// source, the game's music volume global (0x1AC440, the float the SetMusicVolume
// builtin drives) is held at 0 through the game's own setter (sub_0002C0A0, the
// call the builtin itself makes after parsing its parameter), and the player's
// own value is given back when the source returns to the game. The player's
// value is re-read every frame, so moving the game's Music Volume slider while
// ducked changes what is restored - and what My Music itself plays at, through
// mymusic::SetGameMusicLevel.
void MusicDuckFrame(X86Context& ctx);

}  // namespace game
