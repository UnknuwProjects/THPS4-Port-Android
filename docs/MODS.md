# Mods

The port has a mod loader. Game files placed in a **Mods** folder beside
the game replace the game's own files when the game starts - the game
reads the mod's copy from memory and never knows the difference. Nothing
in the game folder or the disc image is ever written to.

## Where

Create a folder named `Mods` next to the game (the same folder that
holds the game's files or its `.iso`, usually `THPS4/` on the phone's
storage). Inside it, mirror the game's own folder layout - every file
must sit under a `data` folder at the same relative path the game uses:

```
THPS4/
  THPS4.iso            (or the extracted game files)
  Mods/
    data/
      streams/
        wma/
          music_wma.wad      <- an example: a repacked soundtrack archive
      ...                    <- any game file, at its real path
```

If you are not sure of a file's path, look at the extracted game files:
the path inside the game folder is the path inside `Mods`.

## Packs

A mod can also live in its own subfolder, as long as the subfolder
itself holds a `data` folder:

```
  Mods/
    MyDeckPack/
      data/ ...
    CoolTextures/
      data/ ...
```

Packs load in name order after anything placed directly in `Mods`;
when two mods replace the same file, the later one wins. Every file
loaded is written to `thps4.log`, and the panel's About page shows how
many files were loaded and lets you turn mods off entirely
(**Enable mods**). Changes apply on the next start.

A subfolder also counts as a pack when it holds a `skater.ini`, a
`Textures` folder, or a `mod.ini` instead of (or beside) `data`.

## The launcher (managing mods and music before the game starts)

The app now opens on a launcher, like the sister ports' front ends:

- **Home** - the game folder's status, the language choice
  (English / Bahasa Indonesia), summaries, and the Launch button.
- **Mods** - every pack with a switch and a priority order: the
  higher a pack sits in the list, the more it counts, so where two
  packs change the same file the upper one wins. Packs can be
  imported from a `.zip` and deleted again here.
- **Music** - every custom track with its size and duration, each
  with a switch, and the limits stated (below).
- **About** - the port's credit and support links.

The launcher writes its choices into the port's `settings.toml`
(`mods_order`, `mods_disabled`, `music_disabled`, `language`), and
the game honours them at boot. A pack's `Textures` folder takes part
in the same priority: replacement PNGs are searched from the
highest-priority pack down to the loose `Mods/Textures` folder.

### mod.ini

A pack may describe itself with a `mod.ini` in its root:

```ini
Name = My Deck Pack
Version = 1.0
Author = Someone
Description = Six new decks for the skateshop.
Image = cover.png
Url = https://example.com/mypack
```

Every line is optional. `Image` names a picture in the pack (a file
called `cover`, `preview`, `logo` or `icon` - .png/.jpg/.webp - is
also found on its own) and the launcher shows it on the pack's card.

## What can be modded

Any file the game loads can be replaced, in the game's own format:
textures, skateboard decks, skater models and gear, sounds, levels.
This is whole-file replacement - build the replacement file with the
usual THPS modding tools and drop it in at the file's real path.

Limits, so a broken mod cannot take the phone down with it:

- at most 96 MB per file, 384 MB of mods in total; empty files are
  skipped, and everything skipped is named in the log;
- `data\pre\qb.prx` is never taken from Mods: that file belongs to the
  port itself (the translation, the Exit item and the Port Settings
  screen are patched into it in memory).

Custom music has its own feature, below. (The game's own songs are
packed inside `data\streams\wma\music_wma.wad`, so they are not
single files this folder could replace.)

## Texture packs (PNG in, PNG out)

Whole-file replacement is not the only way. The port can also swap
individual textures as PNG images, which is how most texture modding
is done:

1. In the panel (About page), turn on **Dump textures as PNG** and
   play. Every texture the game shows is written to
   `THPS4/Textures/Dump/` on the phone's storage, named by a hash of
   its pixels - `3f9a….png`, for example.
