#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace game::translation {

// A custom skater from a character pack (a skater.ini in a Mods folder,
// parsed by the host in native/game_files.cpp): a clone of an existing
// profile in skater_profile.qb's master_skater_list with a new identity.
// The clone keeps the source's appearance and tricks, so it always
// renders; name_fields / int_fields / str_fields override individual
// profile fields (stance, air, hometown, ...).
struct CustomSkater {
    std::string clone = "hawk";  // the profile Name to clone
    std::string id;              // the new profile's internal name
    std::string display_name;    // shown in the select screen
    std::string first_name;
    std::vector<std::pair<std::string, std::string>> name_fields;
    std::vector<std::pair<std::string, int32_t>> int_fields;
    std::vector<std::pair<std::string, std::string>> str_fields;
    // Character-pack isolation (section 78): when any of these is set, the
    // pack ships its own model/texture files and the patch gives the clone
    // its own CAS part definitions (cas_skater_m.qb), deck entries
    // (decks.qb) and an appearance_<id> struct pointing at them, so the
    // source skater's look is never touched. Mesh/texture values are QB
    // asset strings ('models/skater_m/head_<id>.skin', ...). The profile's
    // default_appearance is switched to the new appearance only when the
    // CAS-side patch succeeds (see BuildPatchedPrx).
    std::string head_mesh;
    std::string shirt_name, shirt_mesh;
    std::string pants_name, pants_mesh;
    std::string body_name, body_mesh;
    std::string shoes_name, shoes_mesh;
    // texture overrides for the donor part's replace/with pair: most
    // donors carry one (Hawk's pants override the baked jeans texture),
    // so a pack naming its own texture here keeps its look on any donor
    std::string head_texture, shirt_texture, pants_texture, shoes_texture;
    std::string board_name, board_mesh;
    std::string deck_name, deck_frontend, grip_texture, deck_texture;
    bool HasIsolation() const {
        return !head_mesh.empty() || !shirt_mesh.empty() || !pants_mesh.empty() ||
               !body_mesh.empty() || !shoes_mesh.empty() || !board_mesh.empty() ||
               !deck_name.empty();
    }
};

// The qb.prx patch the port serves from memory (section 56): the game's script
// archive (data\pre\qb.prx) rebuilt with the port's own script edits, decoded
// and re-encoded with the game's real LZSS - a 4096-byte ring buffer the pair
// bytes address absolutely, prefilled with spaces (Neversoft's compress.cpp,
// recovered from the THUG source line via neversoft-multitool; the distance
// models of sections 51-55 were a wrong family and every build they fed died
// at script load). Two edits ride the rebuild:
//   - an Exit item in the main menu (scripts\skateshop.qb), in both languages:
//     a main_menu_add_item cloned from the menu's own pattern plus a wrapper
//     script that calls the game's GotoXboxDashboard builtin, which the port
//     hooks to quit (src/game/hooks.cpp);
//   - when language is not English, the translation table below: the game's
//     own texts replaced in their plain form, same length and space padded,
//     so no offset inside a script can move. Language is the port's language
//     option: 0 English, 1 Indonesian, 2 Spanish, 3 Brazilian Portuguese.
// Every rebuilt member is decoded again and compared against the plain it was
// built from before anything is served; any surprise and the function fails,
// and the game reads its own unmodified file - the worst case is the stock
// game. Returns the number of translated texts applied (0 for English), or
// -1 when the patch could not be built.
int BuildPatchedPrx(std::vector<uint8_t>& prx, int language,
                    const std::vector<CustomSkater>& skaters = {},
                    int* skaters_added = nullptr,
                    bool* iso_applied = nullptr,
                    int* iso_stage = nullptr,
                    const std::vector<CustomSkater>& rescue = {},
                    int* rescue_added = nullptr);

// The same treatment for one level archive (lon.prx, Alc.prx, ...): the
// level's goal and dialogue texts, from the level table. Returns the
// number of translated texts applied, 0 when nothing applies (English
// included), or -1 when the patch could not be built; on 0 and -1 the
// buffer is left untouched and the game reads its own file.
int BuildPatchedLevelPrx(std::vector<uint8_t>& prx, int language, int* net_restored = nullptr);

}  // namespace game::translation
