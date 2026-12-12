#pragma once
// Shared foobar2000-side helpers (defined in main.cpp).
#include <string>

#include "store.h"

namespace upc_fb {

inline constexpr char log_prefix[] = "[Ultimate Playcount] ";

#ifndef _WIN32
// mac/dialogs.mm. foobar2000 for Mac doesn't implement popup_message_v3::show_query_modal() or
// threaded_process::run_modal() (both throw pfc::exception_not_implemented), so macOS uses its own.
bool confirm_native(const char* message, const char* title);
bool run_task_modal(service_ptr_t<threaded_process_callback> task, unsigned flags, const char* title);
#endif

// Yes / No question; true for Yes. Main thread only. (uMessageBox is Windows-only.)
inline bool confirm(const char* message, const char* title) {
#ifdef _WIN32
    return uMessageBox(core_api::get_main_window(), message, title, MB_YESNO | MB_ICONQUESTION) == IDYES;
#else
    return confirm_native(message, title);
#endif
}

#ifdef _WIN32
// Runs `task` on a worker thread behind a progress window; false if the user aborted. Main thread only.
inline bool run_task_modal(service_ptr_t<threaded_process_callback> task, unsigned flags, const char* title) {
    return threaded_process::g_run_modal(task, flags, core_api::get_main_window(), title);
}
#endif

extern upc::store g_store;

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
// The body of a GET request (also for 4xx replies, which carry the service's explanation). Throws on failure.
std::string http_get(const std::string& url, abort_callback& abort, const std::string& token = {});
std::string http_post_json(const std::string& url, const std::string& json, const std::string& token,
                           abort_callback& abort);
// listenbrainz.cpp: Library > Ultimate Playcount > Sync ListenBrainz history.
void run_listenbrainz_sync(bool everything);
// The automatic sync: shortly after a track ends, and every few minutes. Love / Unlove is sent when a token is set.
void listenbrainz_track_ended();
void listenbrainz_love(metadb_handle_list_cref tracks, bool love);
// The user's loved tracks, with a progress dialog. False if aborted or failed (the user was told).
bool download_listenbrainz_loved(std::vector<upc::lastfm_row>& out);
// The track's ListenBrainz match keys and MusicBrainz recording id; false without a title. main.cpp.
bool listen_keys(const metadb_v2::rec_t& rec, std::vector<std::string>& mkeys, std::string& mbid);
// The user's loved tracks, with a progress dialog. False if aborted or failed (the user was told).
bool download_lastfm_loved(std::vector<upc::lastfm_row>& out);

// cleanup.cpp: the Clean database dialog, and the optional automatic removal run after the library loads.
void run_cleanup();
void run_auto_clean();

// One row of the Clean database dialog.
struct cleanup_candidate {
    std::string key;
    upc::record rec;
    std::string target; // current key of the same file (tags changed); empty = no track at all
    bool on_disk = false;
    bool keep = false;
};
inline bool has_value(const upc::record& r) { return r.playcount || r.rating || r.loved; }
// Shows the rows with a tick box each (`keep`) and asks. False if cancelled. Windows: cleanup.cpp, macOS: mac/cleanup_dialog.mm.
bool show_cleanup_dialog(std::vector<cleanup_candidate>& items, const std::string& summary);

} // namespace upc_fb