2. Edit the PNGs you want to change (any size works; they are scaled
   to the texture's real size, and mipmaps are regenerated).
3. Put the edited files, **under the same file names**, into
   `Mods/Textures/` beside the game, and restart with mods enabled.

The game then shows your version wherever that texture appears -
character clothing, decks, level art, menus. A texture's hash covers
its picture only, so the same picture used in several places is
replaced everywhere at once.

Notes: cube-map and 3D textures are not swapped this way, and on the
rare GPU with native BC/DXT texture support a compressed texture
keeps its original (the log says so); on Mali and most phone GPUs
everything is covered. Turning the dump off again is a good idea
once you have the textures you need - dumping costs a little speed.

## Character packs (add a skater)

A pack folder holding a `skater.ini` adds a **new skater** to the
select screen. The new skater is a clone of an existing pro - same
model, appearance and tricks, so it always renders - with your own
name, stance and stats:

```
  Mods/
    MySkater/
      skater.ini
```

```ini
; skater.ini - lines are key = value, ; and # start comments
display_name = Raka Pradana     ; the name on the select screen
first_name = Raka               ; defaults to the first word above
clone = mullen                  ; whose body/tricks to clone (hawk,
                                ; burnquist, caballero, campbell,
                                ; glifberg, koston, lasek, margera,
                                ; mullen, muska, reynolds, rowley,
                                ; steamer, thomas, eddie, jango,
                                ; vallely, jenna)
id = raka                       ; internal name; defaults to the
                                ; folder name
stance = regular                ; regular or goofy
; stats, 0-10 like the game's own
air = 8
hangtime = 7
ollie = 6
speed = 8
spin = 7
switch = 5
flip_speed = 6
rail_balance = 7
lip_balance = 6
manual_balance = 6
hometown = Jakarta, ID
```

Everything but the name is optional. Up to 8 packs. The skater is
unlocked from the start. A pack can also ship `data/` files like any
other mod - a retextured appearance for the clone, say - and the two
halves combine. Custom *models* are not possible this way: the clone
always wears an existing skater's body, because new model files in
the game's format cannot be authored with common tools.

### Giving the clone its own look (isolation)

By default the clone shares the source skater's model and textures,
so a texture mod for the clone also changes the original. To give
the clone a look of its own, ship **copies** of the source's model
files under new names in the pack's `data/` tree and name them in
`skater.ini`:

```ini
head_mesh = models/skater_m/head_raka.skin
shirt_name = Raka Shirt
shirt_mesh = models/skater_m/shirt_raka.skin
pants_name = Raka Pants
pants_mesh = models/skater_m/pant_raka.skin
deck_name = Raka 1
deck_frontend = My Deck
grip_texture = textures/boards/RakaG01
deck_texture = textures/boards/RakaB01
```

The pack then carries e.g. `data/models/skater_m/head_raka.skin.xbx`
(plus its `.tex.xbx`, `.cas.xbx` and `.col.xbx` siblings, with the
new textures baked into the `.tex.xbx`) and
`data/textures/boards/RakaG01.img.xbx` / `RakaB01.img.xbx`. The port
adds matching part definitions, deck entries and an own appearance
for the clone at boot; the original skater is never referenced by
the clone and stays untouched. Each part is optional - name only
the ones the pack replaces. If the definitions cannot be added, the
clone falls back to the source's shared appearance.

## Custom music (the Music folder)

THPS4 supports the Xbox dashboard's custom soundtracks, and so does
the port. Put songs in the **Music** folder inside the `THPS4` folder
on the phone's storage:

```
THPS4/
  Music/
    my favourite song.wma      <- loose songs form one soundtrack
    Road Trip Mix/             <- each subfolder is its own soundtrack,
      song one.wma                named after the folder
      song two.wma
```

At the next start the port writes the dashboard's soundtrack database
onto its emulated hard disk, and the songs appear in the game under
**Sound Options -> Soundtrack**, with their file names as titles.

For the game soundtrack source, songs must be **WMA** files (the
game's own decoder plays them; 128 kbps stereo 44.1 kHz is what the
dashboard itself produced). The limits, also stated on the launcher's
Music page: **64 MB per song**, **500 songs per album**, **100
albums**; a song's duration is read from the file itself and has no
per-song limit. Songs over the size limit, and songs switched off in
the launcher, are skipped when the soundtrack is built. Deleting the
files and restarting removes the soundtrack again.

### My Music (the port plays it)

The launcher's Music page (and the panel's About page) also offers a
second source, **My Music**: the port itself plays the Music folder's
songs, so **MP3, M4A/AAC, OGG, Opus, FLAC and WAV play directly - no
conversion**. The same folder layout and the same per-song switches
apply. While My Music is the source, the game's own music is ducked
automatically (its volume is held at zero through the game's own
music-volume setting and restored when the source changes back), and
My Music's level follows the game's Music Volume slider. WMA files
are not part of My Music; they keep working through the game
soundtrack source above.
