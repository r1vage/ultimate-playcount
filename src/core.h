#pragma once
// Shared foobar2000-side helpers (defined in main.cpp).
#include <atomic>
#include <mutex>
#include <string>

#include "store.h"

namespace upc_fb {

inline constexpr char log_prefix[] = "[Ultimate Playcount] ";

extern upc::store g_store;

// Settings change on the main thread. A job checks its generation under the same lock as its commit.
struct service_account {
    std::mutex gate;
    std::atomic<uint64_t> generation{0};
    std::string user;
    bool select(const std::string& name);
};
extern service_account lb_account, lf_account;
void stop_lastfm();
void stop_listenbrainz();
void reset_lastfm_jobs();
void reset_listenbrainz_jobs();
bool valid_pattern(const std::string& pattern, bool lower);
titleformat_object::ptr compile(const char* pattern);
int64_t unix_now();
// Record key of a track from its own tags; false if foobar2000 has no info for it.
bool key_of(const metadb_handle_ptr& track, std::string& out);
// Same from an info record already read (safe to call from the threads of metadb_v2::queryMultiParallel_).
bool key_of(const metadb_handle_ptr& track, const metadb_v2::rec_t& rec, std::string& out);
std::string native_path(const metadb_handle_ptr& track);
// Fills artist, title, album, path and subsong from the track.
void set_label(upc::record& r, const metadb_handle_ptr& track);
// Library plus all playlists.
metadb_handle_list known_tracks();
// Copies the database before a bulk change; returns the copy's path. Throws on failure.
pfc::string8 make_backup(const char* reason);

// True when the setting "ignore tracks outside of library" is on and the track is not in the library.
bool is_ignored(const metadb_handle_ptr& track);
// The artist and title as Last.fm is asked for them (%artist%, %title%); false if either is empty.
bool names_of(const metadb_handle_ptr& track, std::string& artist, std::string& title);

// lastfm.cpp: Last.fm's own numbers, asked for track by track in a background thread.
void lastfm_update(metadb_handle_list_cref tracks);  // look these tracks up now
void lastfm_forget(metadb_handle_list_cref tracks);  // drop what was stored for them
void lastfm_track_started(const metadb_handle_ptr& track);  // playback: look it up now
void lastfm_track_ended(const metadb_handle_ptr& track);    // playback: look it up again shortly (the scrobble)
void lastfm_update_all();    // every track without recent numbers, after asking
void lastfm_stop_updates();  // drop the tracks still waiting
// Sends Love / Unlove to Last.fm in the background, once signed in. Does nothing otherwise.
void lastfm_love(metadb_handle_list_cref tracks, bool love);
// Gets a session key: opens Last.fm in the browser and waits until the user allows access. On success stores the
// key, secret and session. False if aborted or failed (the user was told).
bool lastfm_sign_in(HWND parent, const std::string& user, const std::string& key, const std::string& secret);
// The reply's body, also for an HTTP error: the caller checks it. Throws when the service can't be reached.
std::string http_get(const std::string& url, abort_callback& abort, const std::string& token = {});
std::string http_post_json(const std::string& url, const std::string& json, const std::string& token,
                           abort_callback& abort);
// listenbrainz.cpp: Library > Ultimate Playcount > Sync ListenBrainz history.
void run_listenbrainz_sync(bool everything);
// The automatic sync: shortly after a track ends, and every few minutes. Love / Unlove is sent when a token is set.
void listenbrainz_track_ended();
// Right-click > Update from ListenBrainz: the same sync, now, with its result in the console.
void listenbrainz_update_now();
// `score`: 1 = love, -1 = hate, 0 = neither (Unlove).
void listenbrainz_love(metadb_handle_list_cref tracks, int score);
// The user's loved tracks, with a progress dialog. False if aborted or failed (the user was told).
bool download_listenbrainz_loved(std::vector<upc::lastfm_row>& out);
// The track's ListenBrainz match keys and MusicBrainz recording id; false without a title. main.cpp.
bool listen_keys(const metadb_v2::rec_t& rec, std::vector<std::string>& mkeys, std::string& mbid);
// The user's loved tracks, with a progress dialog. False if aborted or failed (the user was told).
bool download_lastfm_loved(std::vector<upc::lastfm_row>& out);

// corrections.cpp: right-click > Remove last play / Set play count. Both ask first and make a backup.
void remove_last_play(metadb_handle_list_cref tracks);
void set_play_count(metadb_handle_list_cref tracks);

// cleanup.cpp: the Clean database dialog, and the optional automatic removal run after the library loads.
void run_cleanup();
void run_auto_clean();

} // namespace upc_fb
