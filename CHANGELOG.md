# Changelog

What changed in each version of Ultimate Playcount, in plain words. The list starts at version 0.14.0; everything
the component can do is in the [README](README.md).

## [0.35.0] - 2026-12-24

### Added

- **Remove last play...** and **Set play count...** (right-click › Ultimate Playcount) correct a wrong play count. Both
  make a backup first.
- **Restore backup...** (Library › Ultimate Playcount) checks the backup you pick, shows its plays next to the current
  ones, and restarts foobar2000 with it. The database used until then is kept in the backup folder.
- New fields `%upc_artist_playcount%` and `%upc_album_playcount%`: all your local plays of the artist, and of this album
  by them.

## [0.34.1] - 2026-12-22

### Fixed

- **Import loved tracks from ListenBrainz** skipped tracks without a MusicBrainz ID when ListenBrainz knows several
  recordings of the song. They are now marked as loved, unless you hated one of those recordings.

## [0.34.0] - 2026-12-22

### Fixed

- **Loved songs shown as not loved.** Since 0.30.0, `%upc_listenbrainz_loved%` stayed empty for a track without a
  MusicBrainz ID when ListenBrainz knows several recordings of the song, so hearts in skins didn't light up. The mark
  now shows when those recordings agree.
- **Love, Hate and Unlove** on such a track were not sent to ListenBrainz. Love and Hate now go to the recording you
  listened to most, and Unlove clears all of them.

## [0.33.0] - 2026-12-22

### Changed

- When ListenBrainz corrects a listen's release or recording ID, which it does shortly after most songs, only that
  listen is updated and only the tracks it can belong to are redrawn. All listens used to be loaded again and the whole
  library redrawn, which could make a big library stutter.

### Fixed

- **"Days ago"** could be one day off in time zones like New Zealand's when the clocks changed between the two dates.

## [0.32.0] - 2026-12-22

### Changed

- **Love, Hate and Unlove** on many tracks at once are saved for ListenBrainz in one go, so foobar2000 no longer
  freezes for seconds.
- A Love, Hate or Unlove for a track ListenBrainz doesn't know is looked up once, then again only after a restart. It
  used to be asked about after every song, which slowed each sync down.
- A mistyped **ListenBrainz user name** is now reported as such ("Cannot find user") instead of as a connection problem.

### Fixed

- A wrong or suspended **Last.fm API key** printed an error every 10 seconds. Lookups and Love now pause until the key
  is changed or you choose **Update from Last.fm**.
- **Backups** were reported as failed, and imports and cleanups refused to start, when a file in the backup folder had a
  name Windows' older character set can't hold (for example Cyrillic on a Western system).
- One entry without a name and an id no longer keeps all ListenBrainz **loved tracks** from updating.
- **Import from Playcount 2003** skipped tracks whose first play was dated after the last one. The two dates are now
  swapped and the plays kept.

## [0.31.2] - 2026-12-21

### Fixed

- **Editing tags** while Last.fm numbers were being fetched could leave the plays under the old tags. Imports and a
  record key change could be refused for the same reason ("Records changed during the preview").
- **Import from Enhanced Playback Statistics** no longer stops when Last.fm answers for one of its tracks while the
  preview is open. That track keeps the numbers from Last.fm.
- **Apply** and **Sign in** on the Last.fm page no longer drop the lookups and Love / Unlove still waiting, unless the
  user name or API key changed.
- **Import from CSV** left out tracks with more than 1,560 dated plays, even from a file no spreadsheet had touched.

## [0.31.1] - 2026-12-21

### Fixed

- **Export for foo_playcount** wrote every track of a CUE sheet (or any file with several tracks) as the same file.
  Each track's subsong is now written too, as foo_playcount does.

## [0.31.0] - 2026-12-21

### Added

