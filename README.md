# Ultimate Playcount (foo_ultimate_playcount)

Play counts, play dates, ratings and loved marks for foobar2000 2.x (64-bit and 32-bit), in one component. It can take the place
of Playcount 2003, foo_playcount, Last.fm Playcount Sync and Enhanced Playback Statistics, and it brings in your
numbers from Last.fm and ListenBrainz too.

## Upgrading to 0.30.0

0.30.0 upgrades the database the first time foobar2000 starts with it. Close foobar2000 and copy
`ultimate_playcount.db` somewhere safe first. The upgrade also keeps a copy of the old file next to it,
`ultimate_playcount.db-before-v4.bak` (`-before-ids.bak` for a database from an early version; a number is added
when that name is taken). Older versions of Ultimate Playcount cannot use the upgraded file: to go back, close
foobar2000 and put that copy back in place of `ultimate_playcount.db`.

The database now remembers whose Last.fm and ListenBrainz data it holds. On the first start the user names in
Preferences become the owners, and a Last.fm sign-in you already have keeps working. When you later enter another
user name, you are asked first whether to back up and clear that service's stored numbers and unsent Love / Hate /
Unlove (your own plays, ratings and marks stay). Saying No keeps the previous user.

Dates that earlier versions doubled or lost when moving data to a new key cannot be repaired automatically.

## Why

- **Play counting.** foobar2000 sends a "time" update about once a second, but when it is busy (writing
  tags, looking things up, drawing heavy panels) the updates come late and in bunches. Ultimate Playcount counts
  the seconds you really heard, so a late bunch of updates still counts, and a play is logged once you have
  listened long enough. By default that is half of the track. You can use a number of seconds instead, or the end of
  the track. Seeking back adds nothing, skipping ahead does not count the part you skipped, and editing tags or
  refreshing info in the middle of a song changes nothing. A manual stop or shutdown never earns
  the remaining seconds. Failed writes are retried during playback in this session. Closing the player
  while storage is unavailable can still lose an unsaved play.
- **One component instead of several.** Play counts, dates, ratings, loved marks, a dated play history, skips,
  Last.fm and ListenBrainz numbers, and the field names of the components it replaces, all in one place.
- **Its own file.** Everything is stored in `ultimate_playcount.db` in your profile folder, not inside
  foobar2000's own database. Backing it up is copying one file, and foobar2000's database is never written to.

## Features

- **Counting you can trust:** counts the seconds you really heard, and survives late updates, seeking and tag edits.
- **Play count, first and last played, added date, rating and loved mark** for every track, with date, Unix time,
  "time ago" and "days ago" forms.
- **A dated history of every play:** plays in the last 7, 30 and 365 days, and the full list of play times.
- **Skip count** (optional): tracks you stop or change before they count as played.
- **Last.fm numbers** for every track: play count, loved mark and play dates, straight from Last.fm. They are asked
  for when a track starts and ends and slowly in the background, with one short summary line in the console.
  You can import your loved tracks from Last.fm, and send Love and Unlove to it once signed in.
- **ListenBrainz** listens and loved / hated tracks, fetched by itself and counted per track, artist and album.
  Love, Hate and Unlove can be sent to ListenBrainz.
- **Show the higher count** (optional): the play count field can show the Last.fm or ListenBrainz count when it is
  higher than the local one, without changing your records.
- **Imports** from Playcount 2003, foo_playcount and Enhanced Playback Statistics, each with a preview and a backup.
- **Works with your existing scripts:** the `2003_` prefix, and the field names of foo_playcount, Last.fm Playcount
  Sync and Enhanced Playback Statistics.
- **Rate and love** from the right-click menu, and an Ultimate Playcount section in the Properties dialog.
- **Tag edits follow the track:** a record can move with the track when its tags change, and the record key is
  yours to set.
- **Clean database** tool, optional automatic cleanup, and automatic backups.

## Quick start

1. Install the component.
2. Using Playcount 2003 or foo_playcount? Keep it installed for now and read **Moving from your old component** below.
3. Add a field to a playlist column or a panel, for example `%upc_playcount%`.
4. Right-click a track › **Ultimate Playcount** to rate it or love it.
5. Settings are in **Preferences › Tools › Ultimate Playcount**.

## Fields

Every field starts with `upc_` by default. If you set the prefix to `2003_` in the settings, scripts written for
Playcount 2003 work as they are.

