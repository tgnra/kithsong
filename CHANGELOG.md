# Changelog

What has been changed in each release of Kithsong, newest first.

## 1.0.8

### All Platforms

- Plays, imports and syncs more formats: AAC and Apple Lossless (.m4a, .m4b, .aac), Ogg Vorbis and FLAC in Ogg (.ogg, .oga), WMA, Monkey's Audio (.ape), WavPack (.wv), Musepack (.mpc), TTA and DSD (.dsf, .dff)
- FFmpeg now decodes every format, in a library of its own under the LGPL
- Kithsong is now under the MIT licence
- About (on Android, Open source licences) says that FFmpeg decodes the audio, and links to its source
- Sync: devices on 1.0.7 or older aren't sent original files in the new formats, and are asked to update; Opus copies still go to them

### Desktop

- Linux: the window shows sooner on launch: sync, the Artists page and most cover decoding now wait until it has
- Linux: the top bar and sidebar take on the colours of the playing track's cover, as on Windows
- Linux: fixes icons missing or in the wrong style on KDE, and the Sync icon on GNOME
- Sync: nearby devices in another sync group are greyed out, saying to leave this group first, and clicking one no longer asks it to pair
- Windows: the Artists page scrolls smoothly while its pictures load

### Android

- Library location in Settings moves the whole library to an SD card, or back, when a card is in. With the library on a card that has been taken out, the app asks for it back, or can be reset
- Tablets: the background goes on under the navigation bar or taskbar, with nothing else drawn there
- Sync: nearby devices in another sync group are greyed out, saying to leave this group first

## 1.0.7

### All Platforms

- Importing with existing tags keeps them and also writes what the import worked out to the library's copies: titles and track numbers from file names, and the album and album artist of files that lack them

### Desktop

- Folders and files dropped on the window (or chosen) while an import is running, or has items waiting for a decision, are added to it
- Items in an import have a right-click menu to skip MusicBrainz and use their existing tags, also while they're waiting or being looked up

### Android

- The tablet sidebar has the sync pill in place of the Sync button, which opens the Sync page
- Search results scroll back to the top when their sections change order
- The media notification no longer publishes the queue, so Android Auto doesn't show its queue button

## 1.0.6

### All Platforms

- Singles are left out of smart album groups, unless the group's rule asks about singles itself

### Windows

- Playlists on the Playlists page have a right-click menu, as smart playlists do

### Android

- The full screen player's background moves to the music, as it does on a Chromecast, and settles when paused

## 1.0.3

### All Platforms

- When importing a release already in the library, a track whose length is well off MusicBrainz's isn't treated as the same track, so another version (such as a single's extended mix) is kept rather than skipped

### Windows

- Adds Mark Played to album menus: counts a play of each track without scrobbling
- Fixes a crash when opening the Edit dialog
- Fixes the window controls not working while maximised
- The import view handles tracks split off into singles

## 1.0.1

### All Platforms

- The Tag Editor now allows choosing what Album a track is in
- Fetches actual artist photos, still uses album art as fallback

### Desktop

- Changes how orphaned files in the library works - Kithsong now offers to import them
- Can now create a library in a non-empty folder, and the app will import music found within
- Holds off on creating ~/Music/Kithsong Library until the user wants it