- **Export to CSV** and **Import from CSV** (Library › Ultimate Playcount): every record with its dated plays, for
  spreadsheets or another computer. The import either adds to the data here, without counting a play twice, or
  overwrites it. It warns when the file was written in another time zone. See
  [CSV export and import](README.md#csv-export-and-import).

### Fixed

- **Import from foo_playcount** and **Import from Enhanced Playback Statistics** said the component wasn't installed
  even when it was (0.30.0).

## [0.30.0] - 2026-12-19

### Upgrade

- The database is upgraded the first time 0.30.0 starts, and a copy of the old file is kept next to it. Older
  versions can't use the upgraded file. Copy `ultimate_playcount.db` before the first start; see
  [Upgrading to 0.30.0](README.md#upgrading-to-0300).

### Changed

- **Last.fm and ListenBrainz accounts.** The database remembers whose service data it holds (at the first start: the
  user names in Preferences). Entering another user name asks first whether to back up and clear that service's
  stored numbers and unsent Love / Hate / Unlove; your own plays, ratings and marks stay. Answers that arrive for the
  previous user are dropped. ListenBrainz checks that the token belongs to the user name before sending anything,
  and the Last.fm sign-in has to be the same user as the user name.
- **Last.fm error 33** (since 1 December personal API keys need Last.fm Pro for lookups and Love) pauses lookups and
  Love with one console message, instead of failing for every track. **Update from Last.fm** tries again.
- **Last.fm Love / Unlove** wait in the same queue as the lookups, so a Love and a lookup of the same track no
  longer get in each other's way.
- **Clean database** shows where a **Tags changed** record would be merged. A record counts as missing only when its
  file is gone and its folder can be read, so a file in a locked or offline folder is never removed. Automatic
  cleanup also keeps records with skips or dated plays, and its setting says that it goes by the last play or the
  date added.
- **Imports** from foo_playcount and Enhanced Playback Statistics check that the component is installed and that
  Ultimate Playcount's own field names don't hide its values, skip tracks whose file tags carry the same fields, and
  say how many rows they skipped. The Playcount 2003 import reports invalid rows and ratings above 5 (those leave
  your rating unchanged).
- **Import loved tracks** no longer changes the stored ListenBrainz loved list before you say yes.

### Fixed

- **Changing the record key, editing tags, or merging in Clean database** could double or lose play and skip dates
  when records were swapped, renamed in a chain or split. The history is now rebuilt from the records as they were.
  A file whose key didn't change no longer loses its record when another file with the same key is retagged.
- **A record key pattern that isn't valid**, or that gives a track an empty key, is refused instead of used. Saying
  No to moving the data to a new pattern now really keeps the old one in use.
- **The upgrade of a database from an early version** could fail halfway and then refuse to open. It now happens in
  one step, after the backup.
- **Changes made while a preview was open** (a play during an import, a new listen during a sync) are no longer
  overwritten: you are asked to run the command again.
- **Play counting.** Stopping close to the end, or closing foobar2000, no longer counts the rest of the track as
  heard. Time updates that arrive in a bunch count in full, and paused time doesn't count. A play that can't be
  saved (database busy) is saved a few seconds later during playback.
- **ListenBrainz Love / Hate** of two recordings with the same artist and title no longer overwrite each other.
  A reply that isn't a clear "ok" keeps the action waiting instead of dropping it. **Update from ListenBrainz**
  reads your loved and hated tracks right away.
- **Download all ListenBrainz history** removes only the listens counted in its preview, and a download that stopped
  short is reported as an error instead of looking complete. Corrected releases and recording ids are updated.
- **Last.fm:** dates already stored are kept when a later page of dates fails, an answer for a track that was
  retagged or forgotten meanwhile is dropped, and a single failed lookup is reported in the console.
- **Names in other alphabets** (Cyrillic, Greek, accented letters) now match whatever their upper and lower case,
  for ListenBrainz and for the Last.fm album comparison. The stored ListenBrainz data is converted by the upgrade.
- **Love / Hate** of an ignored track, or after saving it here failed, is no longer sent to Last.fm or ListenBrainz.
- Impossible dates in imports, such as 30 February, are skipped instead of becoming 1 March.

## [0.22.0] - 2026-12-17

### Added

- **Export for foo_playcount** (Library › Ultimate Playcount): writes play counts, dates and ratings as an XML file
  that foo_playcount imports, for going back to it. foo_playcount must be installed first.
- **Update from ListenBrainz** (right-click › Ultimate Playcount): fetches new listens and loved tracks right away.

### Changed

- **ListenBrainz in the console** names each new listen and the track it counted for (with its listens now), or
  says no track matches it, instead of only "1 new listens".
- **Download all ListenBrainz history** also removes the listens ListenBrainz no longer has (deleted there, or
  duplicates it dropped), after showing how many. Before, they stayed and were counted, so a track could show more
  ListenBrainz listens than ListenBrainz itself.

## [0.21.0] - 2026-12-17

### Added

- **32-bit foobar2000.** The component file now holds both the 64-bit and the 32-bit (x86) version; foobar2000
  picks the right one by itself.

## [0.20.0] - 2026-12-17

### Added

- **Log plays, skips and fetches (short)** on the Counting page: one console line per counted play, skip,
  Last.fm lookup, new ListenBrainz listens and download of your loved / hated tracks, with the track and counts only
  and no timings. Off by default.

### Changed

- Your ListenBrainz loved and hated tracks are no longer downloaded in full every 10 minutes. A quick look (one entry
  of each list) shows whether anything changed; only then, at startup and once a day is the whole list read. For
  2,600 loved tracks that is about 1.5 KB instead of 1.5 MB every 10 minutes. A change made on the website still shows
  within 10 minutes.

## [0.19.0] - 2026-12-17

### Added

- **Compare the album field** on the Last.fm page
  ([#3](https://github.com/r1vage/ultimate-playcount/issues/3)). When on, a track's Last.fm play count and dates
  come only from the scrobbles of its own album, so different releases of a song are no longer counted together.
  Off by default.

## [0.18.0] - 2026-12-17

### Added

- **Hate** ([#1](https://github.com/r1vage/ultimate-playcount/issues/1),
  [#2](https://github.com/r1vage/ultimate-playcount/issues/2)). A track is now loved, hated or neither, using the
  same scale as ListenBrainz: `%upc_loved%` and `%upc_listenbrainz_loved%` show `1` for loved and `-1` for hated.
  Your hated tracks are fetched from ListenBrainz along with the loved ones.
- **Hate** and **Hate (this computer only)** in the right-click menu. **Hate** is sent to ListenBrainz with a user
  token; Last.fm has no hate, so the track is unloved there. **Unlove** now clears a hate too.

### Changed

- Scripts that only check whether `%upc_loved%` or `%upc_listenbrainz_loved%` is empty now also see hated tracks;
  compare with `1` to show loved tracks only.

## [0.17.0] - 2026-12-17

### Added

- **Love** and **Unlove** are sent to Last.fm too. Add your API key's shared secret on the Last.fm page and click
  **Sign in to Last.fm...** once: your browser asks you to allow access, no password is entered in foobar2000.
  `%upc_lastfm_loved%` changes as soon as Last.fm confirms. **Love / Unlove (this computer only)** still send nothing.

### Changed

- "Show the Last.fm or ListenBrainz play count instead of the local one when it is higher" moved from the Last.fm
  page to **Records and fields**, since it is about ListenBrainz as much as Last.fm.

## [0.16.0] - 2026-12-17

### Changed

- The Library › Ultimate Playcount menu is in four parts split by lines: imports, Last.fm, ListenBrainz and
  **Clean database...** (which used to sit between Last.fm and ListenBrainz). The right-click menu has lines between
  Rating, Love / Unlove and Last.fm, and **Clear** is last in the Rating menu. Names and keyboard shortcuts stay.

### Fixed

- A ListenBrainz reply that can't be read (it sometimes sends an empty one) or a dropped connection no longer throws
  away the whole fetch of your loved tracks: each page is tried again a few times, as listens are. A love made on
  the ListenBrainz website could otherwise take 20 minutes or more to show.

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