| Field | What it shows |
|---|---|
| `%upc_playcount%` | Number of plays (0 if never played) |
| `%upc_artist_playcount%`, `%upc_album_playcount%` | All your local plays of the artist (`%artist%`), and of this album by them |
| `%upc_rating%` | 1 to 5, empty if not rated |
| `%upc_loved%` | 1 if loved, -1 if hated, otherwise empty |
| `%upc_added%`, `%upc_first_played%`, `%upc_last_played%` | A date like `2026-10-16 13:05:09` (your local time) |
| the same with `_ts` on the end | The date as a Unix timestamp |
| the same with `_ago` on the end | How long ago, like `3wk 2d`, `5d 4h`, `2h 7m` |
| the same with `_ago2` on the end | Days ago: `Today`, `Yesterday`, `1y 2m 1w 3d` |
| `%upc_now%`, `%upc_now_ts%` | The current time |
| `%upc_plays_7d%`, `%upc_plays_30d%`, `%upc_plays_365d%` | Plays in the last 7, 30 or 365 days |
| `%upc_played_times_js%` | Every play as a list of Unix times in milliseconds, like `[1760620000000,1760700000000]` |
| `%upc_skipcount%` | Number of skips (needs **Count skips**) |
| `%upc_last_skipped%`, `%upc_last_skipped_ts%` | When the last skip was |
| `%upc_lastfm_playcount%`, `%upc_lastfm_loved%` | What Last.fm says about you and this track |
| `%upc_lastfm_first_played%`, `%upc_lastfm_last_played%` | First and last play according to Last.fm |
| `%upc_lastfm_played_times_js%`, `%upc_lastfm_played_times%` | Last.fm's plays of the track (milliseconds or dates) |
| `%upc_listenbrainz_playcount%`, `_first_played`, `_last_played`, `_played_times_js`, `_played_times` | The same, from ListenBrainz |
| `%upc_listenbrainz_loved%` | 1 when you loved the track on ListenBrainz, -1 when you hated it |
| `%upc_listenbrainz_artist_playcount%`, `%upc_listenbrainz_album_playcount%` | All your listens of the artist, and of this album by them |

The artist and album totals add up the records stored here, by the exact artist name (upper and lower case don't
matter), so "A feat. B" counts apart from "A". After a play, other tracks of the artist show the new total the next time
they are redrawn.

### Fields from other components

If your scripts use the names of another component, you can switch its names on (Preferences › Tools › Ultimate
Playcount › Records and fields, then restart). Do not switch one on while that component is still installed.

- **foo_playcount:** `%play_count%`, `%first_played%`, `%last_played%`, `%added%`, `%rating%`
- **Last.fm Playcount Sync:** `%lfm_playcount%`, `%lfm_loved%`, `%lfm_first_played%`, `%lfm_last_played%`, with
  `_ts` and `_ago`, and `%lfm_now%`, `%lfm_now_ts%`
- **Enhanced Playback Statistics:** `%played_times%`, `%played_times_js%`, `%first_played_enhanced%`,
  `%last_played_enhanced%`, `%added_enhanced%`, and for Last.fm `%lastfm_play_count%`, `%lastfm_loved%`,
  `%lastfm_first_played%`, `%lastfm_last_played%`, `%lastfm_played_times%`, `%lastfm_played_times_js%`.
  (`%played_times_raw%`, `%lastfm_added%` and `%artist_last_played%` are not provided.)

## Properties and right-click menu

- **Properties › Details** has an **Ultimate Playcount** section: play count, rating, loved, first and last
  played, added, recent plays and skips. Last.fm and ListenBrainz get their own sections, so the sources are never
  mixed. With several tracks selected you see totals and the earliest and latest dates.
- **Right-click › Ultimate Playcount:** Rating (set 1 to 5, one up, one down, clear); **Love**, **Hate** and
  **Unlove** (here, on ListenBrainz with a user token and on Last.fm once signed in) and the same three **(this
  computer only)**, which send nothing; **Update from Last.fm**, **Update from ListenBrainz** and **Forget Last.fm
  numbers**. A track is loved,
  hated or neither: **Unlove** clears a hate too. Last.fm has no hate, so **Hate** unloves the track there.
