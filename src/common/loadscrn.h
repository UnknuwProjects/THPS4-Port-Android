#pragma once

#include <cstddef>
#include <cstdio>

// The port's own loading screens for Main Online rooms (section 310).
// The game loads its two System Link screens from
// data\images - the host variant and the joiner variant - and a room
// session shows whichever fits the player's role. While one of the
// port's rooms is running, the bridge serves its own artwork for
// those two files from memory instead: the same screens rebuilt with
// the port's wording, in the player's language, over the game's own
// level art. Outside a room nothing is served and the stock System
// Link flow keeps the stock screens.
//
// The artwork ships in the app's assets under loadscrn/, one file
// per role and language, each the exact size of the stock file it
// stands in for. Picking is a pure decision so it can be checked on
// the host: given whether a room is active, the player's role in it
// and the language setting, it fills in the asset to load and the
// disc path to serve it under. It returns false when no room is
// active - the caller then clears any serving it set up earlier.
namespace game {

inline bool PickOnlineLoadscrn(bool room_active, bool is_host, int language,
                               char* asset, size_t asset_cap, char* disc,
                               size_t disc_cap) {
    if (!room_active) return false;
    static const char* kLang[] = {"en", "id", "es", "pt"};
    const char* lang = kLang[language >= 0 && language <= 3 ? language : 0];
    if (is_host) {
        std::snprintf(asset, asset_cap, "loadscrn/ours_host_%s.img.xbx", lang);
        std::snprintf(disc, disc_cap, "data\\images\\loadscrn_system_link_x.img.xbx");
    } else {
        std::snprintf(asset, asset_cap, "loadscrn/ours_client_%s.img.xbx", lang);
        std::snprintf(disc, disc_cap, "data\\images\\loadscrn_system_x.img.xbx");
    }
    return true;
}

}  // namespace game
