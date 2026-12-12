# Changelog

What changed in each version of Ultimate Playcount, in plain words. The list starts at version 0.14.0; everything
the component can do is in the [README](README.md).

## [Unreleased]

### Added

- A macOS build (foobar2000 for Mac): same counting, fields, menus, Last.fm, ListenBrainz, imports and backups. The
  settings pages and the Clean database window are native macOS ones. Build it with `scripts/build-mac.sh`.

## [0.15.0] - 2026-12-10

### Added

- ListenBrainz now keeps itself up to date: new listens and your loved tracks are fetched at startup, shortly after a
  track ends and every 10 minutes. Once a day the listen totals are compared, and the history is read again when
  listens are missing, for example ones your phone sent late.
- **Love** and **Unlove** are sent to ListenBrainz when you enter your user token on the ListenBrainz page. Done
  without a connection, they show at once and are sent later. **Love (this computer only)** and **Unlove (this
  computer only)** send nothing.
- New fields `%upc_listenbrainz_loved%`, `%upc_listenbrainz_artist_playcount%` and
  `%upc_listenbrainz_album_playcount%`.
- **Import loved tracks from ListenBrainz...** in the Library menu.

### Changed

- Listens of the same recording sent under different names now count together.

## [0.14.1] - 2026-11-08

### Fixed

- Editing the tags of a track no longer re-reads the whole play history from disk, so large libraries do not
  stall on every edit that changes a track's record key.
- With "Show the Last.fm or ListenBrainz play count instead of the local one when it is higher" on, rating, loved
  and added fields no longer do the extra lookups. Lists with many rows redraw faster.
- "Download all ListenBrainz history" no longer stops early when a full page contains a listen without artist and
  title.
- Clearing the record key in the settings now restores the default key instead of giving every track the same
  record.

### Changed

- The key lookups of the slow background Last.fm round run in parallel.

## [0.14.0] - 2026-10-25

### Added

- The console no longer gets a line for every Last.fm lookup. Instead there is one summary line after a number of
  tracks, for example "checked 50 tracks, updated 7 tracks with 23 new plays, 2 newly loved". The number is a
  setting on the Last.fm page (50 by default). A long run also prints a last line when it ends.

### Fixed

- Last.fm is asked for the exact artist and title first. Its name correction is only used when it does not know the
  track, so a track no longer gets the numbers of a similarly named one.
- "Log play counting details" no longer prints a line for every slow background lookup.