- **Remove last play...** (same menu) takes the newest play of each selected track out of its count and history. If the
  play before it has no stored date (it came from an import), last played becomes the first played date.
  **Set play count...** changes only the number; dates and the history stay, except with 0, which clears them. Both make
  a backup and leave Last.fm and ListenBrainz alone, so with "Show the Last.fm or ListenBrainz play count" on, the
  field can still show their higher number.
- **Library › Ultimate Playcount** has four parts: imports from other components, Last.fm, ListenBrainz, and
  **Clean database...** with **Restore backup...**.
- Scripts that call the old `Playcount 2003/Rating/...` menu paths need the new name, `Ultimate Playcount/Rating/...`.

## Settings

Preferences › Tools › Ultimate Playcount. There are sub-pages **Records and fields**, **Cleanup and backups**,
**Last.fm** and **ListenBrainz**.

| Setting | Default and what it does |
|---|---|
| Count a play after | 50 % of the track. Or a number of seconds you listened (the whole track if it is shorter), or reaching the end. Streams and tracks without a length: 60 seconds. |
| Ignore tracks outside of library | Off. When on, those tracks are never counted or rated. |
| Count skips | Off. When on, a track you stop or change after at least a second, before it counted as a play, adds a skip. A track that plays to its end is not a skip, and neither is the playlist ending or foobar2000 closing. Skips are counted from the moment you switch this on. |
| Log play counting details | Off. Prints to the console each play start, how long you listened, and whether it was logged. It also prints each Last.fm lookup, except the slow background ones. |
| Log plays, skips and fetches (short) | Off. One short line per counted play, skip, Last.fm lookup, new ListenBrainz listens and download of your loved / hated tracks: the track and its counts, no timings. When play counting details is also on, those longer lines print instead. |
| Log every playback event | Off. For finding problems: prints every event foobar2000 sends. |
| Record key (restart) | See **How tracks are told apart** below. |
| Ignore upper/lower case in the key (restart) | On. "Of The" and "of the" are one song. |
| When tags are edited | On. Edits made in foobar2000 carry the plays, dates and rating over to the new tags. Off: the edited track starts over and the old record stays. |
| Field prefix (restart) | `upc_`. Use `2003_` to keep Playcount 2003 scripts working. |
| Fields from other components (restart) | Off. See above. |
| Show the Last.fm or ListenBrainz play count instead of the local one when it is higher | Off. Changes only what `%upc_playcount%` and the first and last played fields show: the highest count of the three sources, the earliest first play and the latest last play. Your records stay as they are. On the **Records and fields** page. |

### How tracks are told apart

Every track belongs to a record, found by a "key" made from its tags. The default key is
`%album artist%|%album%|$year(%date%)|$max($num(%discnumber%,1),1)|%artist%|%tracknumber%|%title%`. Tracks with the
same key share one record. If you change the key, the next start tells you how many records would move and asks
first. A backup is made, and records that end up together have their plays added up.

## Moving from your old component

1. Keep the old component installed for now, and install Ultimate Playcount next to it. With the default `upc_`
   prefix the two do not clash.
2. **Library › Ultimate Playcount › Import from Playcount 2003...** and/or **Import from foo_playcount...**.
   You see what would change before anything is written, and a backup is made first. foobar2000's own database
   is only read, never changed.
3. Nothing is added up: each track's play count and first and last played dates are replaced with the old
   component's, so the import you run last wins. Its added date, rating and loved mark are taken when it has
   one (an empty one does not clear yours).
4. Compare `%upc_playcount%` with `%2003_playcount%` for a while if you like.
5. Remove the old component. Either change your scripts from `%2003_...%` to `%upc_...%`, or set the field prefix
   to `2003_` and restart. Importing again would replace the counts with the old component's again, even over plays
   Ultimate Playcount counted in the meantime, so do it before you rely on the new counts.

Good to know:

- Playcount 2003 records are matched through the file they point to. Records whose file foobar2000 no longer
  knows cannot be matched. The preview counts them. It also reports invalid rows and ratings above five.
  Unsupported ratings leave the local star rating unchanged. No ten-star or XML scale is assumed.
- The foo_playcount import requires its component and a numeric play count. Rows with ambiguous play count
  or date tags are skipped. Conflicting added or rating tags are ignored. Disable overlapping field aliases
  and restart before importing from either field provider.
- **Going back to foo_playcount:** install it, restart foobar2000, then **Library › Ultimate Playcount › Export for
  foo_playcount...** writes your play counts, first and last played, added dates and ratings in foo_playcount's own
  XML format. Import that file with foo_playcount's command in Library › Playback Statistics. foo_playcount has to
  be installed first because its file finds tracks by an ID only foo_playcount can make; tracks it has not seen yet
  are left out, and the export says how many. Loved marks, skips and the play history have no place in its format.
- **Import from Enhanced Playback Statistics...** keeps its two kinds of data apart. Its Last.fm scrobbles become
  the Last.fm numbers of tracks that have none yet. Its local plays go to the play history only (the ones from
  before the history's first play of the track). No play count, date, rating or loved mark changes. The component
  must be installed, and "Also provide Enhanced Playback Statistics fields" must be off while you import. Importing
  twice changes nothing.

## Last.fm numbers

In Preferences › Tools › Ultimate Playcount › **Last.fm**, enter your username and
[API key](https://www.last.fm/api/account/create), then click Apply. For personal keys the
[key owner needs Pro for history lookups and Love](https://support.last.fm/t/api-keys-will-require-pro-from-1st-december/121030).
On error 33, or when Last.fm refuses the key (errors 10 and 26), the component stops queued lookups and feedback.
After restoring access, use **Update from Last.fm** to retry, then repeat any unsent Love or Unlove actions.

To send **Love** and **Unlove** to Last.fm too, add the key's **shared secret** (shown next to the key on
last.fm/api/accounts) and click **Sign in to Last.fm...**. Your browser opens Last.fm; click **Yes, allow access**
and the page in foobar2000 says it is signed in. Sign in as the user name entered above. Your Last.fm
password never passes through foobar2000. A Love that can't be sent (no connection) is reported in the console and
not tried again later.

These are Last.fm's own numbers. Ultimate Playcount asks Last.fm, for each track, how often you played it, whether
you loved it, and when. It sends the track's artist and title, and Last.fm does the matching. Nothing is guessed on
this side. A track Last.fm does not know shows 0. A track not asked about yet shows nothing.

When Last.fm is asked:

- Every time a track starts playing.
- About 30 seconds after a track ends, however it ends, so the scrobble has time to arrive.
- Slowly in the background, when nothing else is waiting: one track every 10 seconds, tracks never asked first,
  then the oldest numbers. A 25,000-track library takes about 3 days for one round.
- When you ask: right-click › **Update from Last.fm**.
- **Library › Ultimate Playcount › Update Last.fm numbers for all tracks...** fills in the whole library much
  faster (about 4 requests a second, so a big library still takes hours). You can keep using foobar2000.
  **Stop Last.fm updates** drops the rest.

Each of the three automatic kinds (track start, track end, background) has its own switch on the Last.fm page. All
are on by default.

**Compare the album field** (Last.fm page, off by default). Last.fm counts a song once for all its albums. With
this on, a track counts only the scrobbles whose album is the track's `%album%` (upper and lower case and extra
spaces do not matter), so a live version and the studio album keep their own counts. A track without an album tag
still counts all its scrobbles. Numbers already stored change the next time the track is asked about; right-click ›
**Update from Last.fm** does it at once. When the dates can't all be downloaded (a page fails, or a track has more
than 5,000 scrobbles), the dates already stored are kept, and with this on the stored count stays as it was too.

**Console.** Lookups do not print one line each. After every 50 tracks (you can change the number on the Last.fm
page) there is one summary line, for example:
`Last.fm: checked 50 tracks, updated 7 tracks with 23 new plays, 2 newly loved; 1204 waiting`. A long run also
prints one last line when it ends. Failures are counted in the line, with the last reason.

More:

- **Library › Ultimate Playcount › Import loved tracks from Last.fm...** marks the tracks you loved on Last.fm as
  loved here, after a preview. It only adds marks and never removes one. Artist and title must match exactly (upper
  and lower case and extra spaces do not matter). Nothing is sent back to Last.fm.
- **Forget Last.fm numbers** (right-click) removes what is stored for the selected tracks.
- Last.fm numbers are stored apart from the plays counted here. The only things sent to Last.fm are your user
  name, your API key and the artist and title of the tracks asked about, and, once signed in, Love / Unlove with
  the session key (signed with the shared secret, which itself is never sent).

## ListenBrainz

Preferences › Tools › Ultimate Playcount › **ListenBrainz**: your user name. Reading listens and loved tracks needs
nothing else. To send **Love** and **Unlove** too, add your user token from listenbrainz.org/settings (kept in
foobar2000's settings). The token owner is verified before sending any batch. When a track has no
MUSICBRAINZ_TRACKID tag and ListenBrainz knows several recordings of the song, it counts as loved or hated if they
agree; Love and Hate go to the recording you listened to most and Unlove clears all of them. Give same-name recordings
distinct MUSICBRAINZ_TRACKID tags to keep them apart. Failed lookups and unconfirmed writes are left
unresolved. A track ListenBrainz does not know is looked up again after a restart. For conflicting legacy actions,
select the intended mark again.

ListenBrainz cannot be asked about a single track. It only offers your whole list of listens (and a list of your top
1000 tracks). So Ultimate Playcount downloads the listens and counts them per track itself. A listen belongs to a
track when:

- its MusicBrainz recording id is the same as the one in your track's `MUSICBRAINZ_TRACKID` tag (ListenBrainz
  attaches that id to the listen itself), or
- it has the same recording id as a listen with your track's artist and title: the same recording sent under another
  name counts too (so a wrong match made by ListenBrainz is counted as well), or
- its artist and title are exactly the same. Upper and lower case and extra spaces do not matter. For a track with
  several artists, the first artist and all artists joined with ", " are tried.

Nothing else is guessed.

ListenBrainz pages show MusicBrainz's name for a recording, which can differ from yours ("(feat. ...)" or the
original artist of a cover is often left out). Your listens keep the name they were sent with.

- New listens and your loved tracks are fetched by themselves: at startup, half a minute after a track ends and
  every 10 minutes (the checkbox turns this off). The first time, this downloads your whole history.
- Right-click › **Update from ListenBrainz** fetches them now, also with the checkbox off. ListenBrainz can't be
  asked about one track, so this gets all new listens.
- With **Log plays, skips and fetches (short)** on (and always after **Update from ListenBrainz**), the console shows
  each new listen with the track it counted for and that track's listens, or that no track matches it.
- For the loved and hated tracks, the 10-minute check asks for only the newest entry of each list and the totals.
  The whole list is read on a manual refresh, when the check changes, at startup and once a day.
- Once a day your listen total on ListenBrainz is compared with what is stored here. When more are missing than
  before, the whole history is read again, so listens sent late are picked up.
- **Library › Ultimate Playcount › Sync ListenBrainz history...** does the same by hand, shows how many are new, and
  adds them only after you say yes, with a backup first. **Download all ListenBrainz history...** reads the whole
  history again and makes the listens here match it: listens ListenBrainz no longer has (deleted there, or
  duplicates it dropped) are removed here too. It shows how many first, and removes none when that would be more than
  a quarter of them, or when the download stopped short. A listen whose release or recording id was corrected on
  ListenBrainz is updated here, not added twice.
- The loved and hated tracks are stored here, so they show without a connection. A Love, Hate or Unlove made offline
  shows at once, is kept (also over a restart) and sent when ListenBrainz can be reached again.
- The **(this computer only)** entries change the mark here and send nothing.
- **Import loved tracks from ListenBrainz...** sets the loved mark here for them. Nothing is unmarked, and a track
  you marked as hated here stays hated.
- ListenBrainz listens are kept apart from your local plays and from Last.fm. Listens you delete on ListenBrainz
  stay here until the next **Download all ListenBrainz history...**. When ListenBrainz has fewer listens than are
  here, the daily comparison says so in the console.
- Sent to ListenBrainz: the requests for your public listens and loved tracks and, with a token, Love / Hate / Unlove (a
  track without a `MUSICBRAINZ_TRACKID` tag is first looked up by artist and title). Listens are not submitted.

## Clean database

**Library › Ultimate Playcount › Clean database...** lists records that do not belong to a track foobar2000 knows
(library or playlists):

- **Tags changed:** the file is still there but its tags changed, so it has a new key. Untick a row to merge the
  old record into the current one (the plays are added up).
- **No track:** the file is not in the library or playlists. The File column shows whether it is still on disk,
  missing, or unknown (its folder can't be reached). Untick a row to remove it.

Ticked rows stay as they are. **Tags changed** rows start unticked, so they are merged; the **Proposed merge into**
column shows the track they go to. **No track** rows start ticked when they have plays, dates, skips, a rating or a
mark, or when the file may still be there (on disk, or its folder can't be reached). There are buttons
to keep everything with plays or ratings, keep all, or keep none. A backup is made before anything changes.

Automatic cleanup is off by default. The inactivity threshold (365 days by default) uses the later of
the last play and the date added. It does not measure time since deletion. Cleanup requires a confirmed
missing file and an accessible parent folder. It keeps records with marks, ratings or skips, and skips
the entire operation when more than a quarter of the database would be removed.

## Your data and backups

Everything is in one file, `ultimate_playcount.db`, in the foobar2000 profile folder. Each record also keeps the
artist, title, album and last known path, so records of tracks that are gone can be recognised later. Nothing is
removed unless you turn on the automatic cleanup.

Backups go to the `ultimate_playcount_backups` folder next to it:

- An automatic one at startup (every day by default).
- One before every bulk change (an import, a key change, a cleanup, a Last.fm or ListenBrainz sync).
- Files are named `ultimate_playcount-<kind>-<date>.db`. The newest 10 of each kind are kept (you can change that).

To restore one: **Library › Ultimate Playcount › Restore backup...**. Pick a file, compare its records, plays and last
played date with the current ones, and confirm. foobar2000 restarts with the backup, and the database used until then is
kept in the backup folder as `ultimate_playcount-before-restore-<date>.db`. This also works when the current database
can't be opened. By hand: close foobar2000 and copy the backup over `ultimate_playcount.db`. If `-wal` or `-shm` files from a version
before 0.12.1 are next to it, delete them. The `.db` file alone is the whole database, so copying it while
foobar2000 is closed gives a complete copy.

### CSV export and import

**Library › Ultimate Playcount › Export to CSV...** writes every record as one row: key, artist, title, album,
path, subsong, play count, rating, loved mark, added, first played, last played, and `plays`, every dated play
joined with `|`. Skips and the Last.fm and ListenBrainz data are left out.

Time zones: added, first played and last played are in the exporting computer's local time, and their column
headers name its time zone, e.g. `added (local, UTC+03:00)`. The plays are in UTC, e.g. `2026-10-16T11:05:09Z`.
If the import runs on a computer set to another time zone, it warns that the three local dates will be off by the
difference. The play history is not affected.

Two import commands, both of which show what would change, ask first and make a backup:

- **Import from CSV, adding to existing data...** Dated plays missing here join the history and the play count.
  A play at the same second isn't added twice, so the same file can be imported again without counting anything
  twice. Plays without a date can't be matched, so the larger number of them is kept rather than the sum. A rating
  or loved mark already set here stays.
- **Import from CSV, overwriting existing data...** For each record in the file, the play count, dates, rating and
  loved mark become the file's, empty values included, and so does the play history if the file has a `plays`
  column.

Records not in the file are left as they are. A row is matched by its key. If that key isn't in the database,
the row is matched by the track's path, so an export made with another record key pattern still finds its
tracks. A row with a value that can't be read is left out, and the import lists its line number.

In a spreadsheet, keep the dates as text and save as **CSV UTF-8**. Either `,` or `;` works as the separator. One
cell holds at most 32,767 characters, which is about 1,500 dated plays. A spreadsheet cuts a longer history short
when it saves, and the import then leaves that row out instead of losing the plays.

## What changed

See [CHANGELOG.md](CHANGELOG.md) for what changed in each version.

## Build

You need Visual Studio 2022 (or Build Tools 2022) with *Desktop development with C++* and a Windows SDK. The
foobar2000 SDK (`sdk/`), SQLite and WTL (`third_party/`) are included. Visual Studio needs ATL installed too. The build
script runs the core tests on both platforms before packaging.

```powershell
scripts\build.ps1          # builds x64 and x86 Release, runs the tests on both, writes dist\foo_ultimate_playcount-<version>.fb2k-component
scripts\install-test.ps1   # copies the build into a portable foobar2000 (close it first; never your real profile)
```

Where things are:

- `src/play_counter.h`: the counting logic. It does not need foobar2000.
- `src/store.*`: the SQLite database, with a copy in memory for fast field lookups.
- `src/lastfm*.cpp`, `src/listenbrainz*.cpp`: Last.fm and ListenBrainz.
- `src/time_format.h`: how dates are written as text.
- `src/main.cpp`: the foobar2000 side (playback, fields, menus, imports).
- `tests/core_tests.cpp`: unit tests for the parts that do not need foobar2000.
