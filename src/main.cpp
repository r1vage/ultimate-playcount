#include "stdafx.h"

#include <algorithm>
#include <charconv>
#include <deque>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#include "config.h"
#include "core.h"
#include "import_core.h"
#include "maintenance.h"
#include "play_counter.h"
#include "store.h"
#include "time_format.h"
#include "version.h"

DECLARE_COMPONENT_VERSION("Ultimate Playcount", UPC_VERSION_STRING,
                          "Counts plays by time actually listened, ignoring tag and info refreshes of the playing "
                          "track.\nReplaces foo_playcount_2003 and foo_playcount.\n\nhttps://github.com/r1vage/"
                          "ultimate-playcount");
VALIDATE_COMPONENT_FILENAME("foo_ultimate_playcount.dll");

namespace cfg = upc_cfg;

namespace upc_fb {

upc::store g_store;

titleformat_object::ptr compile(const char* pattern) {
    titleformat_object::ptr obj;
    titleformat_compiler::get()->compile_force(obj, pattern);
    return obj;
}

static std::mutex script_lock;
static titleformat_object::ptr active_script;
static std::string requested_pattern;

std::string effective_pattern(const std::string& key, bool lower) {
    return lower ? "$lower(" + key + ")" : key;
}

bool valid_pattern(const std::string& key, bool lower) {
    titleformat_object::ptr test;
    return key.find_first_not_of(" \t\r\n") != std::string::npos &&
           titleformat_compiler::get()->compile(test, effective_pattern(key, lower).c_str());
}

titleformat_object::ptr key_script() {
    std::lock_guard lock(script_lock);
    return active_script;
}

void use_script(titleformat_object::ptr script) {
    std::lock_guard lock(script_lock);
    active_script = script;
}

int64_t unix_now() { return static_cast<int64_t>(std::time(nullptr)); }

bool is_ignored(const metadb_handle_ptr& track) {
    return cfg::ignore_outside.get() && !library_manager::get()->is_item_in_library(track);
}

// Runs on the file's own info only (no display field providers), so our fields can't feed back into the key.
bool key_of(const metadb_handle_ptr& track, const metadb_v2::rec_t& rec, std::string& out) {
    if (!rec.info.is_valid()) return false;
    pfc::string8 key;
    const auto script = key_script();
    if (!script.is_valid()) return false;
    script->run_simple(track->get_location(), &rec.info->info(), key);
    out = key.c_str();
    if (out.find_first_not_of(" \t\r\n") != std::string::npos) return true;
    out.clear();
    return false;
}

bool key_of(const metadb_handle_ptr& track, std::string& out) { return key_of(track, track->query_v2_(), out); }

std::string native_path(const metadb_handle_ptr& track) {
    pfc::string8 native;
    return filesystem::g_get_native_path(track->get_path(), native) ? native.c_str() : track->get_path();
}

void set_label(upc::record& r, const metadb_handle_ptr& track) {
    static const auto artist = compile("%artist%"), title = compile("%title%"), album = compile("%album%");
    pfc::string8 s;
    track->format_title(nullptr, s, artist, nullptr);
    r.artist = s.c_str();
    track->format_title(nullptr, s, title, nullptr);
    r.title = s.c_str();
    track->format_title(nullptr, s, album, nullptr);
    r.album = s.c_str();
    r.path = native_path(track);
    r.subsong = track->get_subsong_index();
}

bool listen_keys(const metadb_v2::rec_t& rec, std::vector<std::string>& keys, std::string& mbid) {
    if (!rec.info.is_valid()) return false;
    const auto& info = rec.info->info();
    const char* title = info.meta_get("title", 0);
    if (!title) return false;
    std::string all;
    const size_t artists = info.meta_get_count_by_name("artist");
    for (size_t i = 0; i < artists; ++i) {
        const char* artist = info.meta_get("artist", i);
        if (i == 0) keys.push_back(upc::match_key(artist, title));
        all += (i ? ", " : "") + std::string(artist);
    }
    if (artists > 1) keys.push_back(upc::match_key(all, title));
    const char* id = info.meta_get("musicbrainz_trackid", 0);
    mbid = id ? id : "";
    return true;
}

bool names_of(const metadb_handle_ptr& track, std::string& artist, std::string& title) {
    static const auto artist_script = compile("%artist%"), title_script = compile("%title%");
    pfc::string8 s;
    track->format_title(nullptr, s, artist_script, nullptr);
    artist = s.c_str();
    track->format_title(nullptr, s, title_script, nullptr);
    title = s.c_str();
    return !artist.empty() && !title.empty();
}

// Every track foobar2000 knows right now: library plus all playlists.
metadb_handle_list known_tracks() {
    metadb_handle_list tracks, items;
    library_manager::get()->get_all_items(tracks);
    auto playlists = playlist_manager::get();
    for (size_t i = 0, n = playlists->get_playlist_count(); i < n; ++i) {
        playlists->playlist_get_all_items(i, items);
        tracks += items;
    }
    tracks.sort_by_pointer_remove_duplicates();
    return tracks;
}

std::filesystem::path fs_path(const char* utf8) { return std::filesystem::path(pfc::stringcvt::string_wide_from_utf8(utf8).get_ptr()); }

pfc::string8 utf8_path(const std::filesystem::path& path) { return pfc::stringcvt::string_utf8_from_wide(path.c_str()).get_ptr(); }

// The database file, or with a suffix a file next to it.
std::filesystem::path database_path(const char* suffix = "") {
    return fs_path(filesystem::g_get_native_path(core_api::pathInProfile("ultimate_playcount.db"))) += suffix;
}
constexpr char restore_suffix[] = "-restore"; // a checked backup that takes the database's place at the next start

// All backups live in this folder, next to the database.
std::filesystem::path backup_folder() {
    return fs_path(filesystem::g_get_native_path(core_api::pathInProfile("ultimate_playcount_backups")));
}

// Deletes the oldest backups beyond the "keep at most" setting, per kind.
void prune_backups() {
    std::error_code ec;
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(backup_folder(), ec))
        if (entry.is_regular_file(ec)) // not path::string(): it throws for a name outside the ANSI code page
            names.push_back(pfc::stringcvt::string_utf8_from_wide(entry.path().filename().c_str()).get_ptr());
    for (const auto& name : upc::backups_to_prune(names, static_cast<size_t>(cfg::backup_keep.get())))
        std::filesystem::remove(backup_folder() / fs_path(name.c_str()), ec);
}

// Where a backup made now goes: ultimate_playcount-<kind>-<date>.db in the backup folder.
std::filesystem::path new_backup_path(const char* kind) {
    std::error_code ec;
    std::filesystem::create_directories(backup_folder(), ec);
    char stamp[32];
    const std::tm tm = upc::local_tm(unix_now());
    std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    return backup_folder() / (std::string("ultimate_playcount-") + kind + "-" + stamp + ".db");
}

// Copies the database into the backup folder. Throws on failure.
pfc::string8 backup_as(const char* kind) {
    const pfc::string8 utf8 = utf8_path(new_backup_path(kind));
    g_store.backup_to(utf8.c_str());
    prune_backups();
    return utf8;
}

pfc::string8 make_backup(const char* reason) { return backup_as(PFC_string_formatter() << "before-" << reason); }

service_account lb_account, lf_account;

bool service_account::select(const std::string& name) {
    const bool lb = this == &lb_account;
    try {
        if (!g_store.is_open()) return false;
        const auto old = g_store.get_meta(lb ? "lb_user" : "lf_user");
        const bool changed = !name.empty() && old != name;
        bool clear = false;
        // No recorded owner (a database from before 0.30.0): its data belongs to the configured user.
        if (changed && !old.empty()) {
            pfc::string_formatter msg;
            msg << (lb ? "ListenBrainz" : "Last.fm") << " account: " << name.c_str() << "\n\n";
            if (lb) msg << "Pending feedback actions: " << g_store.pending_loves().size() << "\n\n";
            msg << "Back up and clear the cached history and pending actions for " << old.c_str()
                << " before switching? Local plays, ratings and marks stay intact.";
            if (uMessageBox(core_api::get_main_window(), msg, "Switch account",
                            MB_YESNO | MB_DEFBUTTON2 | MB_ICONQUESTION) != IDYES) return false;
            clear = true;
        }
        {
            std::lock_guard lock(gate);
            if (clear) make_backup(lb ? "lb-account" : "lf-account");
            if (changed) g_store.bind_account(lb, name, clear);
            if (lb && changed) {
                cfg::listenbrainz_checked = 0;
                cfg::listenbrainz_gap = 0;
            }
            user = name;
            ++generation;
        }
        if (lb) reset_listenbrainz_jobs();
        else reset_lastfm_jobs();
        if (clear && library_manager_v4::get()->is_initialized()) metadb_io::get()->dispatch_refresh(known_tracks());
        return true;
    } catch (const std::exception& e) {
        popup_message::g_complain("Ultimate Playcount: could not activate the account", e);
        return false;
    }
}

} // namespace upc_fb

namespace {

using namespace upc_fb;

// Applies `change` to the records of all given tracks (deduplicated by key) and refreshes their display.
// `known_key`: the key worked out earlier, used when foobar2000 has no tag info for the track right now.
template <typename F>
bool update_records(metadb_handle_list_cref tracks, F change, const std::string& known_key = {},
                    bool log_play = false, bool log_skip = false, int64_t event_time = 0,
                    metadb_handle_list* eligible = nullptr) {
    if (!g_store.is_open()) return false;
    std::set<std::string> seen;
    std::vector<std::pair<std::string, upc::record>> batch;
    std::vector<std::pair<std::string, int64_t>> plays, skips;
    const auto now = event_time ? event_time : unix_now();
    for (const auto& track : tracks) {
        if (is_ignored(track)) continue;
        std::string key;
        const auto info = track->query_v2_();
        const bool has_info = key_of(track, info, key);
        if (!has_info) {
            if (known_key.empty() || info.info.is_valid()) {
                FB2K_console_formatter() << log_prefix << "Not saved, no usable record key: " << track;
                continue;
            }
            key = known_key;
        }
        if (eligible) eligible->add_item(track);
        if (!seen.insert(key).second) continue;
        auto rec = g_store.get(key).value_or(upc::record{});
        if (!rec.added) rec.added = now;
        change(rec, now);
        if (has_info) set_label(rec, track); // without info the label would come out blank
        if (log_play) plays.emplace_back(key, now);
        if (log_skip) skips.emplace_back(key, now);
        batch.emplace_back(std::move(key), std::move(rec));
    }
    if (batch.empty()) return false;
    bool committed = false;
    try {
        g_store.put_many(batch, {}, {}, plays, skips, {}, {}, {}, &committed);
    } catch (const std::exception& e) {
        FB2K_console_formatter() << log_prefix << "Could not save: " << e.what();
        static bool told = false; // once per session, so a stuck database doesn't nag on every play
        if (!told) {
            told = true;
            popup_message::g_complain("Ultimate Playcount: could not save (plays or ratings may be lost until this "
                                      "is fixed; details in the console)",
                                      e);
        }
        return committed;
    }
    // shortcut: refreshes only these handles; other tracks sharing a key update on their next refresh.
    metadb_io::get()->dispatch_refresh(tracks);
    return true;
}

// ---- Database lifetime ----

class init_stage_impl : public init_stage_callback {
public:
    void on_init_stage(t_uint32 stage) override {
        if (stage != init_stages::after_config_read) return;
        finish_restore();
        try {
            g_store.open(utf8_path(database_path()).c_str());
            requested_pattern = effective_pattern(cfg::key.get().c_str(), cfg::ignore_case.get());
            const auto stored = g_store.get_meta("key_pattern");
            const auto& pattern = stored.empty() ? requested_pattern : stored;
            titleformat_object::ptr script;
            if ((stored.empty() && !valid_pattern(cfg::key.get().c_str(), cfg::ignore_case.get())) ||
                pattern.find_first_not_of(" \t\r\n") == std::string::npos ||
                !titleformat_compiler::get()->compile(script, pattern.c_str()))
                throw std::runtime_error("Invalid record key. Restore the last valid pattern or database backup.");
            use_script(script);
            if (stored.empty()) g_store.set_meta("key_pattern", pattern);
        } catch (const std::exception& e) {
            g_store.close();
            // Not counting silently would lose plays: make it visible.
            FB2K_console_formatter() << log_prefix << "Database not available, nothing will be counted: " << e.what();
            popup_message::g_complain("Ultimate Playcount: database not available", e);
            return;
        }
        try { tidy_old_backups(); }
        catch (const std::exception& e) { FB2K_console_formatter() << log_prefix << e.what(); }
        auto_backup();
    }

private:
    // Library > Ultimate Playcount > Restore backup left a file to use: swap it in before the database is opened.
    static void finish_restore() {
        const auto staged = database_path(restore_suffix);
        std::error_code ec;
        if (!std::filesystem::exists(staged, ec)) return;
        try {
            const auto aside = new_backup_path("before-restore");
            upc::swap_database(database_path(), staged, aside);
            popup_message::g_show(PFC_string_formatter() << "The backup was restored.\n\nThe database used until now: "
                                                         << utf8_path(aside), "Restore backup");
        } catch (const std::exception& e) {
            // Not tried again at a later start: by then it would replace newer plays.
            std::filesystem::remove(staged, ec);
            popup_message::g_complain("Ultimate Playcount: the backup was not restored, your data is unchanged", e);
        }
    }

    // Earlier versions saved backups next to the database: move them into the backup folder.
    static void tidy_old_backups() {
        std::error_code ec;
        const auto profile = fs_path(filesystem::g_get_native_path(core_api::get_profile_path()));
        std::filesystem::create_directories(backup_folder(), ec);
        for (const auto& entry : std::filesystem::directory_iterator(profile, ec)) {
            const auto name = entry.path().filename().wstring();
            if (name.rfind(L"ultimate_playcount-before-", 0) == 0 && entry.path().extension() == ".db")
                std::filesystem::rename(entry.path(), backup_folder() / name, ec);
        }
    }

    static void auto_backup() {
        if (!cfg::auto_backup.get() || g_store.size() == 0) return;
        try {
            const auto last = std::atoll(g_store.get_meta("last_auto_backup").c_str());
            if (unix_now() - last < cfg::auto_backup_days.get() * 86400) return;
            const auto copy = backup_as("auto");
            g_store.set_meta("last_auto_backup", std::to_string(unix_now()));
            FB2K_console_formatter() << log_prefix << "Automatic backup: " << copy;
        } catch (const std::exception& e) {
            FB2K_console_formatter() << log_prefix << "Automatic backup failed: " << e.what();
        }
    }
};
FB2K_SERVICE_FACTORY(init_stage_impl);

class initquit_impl : public initquit {
public:
    void on_init() override {
        if (!g_store.is_open()) return;
        // A sign-in from before 0.30.0 recorded no user: it was made for the configured one.
        if (cfg::lastfm_session_user.get().is_empty() && !cfg::lastfm_session.get().is_empty())
            cfg::lastfm_session_user = cfg::lastfm_user.get();
        else if (cfg::lastfm_session_user.get() != cfg::lastfm_user.get())
            cfg::lastfm_session = "";
        lf_account.select(cfg::lastfm_user.get().c_str());
        lb_account.select(cfg::listenbrainz_user.get().c_str());
    }
    void on_quit() override {
        stop_lastfm();
        stop_listenbrainz();
        g_store.close();
        use_script({});
    }
};
FB2K_SERVICE_FACTORY(initquit_impl);

// ---- Play counting ----

class playback_hook : public play_callback_static {
public:
    unsigned get_flags() override {
        // edited / dynamic_info_track / starting are only logged (event diagnostics), never counted.
        // Plain dynamic_info isn't subscribed: it's the live bitrate, sent about once a second, and only noise.
        return flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_seek | flag_on_playback_time |
               flag_on_playback_starting | flag_on_playback_pause | flag_on_playback_edited |
               flag_on_playback_dynamic_info_track;
    }

    void on_playback_new_track(metadb_handle_ptr track) override {
        const double position = playback_control::get()->playback_get_position();
        if (log_events())
            FB2K_console_formatter() << log_prefix << "Event: new_track at " << pfc::format_float(position, 0, 1) << " s, "
                    << (track == m_track ? "SAME file as before" : "different file") << ": " << track;
        if (m_counter.reannounced(track == m_track, position)) {
            m_switch = false;
            if (debug())
                FB2K_console_formatter() << log_prefix << "Same track announced again at "
                                         << pfc::format_float(position, 0, 1) << " s: keeping the count ("
                                         << pfc::format_float(m_counter.listened(), 0, 1) << " s listened)";
            return;
        }
        end_track("next track", true, m_switch ? reason::stopped : reason::transition);
        m_switch = false;
        begin_track(track);
    }
    void on_playback_stop(play_control::t_stop_reason reason) override {
        if (log_events()) {
            static const char* const names[] = {"user", "eof", "starting_another", "shutting_down"};
            FB2K_console_formatter() << log_prefix << "Event: stop, reason "
                    << (static_cast<unsigned>(reason) < std::size(names) ? names[reason] : "other");
        }
        if (!upc::play_counter::stop_ends_track(reason == play_control::stop_reason_starting_another)) {
            return;
        }
        end_track(reason == play_control::stop_reason_eof ? "end of playlist" : "stopped",
                  reason == play_control::stop_reason_user, reason == play_control::stop_reason_eof
                      ? upc::play_counter::end_reason::eof : upc::play_counter::end_reason::stopped);
    }
    void on_playback_seek(double time) override {
        if (log_events()) FB2K_console_formatter() << log_prefix << "Event: seek to " << pfc::format_float(time, 0, 1) << " s";
        m_counter.on_seek(time, clock_now());
    }
    void on_playback_time(double time) override {
        const bool reached = m_counter.on_time(time, clock_now());
        if (debug() && m_counter.active() && m_counter.last_step() > upc::play_counter::max_step)
            FB2K_console_formatter() << log_prefix << "Time jumped " << pfc::format_float(m_counter.last_step(), 0, 1)
                                     << " s since the last update (foobar2000 was busy); counted, listened "
                                     << pfc::format_float(m_counter.listened(), 0, 1) << " s";
        if (reached) log_play();
        else retry_plays(false);
    }

    void on_playback_starting(play_control::t_track_command command, bool paused) override {
        m_switch = command != play_control::track_command_default;
        if (log_events()) FB2K_console_formatter() << log_prefix << "Event: starting, command " << (unsigned)command << (paused ? ", paused" : "");
    }
    void on_playback_pause(bool state) override {
        m_counter.on_pause(state, clock_now());
        if (log_events()) FB2K_console_formatter() << log_prefix << "Event: " << (state ? "pause" : "unpause");
    }
    void on_playback_edited(metadb_handle_ptr track) override {
        if (log_events()) FB2K_console_formatter() << log_prefix << "Event: edited (ignored for counting): " << track;
    }
    void on_playback_dynamic_info(const file_info&) override {}
    void on_playback_dynamic_info_track(const file_info&) override {
        if (log_events()) FB2K_console_formatter() << log_prefix << "Event: dynamic_info_track (ignored for counting)";
    }
    void on_volume_change(float) override {}

private:
    static bool debug() { return cfg::debug.get(); }
    static bool brief() { return !debug() && cfg::log_brief.get(); } // debug prints the long form instead
    static double clock_now() {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    static bool log_events() { return cfg::log_events.get(); }

    void begin_track(const metadb_handle_ptr& track) {
        m_track = track;
        m_key.clear();
        if (!g_store.is_open()) return;
        if (is_ignored(track)) {
            if (debug()) FB2K_console_formatter() << log_prefix << "Not counting (outside library): " << track;
            return;
        }
        const auto mode = static_cast<upc::count_mode>(cfg::count_mode.get());
        const double value = static_cast<double>(
            mode == upc::count_mode::percent ? cfg::count_percent.get() : cfg::count_seconds.get());
        const double length = track->get_length();
        const double threshold = upc::threshold_for(mode, value, length);
        // Worked out now, while the tags are surely readable: the play is saved under it even if foobar2000
        // has no info for the file at the moment the threshold is reached (e.g. the file is being rewritten).
        key_of(track, m_key);
        lastfm_track_started(track);
        m_counter.start(threshold, length, playback_control::get()->playback_get_position(), clock_now());
        if (debug()) {
            console::formatter line; // prints when it goes out of scope
            line << log_prefix << "Play start: " << track << " | length " << length << " s | counts ";
            if (std::isinf(threshold)) line << "on reaching the end";
            else line << "after " << pfc::format_float(threshold, 0, 1) << " s of listening";
        }
    }

    // `by_user`: the track was left because of something the user did (stop, another track), not the end of the
    // playlist or foobar2000 closing.
    using reason = upc::play_counter::end_reason;
    void end_track(const char* why, bool by_user, reason how) {
        retry_plays(true);
        if (!m_counter.active()) return;
        if (m_counter.finish(how)) log_play();
        if (debug() && !m_counter.logged())
            FB2K_console_formatter() << log_prefix << "Not logged (" << why << "): listened "
                                     << pfc::format_float(m_counter.listened(), 0, 1) << " of "
                                     << pfc::format_float(m_counter.threshold(), 0, 1) << " s";
        if (by_user && cfg::count_skips.get() && m_counter.skipped()) log_skip();
        m_counter.stop();
        lastfm_track_ended(m_track);
        listenbrainz_track_ended();
    }

    void log_skip() {
        if (debug())
            FB2K_console_formatter() << log_prefix << "Skipped after " << pfc::format_float(m_counter.listened(), 0, 1)
                                     << " s: " << m_track;
        else if (brief()) FB2K_console_formatter() << log_prefix << "Skipped: " << m_track;
        update_records(pfc::list_single_ref_t<metadb_handle_ptr>(m_track), [](upc::record&, int64_t) {}, m_key, false,
                       true);
    }

    void log_play() {
        m_pending.push_back({m_track, m_key, unix_now()});
        retry_plays(true);
    }

    void retry_plays(bool now) {
        if (m_pending.empty() || m_saving || (!now && clock_now() < m_retry)) return;
        m_saving = true;
        for (size_t attempts = m_pending.size(); attempts; --attempts) {
            const auto& p = m_pending.front();
            const auto info = p.track->query_v2_();
            std::string key;
            if (info.info.is_valid() ? !key_of(p.track, info, key) : p.key.empty()) {
                if (now) FB2K_console_formatter() << log_prefix << "Waiting for a usable record key: " << p.track;
                m_pending.push_back(p);
                m_pending.pop_front();
                m_retry = clock_now() + 5;
                continue;
            }
            if (is_ignored(p.track)) {
                m_pending.pop_front();
                continue;
            }
            if (!update_records(pfc::list_single_ref_t<metadb_handle_ptr>(p.track), [](upc::record& r, int64_t at) {
                    ++r.playcount;
                    r.last_played = (std::max)(r.last_played, at);
                    r.first_played = upc::earliest(r.first_played, at);
                }, p.key, true, false, p.at)) {
                m_retry = clock_now() + 5;
                break;
            }
            if (debug() || brief()) FB2K_console_formatter() << log_prefix << "Played: " << p.track;
            m_pending.pop_front();
        }
        m_saving = false;
    }

    struct pending_play { metadb_handle_ptr track; std::string key; int64_t at; };
    std::deque<pending_play> m_pending;
    double m_retry = 0;
    bool m_saving = false, m_switch = false;
    upc::play_counter m_counter;
    metadb_handle_ptr m_track;
    std::string m_key; // record key of m_track, from when it started
};
FB2K_SERVICE_FACTORY(playback_hook);

// ---- Key pattern changes: move the data along ----

constexpr char meta_key_pattern[] = "key_pattern";

bool check_key_pattern() {
    if (!g_store.is_open()) return false;
    const auto stored = g_store.get_meta(meta_key_pattern);
    const auto& current = requested_pattern;
    if (current == stored) return true;
    titleformat_object::ptr proposed;
    if (!valid_pattern(cfg::key.get().c_str(), cfg::ignore_case.get()) ||
        !titleformat_compiler::get()->compile(proposed, current.c_str()))
        throw std::runtime_error("Invalid record key. The previous key remains active.");
    const auto tracks = known_tracks();
    std::vector<std::pair<std::string, std::string>> moves;
    const auto revision = g_store.revision();
    for (const auto& track : tracks) {
        const auto rec = track->query_v2_();
        std::string old_key;
        if (!rec.info.is_valid()) continue;
        if (!key_of(track, rec, old_key)) throw std::runtime_error("An existing key is empty. Review track tags first.");
        pfc::string8 next;
        proposed->run_simple(track->get_location(), &rec.info->info(), next);
        if (std::string(next.c_str()).find_first_not_of(" \t\r\n") == std::string::npos)
            throw std::runtime_error("The proposed record key is empty for a track. The previous key remains active.");
        moves.emplace_back(std::move(old_key), next.c_str());
    }
    auto changes = upc::rekey(g_store.all(), moves);
    if (moves.empty() && g_store.size())
        throw std::runtime_error("No tracks available for the key change. The previous pattern remains active.");
    if (changes.puts.empty() && changes.removes.empty()) {
        g_store.put_many({}, {}, {}, {}, {}, revision, current);
        use_script(proposed);
        return true;
    }

    // Only the case setting changed: say so instead of showing two near-identical patterns.
    const bool case_on = current == "$lower(" + stored + ")", case_off = stored == "$lower(" + current + ")";
    pfc::string_formatter msg;
    if (case_on)
        msg << "\"Ignore upper/lower case\" is now on, so your records need to move to lowercase keys.";
    else if (case_off)
        msg << "\"Ignore upper/lower case\" is now off, so your records need to move to keys with their original case.";
    else
        msg << "The record key pattern has changed.\n\nOld: " << stored.c_str() << "\nNew: " << current.c_str();
    msg << "\n\nMoving your data to the new keys writes " << changes.puts.size() << " records and removes "
        << changes.removes.size()
        << " old ones. Records that end up together have their play counts added up. Records of tracks foobar2000 "
           "doesn't know right now keep their old key.\n\nA backup is made first. Move the data now?\n\n(No: nothing "
           "changes and you'll be asked again at the next start. To go back, "
        << (case_on || case_off ? "switch \"Ignore upper/lower case\" back" : "set the old pattern")
        << " in Preferences > Tools > Ultimate Playcount > Records and fields.)";
    if (uMessageBox(core_api::get_main_window(), msg, "Ultimate Playcount: key pattern changed",
                    MB_YESNO | MB_ICONQUESTION) != IDYES)
        return false;
    const auto backup = make_backup("rekey");
    changes = upc::rekey(g_store.all(), moves); // Last.fm lookups may have added records while the question was open
    g_store.put_many(changes.puts, changes.removes, moves, {}, {}, revision, current);
    use_script(proposed);
    FB2K_console_formatter() << log_prefix << "Moved data to the new key pattern. Backup: " << backup;
    metadb_io::get()->dispatch_refresh(tracks);
    return true;
}

// ---- Tag edits: move the data along ----

class edit_hook : public metadb_io_edit_callback_v2 {
public:
    void on_edited_v2(metadb_handle_list_cref items, t_infosref, t_infosref after, t_infosref previous) override {
        on_edited(items, previous, after);
    }
    void on_edited(metadb_handle_list_cref items, t_infosref before, t_infosref after) override {
        if (!g_store.is_open() || !cfg::follow_edits.get()) return;
        std::vector<std::pair<std::string, std::string>> moves;
        const auto script = key_script();
        if (!script.is_valid()) return;
        const auto revision = g_store.revision();
        std::set<std::string> leaving; // old keys that have a record and change
        std::map<std::string, metadb_handle_ptr> track_of; // new key -> edited track, for the label
        std::set<const metadb_handle*> edited;
        for (size_t i = 0, n = items.get_count(); i < n; ++i) {
            if (!before[i] || !after[i]) continue;
            pfc::string8 from, to;
            script->run_simple(items[i]->get_location(), before[i], from);
            script->run_simple(items[i]->get_location(), after[i], to);
            if (from == to) {
                moves.emplace_back(from.c_str(), from.c_str());
                continue;
            }
            if (!g_store.get(from.c_str())) continue;
            if (std::string(to.c_str()).find_first_not_of(" \t\r\n") == std::string::npos) {
                FB2K_console_formatter() << log_prefix << "Empty edited key. Original records kept.";
                return;
            }
            edited.insert(items[i].get_ptr());
            leaving.insert(from.c_str());
            track_of.emplace(to.c_str(), items[i]);
            moves.emplace_back(from.c_str(), to.c_str());
        }
        if (leaving.empty()) return;
        // Tracks not edited that still share an old key keep their own copy of the record. Read in parallel: this
        // runs on every edit, over the whole library.
        const auto tracks = known_tracks();
        std::vector<std::string> keys(tracks.get_count());
        metadb_v2::get()->queryMultiParallel_(
            tracks, [&](size_t i, const metadb_v2::rec_t& rec) { key_of(tracks[i], rec, keys[i]); });
        for (size_t i = 0; i < keys.size(); ++i)
            if (!edited.count(tracks[i].get_ptr()) && leaving.count(keys[i])) moves.emplace_back(keys[i], keys[i]);
        // Only the records involved, not a copy of the whole database.
        std::vector<std::pair<std::string, upc::record>> involved;
        std::set<std::string> involved_keys;
        for (const auto& [from, to] : moves)
            for (const auto* k : {&from, &to})
                if (involved_keys.insert(*k).second)
                    if (auto r = g_store.get(*k)) involved.emplace_back(*k, std::move(*r));
        auto changes = upc::rekey(involved, moves);
        for (auto& [key, rec] : changes.puts)
            if (auto it = track_of.find(key); it != track_of.end()) set_label(rec, it->second);
        try {
            g_store.put_many(changes.puts, changes.removes, moves, {}, {}, revision);
        } catch (const std::exception& e) {
            FB2K_console_formatter() << log_prefix << "Could not move data to the edited tags: " << e.what();
            return;
        }
        if (cfg::debug.get())
            FB2K_console_formatter() << log_prefix << "Tags edited: " << changes.puts.size() << " records moved to the new tags";
        metadb_io::get()->dispatch_refresh(items);
    }
};
FB2K_SERVICE_FACTORY(edit_hook);

class library_hook : public library_callback_v2 {
public:
    void on_library_initialized() override {
        try {
            if (check_key_pattern()) run_auto_clean();
        } catch (const std::exception& e) {
            popup_message::g_complain("Ultimate Playcount: startup maintenance stopped", e);
        }
    }
    void on_items_modified_v2(metadb_handle_list_cref, metadb_io_callback_v2_data&) override {}

    void on_items_added(metadb_handle_list_cref items) override {
        if (!g_store.is_open()) return;
        const auto now = unix_now();
        std::set<std::string> seen;
        std::vector<std::pair<std::string, upc::record>> batch;
        for (const auto& track : items) {
            std::string key;
            if (!key_of(track, key) || g_store.get(key) || !seen.insert(key).second) continue;
            upc::record r;
            r.added = now;
            set_label(r, track);
            batch.emplace_back(std::move(key), std::move(r));
        }
        if (batch.empty()) return;
        try {
            g_store.put_many(batch);
        } catch (const std::exception& e) {
            FB2K_console_formatter() << log_prefix << "Could not save added dates: " << e.what();
        }
    }
    void on_items_removed(metadb_handle_list_cref) override {}
    void on_items_modified(metadb_handle_list_cref) override {}
};
FB2K_SERVICE_FACTORY(library_hook);

// ---- Title formatting fields ----

enum class value { playcount, rating, loved, date, ts, ago, ago2, now, now_ts, plays_in_days, plays_artist, plays_album, played_times,
                   played_dates, skips_count, skips_last, skips_last_ts, lastfm_count, lastfm_first, lastfm_last, lastfm_times_js, lastfm_times,
                   lastfm_loved, lastfm_first_ts, lastfm_last_ts, lastfm_first_ago, lastfm_last_ago,
                   listens_loved, listens_artist, listens_album,
                   listens_count, listens_first, listens_last, listens_times_js, listens_times };
enum class date { none, added, first_played, last_played };

struct field_def {
    const char* name; // without prefix
    value what;
    date which = date::none;
    bool legacy = false; // foo_playcount name, no prefix
    int days = 0;        // plays_in_days: the window
    bool eps = false;    // Enhanced Playback Statistics name, no prefix
    bool lfm = false;    // Last.fm Playcount Sync name, no prefix
};

constexpr field_def all_fields[] = {
    {"playcount", value::playcount},
    {"artist_playcount", value::plays_artist},
    {"album_playcount", value::plays_album},
    {"rating", value::rating},
    {"loved", value::loved},
    {"added", value::date, date::added},
    {"first_played", value::date, date::first_played},
    {"last_played", value::date, date::last_played},
    {"added_ts", value::ts, date::added},
    {"first_played_ts", value::ts, date::first_played},
    {"last_played_ts", value::ts, date::last_played},
    {"added_ago", value::ago, date::added},
    {"first_played_ago", value::ago, date::first_played},
    {"last_played_ago", value::ago, date::last_played},
    {"added_ago2", value::ago2, date::added},
    {"first_played_ago2", value::ago2, date::first_played},
    {"last_played_ago2", value::ago2, date::last_played},
    {"now", value::now},
    {"now_ts", value::now_ts},
    {"plays_7d", value::plays_in_days, date::none, false, 7},
    {"plays_30d", value::plays_in_days, date::none, false, 30},
    {"plays_365d", value::plays_in_days, date::none, false, 365},
    {"played_times_js", value::played_times},
    {"skipcount", value::skips_count},
    {"last_skipped", value::skips_last},
    {"last_skipped_ts", value::skips_last_ts},
    {"played_times_js", value::played_times, date::none, false, 0, true},
    {"played_times", value::played_dates, date::none, false, 0, true},
    {"listenbrainz_playcount", value::listens_count},
    {"listenbrainz_first_played", value::listens_first},
    {"listenbrainz_last_played", value::listens_last},
    {"listenbrainz_played_times_js", value::listens_times_js},
    {"listenbrainz_played_times", value::listens_times},
    {"listenbrainz_loved", value::listens_loved},
    {"listenbrainz_artist_playcount", value::listens_artist},
    {"listenbrainz_album_playcount", value::listens_album},
    {"lastfm_playcount", value::lastfm_count},
    {"lastfm_loved", value::lastfm_loved},
    {"lastfm_loved", value::lastfm_loved, date::none, false, 0, true},
    {"lastfm_first_played", value::lastfm_first},
    {"lastfm_last_played", value::lastfm_last},
    {"lastfm_played_times_js", value::lastfm_times_js},
    {"lastfm_played_times", value::lastfm_times},
    {"lastfm_play_count", value::lastfm_count, date::none, false, 0, true},
    {"lastfm_first_played", value::lastfm_first, date::none, false, 0, true},
    {"lastfm_last_played", value::lastfm_last, date::none, false, 0, true},
    {"lastfm_played_times_js", value::lastfm_times_js, date::none, false, 0, true},
    {"lastfm_played_times", value::lastfm_times, date::none, false, 0, true},
    {"first_played_enhanced", value::date, date::first_played, false, 0, true},
    {"last_played_enhanced", value::date, date::last_played, false, 0, true},
    {"added_enhanced", value::date, date::added, false, 0, true},
    {"lfm_playcount", value::lastfm_count, date::none, false, 0, false, true},
    {"lfm_loved", value::lastfm_loved, date::none, false, 0, false, true},
    {"lfm_first_played", value::lastfm_first, date::none, false, 0, false, true},
    {"lfm_last_played", value::lastfm_last, date::none, false, 0, false, true},
    {"lfm_first_played_ts", value::lastfm_first_ts, date::none, false, 0, false, true},
    {"lfm_last_played_ts", value::lastfm_last_ts, date::none, false, 0, false, true},
    {"lfm_first_played_ago", value::lastfm_first_ago, date::none, false, 0, false, true},
    {"lfm_last_played_ago", value::lastfm_last_ago, date::none, false, 0, false, true},
    {"lfm_now", value::now, date::none, false, 0, false, true},
    {"lfm_now_ts", value::now_ts, date::none, false, 0, false, true},
    {"play_count", value::playcount, date::none, true},
    {"first_played", value::date, date::first_played, true},
    {"last_played", value::date, date::last_played, true},
    {"added", value::date, date::added, true},
    {"rating", value::rating, date::none, true},
};

struct field_list {
    std::vector<const field_def*> defs;
    std::vector<std::string> names;
};

const field_list& fields() {
    static const field_list list = [] {
        field_list l;
        const auto prefix = cfg::prefix.get();
        const bool legacy = cfg::legacy_names.get(), eps = cfg::enhanced_names.get(), lfm = cfg::lfm_names.get();
        for (const auto& f : all_fields) {
            if ((f.legacy && !legacy) || (f.eps && !eps) || (f.lfm && !lfm)) continue;
            l.defs.push_back(&f);
            l.names.push_back(f.legacy || f.eps || f.lfm ? f.name : std::string(prefix.c_str()) + f.name);
        }
        return l;
    }();
    return list;
}

// ListenBrainz listens of a track: those with its MusicBrainz recording id and those with exactly its artist
// and title (the first artist, or all artists joined with ", ").
std::vector<int64_t> listens_of(const metadb_v2::rec_t& rec) {
    std::vector<std::string> keys;
    std::string mbid;
    if (!listen_keys(rec, keys, mbid)) return {};
    return g_store.listen_times(keys, mbid);
}

// All stored listens of the track's artist (or of its album by that artist): the first artist, plus all joined.
size_t listens_of_artist(const metadb_v2::rec_t& rec, bool album) {
    if (!rec.info.is_valid()) return 0;
    const auto& info = rec.info->info();
    const size_t artists = info.meta_get_count_by_name("artist");
    const char* release = info.meta_get("album", 0);
    if (!artists || (album && !release)) return 0;
    std::string all;
    for (size_t i = 0; i < artists; ++i) all += (i ? ", " : "") + std::string(info.meta_get("artist", i));
    auto count = [&](const std::string& artist) {
        return album ? g_store.album_listens(artist, release) : g_store.artist_listens(artist);
    };
    const size_t first = count(info.meta_get("artist", 0));
    return artists > 1 ? first + count(all) : first;
}

// With "Show the Last.fm or ListenBrainz play count instead of the local one when it is higher" (display only, the
// record is not changed): the highest count, the earliest first and latest last play.
std::optional<upc::record> with_external(std::optional<upc::record> r, const std::string& key,
                                         const metadb_v2::rec_t& rec) {
    auto raise = [&](uint32_t count, int64_t first, int64_t last) {
        if (!r) r.emplace();
        r->playcount = (std::max)(r->playcount, count);
        if (first && (!r->first_played || first < r->first_played)) r->first_played = first;
        if (last > r->last_played) r->last_played = last;
    };
    if (const auto t = g_store.get_lastfm_track(key))
        raise(t->playcount, t->times.empty() ? 0 : t->times.front(), t->times.empty() ? 0 : t->times.back());
    if (const auto times = listens_of(rec); !times.empty())
        raise(static_cast<uint32_t>(times.size()), times.front(), times.back());
    return r;
}

// Like Enhanced Playback Statistics: a JSON array of milliseconds, so scripts can parse it as it is.
std::string times_as_ms(const std::vector<int64_t>& times) {
    std::string js = "[";
    for (size_t i = 0; i < times.size(); ++i) js += (i ? "," : "") + std::to_string(times[i] * 1000);
    return js + "]";
}

std::string times_as_dates(const std::vector<int64_t>& times) {
    std::string js = "[";
    for (size_t i = 0; i < times.size(); ++i) js += (i ? ",\"" : "\"") + upc::format_date(times[i]) + "\"";
    return js + "]";
}

class field_provider : public metadb_display_field_provider_v2 {
public:
    t_uint32 get_field_count() override { return static_cast<t_uint32>(fields().defs.size()); }
    void get_field_name(t_uint32 index, pfc::string_base& out) override { out = fields().names[index].c_str(); }

    bool process_field(t_uint32 index, metadb_handle* handle, titleformat_text_out* out) override {
        return process_field_v2(index, handle, handle->query_v2_(), out);
    }

    bool process_field_v2(t_uint32 index, metadb_handle* handle, const metadb_v2::rec_t& rec,
                          titleformat_text_out* out) override {
        const field_def& f = *fields().defs[index];
        const auto now = unix_now();
        if (f.what == value::now) return write(out, upc::format_date(now));
        if (f.what == value::now_ts) return write_int(out, now);
        if (!g_store.is_open()) return false;

        std::string key;
        if (!key_of(handle, rec, key)) return false;
        if (f.what == value::listens_loved) {
            std::vector<std::string> keys;
            std::string mbid;
            if (!listen_keys(rec, keys, mbid)) return false;
            const int score = g_store.lb_score(keys, mbid);
            return score && write_int(out, score);
        }
        if (f.what == value::listens_artist || f.what == value::listens_album) {
            if (!g_store.listens_total()) return false;
            return write_int(out, static_cast<int64_t>(listens_of_artist(rec, f.what == value::listens_album)));
        }
        if (f.what >= value::listens_count) { // ListenBrainz listens, counted here
            if (!g_store.listens_total()) return false;
            const auto times = listens_of(rec);
            switch (f.what) {
            case value::listens_count: return write_int(out, static_cast<int64_t>(times.size()));
            case value::listens_first: return !times.empty() && write(out, upc::format_date(times.front()));
            case value::listens_last: return !times.empty() && write(out, upc::format_date(times.back()));
            case value::listens_times_js: return !times.empty() && write(out, times_as_ms(times));
            default: return !times.empty() && write(out, times_as_dates(times));
            }
        }
        if (f.what >= value::lastfm_count) { // what Last.fm itself reports, stored by the background lookups
            if (f.what == value::lastfm_count || f.what == value::lastfm_loved) {
                const auto t = g_store.get_lastfm_summary(key);
                if (!t) return false;
                return f.what == value::lastfm_count ? write_int(out, t->playcount) : (t->loved && write_int(out, 1));
            }
            const auto t = g_store.get_lastfm_track(key);
            if (!t || t->times.empty()) return false;
            switch (f.what) {
            case value::lastfm_first: return write(out, upc::format_date(t->times.front()));
            case value::lastfm_last: return write(out, upc::format_date(t->times.back()));
            case value::lastfm_first_ts: return write_int(out, t->times.front());
            case value::lastfm_last_ts: return write_int(out, t->times.back());
            case value::lastfm_first_ago: return write(out, upc::format_ago(now - t->times.front()));
            case value::lastfm_last_ago: return write(out, upc::format_ago(now - t->times.back()));
            case value::lastfm_times_js: return write(out, times_as_ms(t->times));
            default: return write(out, times_as_dates(t->times));
            }
        }
        if (f.what == value::skips_count) return write_int(out, static_cast<int64_t>(g_store.skip_count(key))); // 0 if none
        if (f.what == value::skips_last || f.what == value::skips_last_ts) {
            const auto last = g_store.last_skip(key);
            if (!last) return false;
            return f.what == value::skips_last ? write(out, upc::format_date(last)) : write_int(out, last);
        }
        if (f.what == value::plays_in_days)
            return write_int(out, static_cast<int64_t>(g_store.plays_since(key, now - int64_t{f.days} * 86400)));
        if (f.what == value::plays_artist || f.what == value::plays_album) {
            // The same names set_label stores, but from the info at hand: a track never played may have no record.
            static const auto artist_script = compile("%artist%"), album_script = compile("%album%");
            if (!rec.info.is_valid()) return false;
            pfc::string8 artist, album;
            artist_script->run_simple(handle->get_location(), &rec.info->info(), artist);
            if (f.what == value::plays_artist)
                return write_int(out, static_cast<int64_t>(g_store.artist_plays(artist.c_str())));
            album_script->run_simple(handle->get_location(), &rec.info->info(), album);
            return write_int(out, static_cast<int64_t>(g_store.album_plays(artist.c_str(), album.c_str())));
        }
        if (f.what == value::played_dates) {
            const auto times = g_store.play_times(key);
            if (times.empty()) return false;
            return write(out, times_as_dates(times));
        }
        if (f.what == value::played_times) {
            const auto times = g_store.play_times(key);
            if (times.empty()) return false;
            return write(out, times_as_ms(times));
        }
        auto r = g_store.get_stats(key);
        // Only the play count and the first / last played dates can change; rating, loved and added skip the lookups.
        if (cfg::lastfm_feeds.get() &&
            (f.what == value::playcount || f.which == date::first_played || f.which == date::last_played))
            r = with_external(std::move(r), key, rec);
        if (f.what == value::playcount) return write_int(out, r ? r->playcount : 0); // 0, like foo_playcount
        if (!r) return false;

        switch (f.what) {
        case value::rating: return r->rating && write_int(out, r->rating);
        case value::loved: return r->loved && write_int(out, r->loved); // 1 loved, -1 hated
        default: break;
        }
        const int64_t ts = f.which == date::added ? r->added
                         : f.which == date::first_played ? r->first_played
                                                         : r->last_played;
        if (!ts) return false;
        switch (f.what) {
        case value::date: return write(out, upc::format_date(ts));
        case value::ts: return write_int(out, ts);
        case value::ago: return write(out, upc::format_ago(now - ts));
        case value::ago2: return write(out, upc::format_ago2(ts, now));
        default: return false;
        }
    }

private:
    static bool write(titleformat_text_out* out, const std::string& s) {
        out->write(titleformat_inputtypes::meta, s.c_str());
        return true;
    }
    static bool write_int(titleformat_text_out* out, int64_t v) {
        out->write_int(titleformat_inputtypes::meta, v);
        return true;
    }
};
FB2K_SERVICE_FACTORY(field_provider);

// ---- Context menu: Ultimate Playcount > Rating, then Love / Unlove, then Last.fm, split by lines ----

constexpr GUID guid_menu_root = {0x59dd9498, 0x2489, 0x4d53, {0x81, 0x5a, 0x03, 0x30, 0x44, 0x30, 0x33, 0x17}};
constexpr GUID guid_menu_rating = {0x63e92740, 0x25cc, 0x4b1b, {0xbd, 0x6a, 0x54, 0x23, 0x89, 0xba, 0x0d, 0x19}};
constexpr GUID guid_rating_items = {0x9a5a55bd, 0xfa53, 0x48e3, {0xa6, 0x41, 0xf3, 0x22, 0x03, 0xa1, 0xcd, 0xfa}};
constexpr GUID guid_love_items = {0xf14df445, 0xe208, 0x4322, {0x85, 0xb1, 0x8a, 0x91, 0x7c, 0xa5, 0xfc, 0x70}};

contextmenu_group_popup_factory g_menu_root(guid_menu_root, contextmenu_groups::root, "Ultimate Playcount");
constexpr GUID guid_menu_love = {0xc2cb810e, 0x10f2, 0x460f, {0x94, 0xe7, 0x74, 0x1d, 0x5c, 0x93, 0xa7, 0xcc}};
constexpr GUID guid_menu_lastfm = {0x981f4461, 0xa213, 0x4f2a, {0xa1, 0x5b, 0x49, 0xfc, 0x62, 0xf5, 0x39, 0x04}};
contextmenu_group_popup_factory g_menu_rating(guid_menu_rating, guid_menu_root, "Rating", 0);
contextmenu_group_factory g_menu_love(guid_menu_love, guid_menu_root, 1);
contextmenu_group_factory g_menu_lastfm(guid_menu_lastfm, guid_menu_root, 2);
constexpr GUID guid_menu_correct = {0x58902598, 0x20f3, 0x4125, {0xa1, 0x7a, 0x22, 0xeb, 0x31, 0x94, 0x80, 0x85}};
contextmenu_group_factory g_menu_correct(guid_menu_correct, guid_menu_root, 3);

GUID nth_guid(GUID base, unsigned n) {
    base.Data1 += n;
    return base;
}

class menu_rating : public contextmenu_item_simple {
public:
    // The numbers make the GUIDs, so they never change; `shown` is the order on screen.
    enum { set1, set5 = set1 + 4, clear, increment, decrement, count };
    static constexpr unsigned shown[count] = {set1, set1 + 1, set1 + 2, set1 + 3, set5, increment, decrement, clear};

    GUID get_parent() override { return guid_menu_rating; }
    unsigned get_num_items() override { return count; }
    void get_item_name(unsigned pos, pfc::string_base& out) override {
        const unsigned i = shown[pos];
        if (i <= set5) out = PFC_string_formatter() << "Set Rating to " << (i - set1 + 1);
        else if (i == clear) out = "Clear";
        else if (i == increment) out = "Increment Rating by 1";
        else out = "Decrement Rating by 1";
    }
    GUID get_item_guid(unsigned pos) override { return nth_guid(guid_rating_items, shown[pos]); }
    bool get_item_description(unsigned, pfc::string_base& out) override {
        out = "Sets the Ultimate Playcount rating of the selected tracks.";
        return true;
    }
    void context_command(unsigned pos, metadb_handle_list_cref tracks, const GUID&) override {
        update_records(tracks, [i = shown[pos]](upc::record& r, int64_t) {
            if (i <= set5) r.rating = i - set1 + 1;
            else if (i == clear) r.rating = 0;
            else if (i == increment) r.rating = (std::min)(r.rating + 1, 5u);
            else if (r.rating) --r.rating;
        });
    }
};
FB2K_SERVICE_FACTORY(menu_rating);

class menu_love : public contextmenu_item_simple {
public:
    GUID get_parent() override { return guid_menu_love; }
    // The numbers make the GUIDs and never change; `shown` is the order on screen. Unlove clears a hate too.
    // The "this computer only" ones keep the mark here and send nothing (for skins that send to a service themselves).
    enum { love, unlove, love_here, unlove_here, hate, hate_here, count };
    static constexpr unsigned shown[count] = {love, hate, unlove, love_here, hate_here, unlove_here};
    static bool here_only(unsigned i) { return i == love_here || i == unlove_here || i == hate_here; }

    unsigned get_num_items() override { return count; }
    void get_item_name(unsigned pos, pfc::string_base& out) override {
        static const char* const names[] = {"Love", "Unlove", "Love (this computer only)",
                                            "Unlove (this computer only)", "Hate", "Hate (this computer only)"};
        out = names[shown[pos]];
    }
    GUID get_item_guid(unsigned pos) override { return nth_guid(guid_love_items, shown[pos]); }
    bool get_item_description(unsigned pos, pfc::string_base& out) override {
        out = here_only(shown[pos]) ? "Sets the loved / hated mark of the selected tracks here only."
                                    : "Sets the loved / hated mark of the selected tracks here, on ListenBrainz (with a "
                                      "user token) and on Last.fm (once signed in; Last.fm has no hate: it unloves).";
        return true;
    }
    void context_command(unsigned pos, metadb_handle_list_cref tracks, const GUID&) override {
        const unsigned i = shown[pos];
        const int score = i == love || i == love_here ? 1 : i == hate || i == hate_here ? -1 : 0;
        metadb_handle_list eligible;
        if (!update_records(tracks, [score](upc::record& r, int64_t) { r.loved = score; },
                            {}, false, false, 0, &eligible)) return;
        if (!here_only(i)) {
            listenbrainz_love(eligible, score);
            lastfm_love(eligible, score == 1);
        }
    }
};
FB2K_SERVICE_FACTORY(menu_love);

constexpr GUID guid_lastfm_items = {0xe41b6a07, 0x2d58, 0x4f93, {0xa0, 0x1c, 0x75, 0x83, 0xb9, 0x4e, 0xd2, 0x06}};

class menu_lastfm : public contextmenu_item_simple {
public:
    GUID get_parent() override { return guid_menu_lastfm; }
    // The numbers make the GUIDs and never change; `shown` is the order on screen.
    enum { update, forget, listenbrainz, count };
    static constexpr unsigned shown[count] = {update, listenbrainz, forget};
    unsigned get_num_items() override { return count; }
    void get_item_name(unsigned pos, pfc::string_base& out) override {
        static const char* const names[] = {"Update from Last.fm", "Forget Last.fm numbers", "Update from ListenBrainz"};
        out = names[shown[pos]];
    }
    GUID get_item_guid(unsigned pos) override { return nth_guid(guid_lastfm_items, shown[pos]); }
    bool get_item_description(unsigned pos, pfc::string_base& out) override {
        static const char* const texts[] = {
            "Asks Last.fm for the play count, loved mark and play dates of the selected tracks.",
            "Removes the stored Last.fm numbers of the selected tracks.",
            // ListenBrainz can't be asked about one track: this fetches all new listens now.
            "Fetches your new ListenBrainz listens and loved tracks now, and says in the console which track each "
            "listen counted for."};
        out = texts[shown[pos]];
        return true;
    }
    void context_command(unsigned pos, metadb_handle_list_cref tracks, const GUID&) override {
        switch (shown[pos]) {
        case update: lastfm_update(tracks); break;
        case forget: lastfm_forget(tracks); break;
        default: listenbrainz_update_now();
        }
    }
};
FB2K_SERVICE_FACTORY(menu_lastfm);

constexpr GUID guid_correct_items = {0x37bdea7d, 0xfd49, 0x4476, {0xb4, 0x57, 0x41, 0x80, 0xe1, 0x09, 0x71, 0xe4}};

class menu_correct : public contextmenu_item_simple {
public:
    GUID get_parent() override { return guid_menu_correct; }
    enum { remove_last, set_count, count }; // the numbers make the GUIDs and never change
    unsigned get_num_items() override { return count; }
    void get_item_name(unsigned i, pfc::string_base& out) override {
        out = i == remove_last ? "Remove last play..." : "Set play count...";
    }
    GUID get_item_guid(unsigned i) override { return nth_guid(guid_correct_items, i); }
    bool get_item_description(unsigned i, pfc::string_base& out) override {
        out = i == remove_last ? "Takes the newest play of each selected track out of its play count and history."
                               : "Sets the play count of the selected tracks to a number you enter.";
        return true;
    }
    void context_command(unsigned i, metadb_handle_list_cref tracks, const GUID&) override {
        i == remove_last ? remove_last_play(tracks) : set_play_count(tracks);
    }
};
FB2K_SERVICE_FACTORY(menu_correct);

// ---- Properties dialog: "Ultimate Playcount" section ----

class properties_section : public track_property_provider_v2 {
public:
    // Three sections, one per source, never mixed: the plays counted here, Last.fm's numbers, ListenBrainz's listens.
    // Several selected tracks: totals (counts added up, earliest / latest dates); rating and loved only for one.
    void enumerate_properties(trackListRef tracks, track_property_callback& out) override { enumerate(tracks, out, nullptr); }
    void enumerate_properties_v2(trackListRef tracks, track_property_callback_v2& out) override {
        enumerate(tracks, out, &out);
    }
    bool is_our_tech_info(const char*) override { return false; }

private:
    static constexpr char group[] = "Ultimate Playcount", group_lastfm[] = "Ultimate Playcount: Last.fm",
                          group_listens[] = "Ultimate Playcount: ListenBrainz";

    struct dates {
        int64_t first = 0, last = 0;
        void add(int64_t first_at, int64_t last_at) {
            first = upc::earliest(first, first_at);
            last = (std::max)(last, last_at);
        }
    };

    // `wanted`: null = every section.
    static void enumerate(trackListRef tracks, track_property_callback& out, track_property_callback_v2* wanted) {
        if (!g_store.is_open()) return;
        const auto now = unix_now();
        std::set<std::string> keys;
        upc::record sum;
        bool any = false;
        size_t dated = 0, last_7 = 0, last_30 = 0, last_365 = 0, skips = 0;
        int64_t last_skip = 0;
        uint32_t lastfm_count = 0;
        size_t lastfm_tracks = 0, listens = 0;
        bool lastfm_loved = false;
        dates lastfm_dates, listen_dates;
        int listens_loved = 0; // 1 loved, -1 hated
        for (const auto& track : tracks) {
            const auto rec = track->query_v2_();
            std::string key;
            if (!key_of(track, rec, key) || !keys.insert(key).second) continue;
            if (const auto r = g_store.get_stats(key)) {
                sum = upc::combine(sum, *r);
                any = true;
            }
            dated += g_store.play_times(key).size();
            last_7 += g_store.plays_since(key, now - 7 * 86400);
            last_30 += g_store.plays_since(key, now - 30 * 86400);
            last_365 += g_store.plays_since(key, now - 365 * 86400);
            skips += g_store.skip_count(key);
            last_skip = (std::max)(last_skip, g_store.last_skip(key));
            if (const auto t = g_store.get_lastfm_track(key)) {
                ++lastfm_tracks;
                lastfm_count += t->playcount;
                lastfm_loved = lastfm_loved || t->loved;
                if (!t->times.empty()) lastfm_dates.add(t->times.front(), t->times.back());
            }
            std::vector<std::string> mkeys;
            std::string mbid;
            if (listen_keys(rec, mkeys, mbid) && !listens_loved) listens_loved = g_store.lb_score(mkeys, mbid);
            if (g_store.listens_total()) {
                const auto times = listens_of(rec);
                listens += times.size();
                if (!times.empty()) listen_dates.add(times.front(), times.back());
            }
        }
        const bool one = keys.size() == 1;
        auto date = [](int64_t ts) { return ts ? upc::format_date(ts) : std::string(); };
        auto section = [&](const char* name) {
            return [&out, name, order = 0.0](const char* label, const std::string& value) mutable {
                if (!value.empty()) out.set_property(name, order++, label, value.c_str());
            };
        };

        if (any && (!wanted || wanted->is_group_wanted(group))) {
            auto row = section(group);
            row(one ? "Play count" : "Play count (total)", std::to_string(sum.playcount));
            if (one && sum.rating) row("Rating", std::to_string(sum.rating));
            if (one && sum.loved) row("Loved", sum.loved > 0 ? "Yes" : "Hated");
            row("First played", date(sum.first_played));
            row("Last played", date(sum.last_played));
            row("Added", date(sum.added));
            if (dated) { // counted from the dated play history, which starts with version 0.4.0
                row("Plays in the last 7 days", std::to_string(last_7));
                row("Plays in the last 30 days", std::to_string(last_30));
                row("Plays in the last 365 days", std::to_string(last_365));
            }
            if (skips) {
                row(one ? "Skips" : "Skips (total)", std::to_string(skips));
                row("Last skipped", date(last_skip));
            }
        }
        if (lastfm_tracks && (!wanted || wanted->is_group_wanted(group_lastfm))) {
            auto row = section(group_lastfm);
            row(one ? "Play count" : "Play count (total)", std::to_string(lastfm_count));
            if (one && lastfm_loved) row("Loved", "Yes");
            row("First played", date(lastfm_dates.first));
            row("Last played", date(lastfm_dates.last));
        }
        if ((listens || (one && listens_loved)) && (!wanted || wanted->is_group_wanted(group_listens))) {
            auto row = section(group_listens);
            if (listens) row(one ? "Listens" : "Listens (total)", std::to_string(listens));
            if (one && listens_loved) row("Loved", listens_loved > 0 ? "Yes" : "Hated");
            row("First listened", date(listen_dates.first));
            row("Last listened", date(listen_dates.last));
        }
    }
};
FB2K_SERVICE_FACTORY(properties_section);

// ---- Import (Library > Ultimate Playcount) ----

// shortcut: runs on the main thread (a few seconds for a big library); move to threaded_process if it feels slow.
class import_plan {
public:
    // `combine`: how the plugin's record lands on ours (the existing record, or an empty one carrying the label).
    explicit import_plan(upc::record (*combine)(upc::record, const upc::record&)) : m_combine(combine) {}

    // Choose local and Last.fm histories independently for a shared key.
    // `times`: the plugin's dated local plays (Unix seconds) for the play history.
    // `lastfm`: the plugin's Last.fm numbers, stored only for tracks that have none yet.
    void add(const metadb_handle_ptr& track, const upc::record& imported, const std::vector<int64_t>& times = {},
             const std::optional<upc::lastfm_track>& lastfm = std::nullopt) {
        std::string key;
        if (is_ignored(track) || !key_of(track, key)) {
            ++m_unmatched;
            return;
        }
        ++m_matched;
        m_tracks.add_item(track);
        auto [it, fresh] = m_pending.try_emplace(key);
        auto& p = it->second;
        if (fresh) {
            p.base = g_store.get(key).value_or(upc::record{});
            set_label(p.base, track);
        }
        if (lastfm && (!p.lastfm || lastfm->times.size() > p.lastfm->times.size())) p.lastfm = lastfm;
        if (!fresh && imported.playcount + times.size() <= p.imported.playcount + p.times.size()) {
            return;
        }
        p.imported = imported;
        p.times = times;
    }

    // Shows what would change and `rules` (what the import does), asks, backs up, writes.
    void confirm_and_apply(const char* source, const char* found, const char* rules) {
        std::vector<std::pair<std::string, upc::record>> batch;
        std::vector<std::pair<std::string, int64_t>> new_plays;
        std::vector<std::pair<std::string, upc::lastfm_track>> lastfm;
        size_t fresh = 0, changed = 0, unchanged = 0;
        for (auto& [key, p] : m_pending) {
            const auto rec = m_combine(p.base, p.imported);
            const auto existing = g_store.get(key);
            const auto before = new_plays.size();
            if (!p.times.empty()) {
                // Only plays from before the history's first one: the plugin and Ultimate Playcount may both have
                // logged the same listen a few seconds apart, so later dates can't be told apart.
                const auto have = g_store.play_times(key);
                for (const auto at : p.times)
                    if (have.empty() || at < have.front()) new_plays.emplace_back(key, at);
            }
            const bool add_lastfm = p.lastfm && !g_store.get_lastfm_summary(key);
            if (add_lastfm) lastfm.emplace_back(key, *p.lastfm);
            if (existing && upc::same_stats(*existing, rec) && new_plays.size() == before && !add_lastfm) {
                ++unchanged;
                continue;
            }
            ++(existing ? changed : fresh);
            batch.emplace_back(key, rec);
        }
        const pfc::string8 title = PFC_string_formatter() << "Import from " << source;
        pfc::string_formatter msg;
        msg << found << "\n\nMatched to tracks: " << m_matched << " files\nNo tag info / not counted: " << m_unmatched
            << " files\n\nNew records: " << fresh << "\nUpdated records: " << changed
            << "\nAlready up to date: " << unchanged;
        if (m_matched > m_pending.size())
            msg << "\nFiles sharing a record key: " << m_matched - m_pending.size()
                << " extra files. The largest history from each source wins.";
        if (!new_plays.empty()) msg << "\nPlays with a date to add to the history: " << new_plays.size();
        if (!lastfm.empty()) msg << "\nTracks getting Last.fm numbers: " << lastfm.size();
        if (batch.empty()) {
            popup_message::g_show(msg << "\n\nNothing to import.", title);
            return;
        }
        msg << "\n\n" << rules << "\n\nA backup of your Ultimate Playcount database "
               "is made first. Import now?";
        if (uMessageBox(core_api::get_main_window(), msg, title, MB_YESNO | MB_ICONQUESTION) != IDYES) return;

        pfc::string8 backup;
        try {
            backup = make_backup("import");
        } catch (const std::exception& e) {
            popup_message::g_complain("Ultimate Playcount: import failed, nothing was changed", e);
            return;
        }
        try {
            g_store.put_many(batch, {}, {}, new_plays, {}, m_revision, {}, lastfm);
        } catch (const std::exception& e) {
            popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: import failed. The backup made "
                                                                "before it: " << backup, e);
            return;
        }
        metadb_io::get()->dispatch_refresh(m_tracks);
        popup_message::g_show(PFC_string_formatter() << "Imported " << batch.size() << " records.\n\nBackup: " << backup,
                              title);
    }

private:
    const uint64_t m_revision = g_store.revision();
    struct pending {
        upc::record base, imported;
        std::vector<int64_t> times;
        std::optional<upc::lastfm_track> lastfm;
    };
    upc::record (*m_combine)(upc::record, const upc::record&);
    std::map<std::string, pending> m_pending;
    metadb_handle_list m_tracks;
    size_t m_matched = 0, m_unmatched = 0;
};

// Rules shown before an import of another plugin's local numbers.
constexpr char replace_rules[] =
    "Each track's play count and first / last played dates are replaced with this plugin's: the last import wins, "
    "nothing is added up or compared. Its added date, rating and loved mark are taken when it has one (an empty one "
    "doesn't clear yours). History and Last.fm stay separate. Repeating this import can replace plays logged since the last import.";

void import_playcount2003() {
    upc::pc2003_data data;
    try {
        data = upc::read_playcount2003(
            filesystem::g_get_native_path(core_api::pathInProfile("metadb.sqlite")).c_str());
    } catch (const std::exception& e) {
        popup_message::g_complain("Ultimate Playcount: could not read Playcount 2003 data", e);
        return;
    }
    import_plan plan(upc::replace_stats);
    auto api = metadb::get();
    for (const auto& row : data.rows) plan.add(api->handle_create(row.path.c_str(), row.subsong), row.rec);
    plan.confirm_and_apply("Playcount 2003",
                           PFC_string_formatter() << "Playcount 2003 has " << data.records << " records ("
                                                  << data.orphans << " no longer belong to any file and are skipped), "
                                                  << data.rows.size() << " files. Skipped invalid rows: " << data.invalid
                                                  << ". Ratings above five left unchanged: " << data.unsupported_ratings
                                                  << ". No rating scale conversion is assumed.",
                           replace_rules);
}

// module: the component's file name without ".dll", as componentversion::get_file_name gives it.
bool import_source(const char* module, std::initializer_list<const char*> names) {
    for (const auto& name : fields().names)
        if (std::any_of(names.begin(), names.end(), [&](const char* alias) { return !_stricmp(name.c_str(), alias); })) {
            popup_message::g_show("Disable the matching field aliases or change the prefix and restart before importing.",
                                  "Ultimate Playcount");
            return false;
        }
    componentversion::ptr component;
    service_enum_t<componentversion> components;
    while (components.next(component)) {
        pfc::string8 file;
        component->get_file_name(file);
        if (!_stricmp(file.c_str(), module)) return true;
    }
    popup_message::g_show(PFC_string_formatter() << "Install and enable " << module << " before importing.",
                          "Ultimate Playcount");
    return false;
}

void import_foo_playcount() {
    if (!import_source("foo_playcount", {"play_count", "first_played", "last_played", "added", "rating"})) return;
    // foo_playcount's storage isn't documented: read its fields while it is installed.
    const auto tracks = known_tracks();

    const auto script = compile("[%play_count%]|[%first_played%]|[%last_played%]|[%added%]|[%rating%]");
    import_plan plan(upc::replace_stats);
    size_t with_data = 0, skipped = 0;
    pfc::string8 text;
    for (const auto& track : tracks) {
        const auto info = track->query_v2_().info;
        if (!info.is_valid()) continue;
        track->format_title(nullptr, text, script, nullptr);
        pfc::list_t<pfc::string8> parts;
        pfc::splitStringByChar(parts, text, '|');
        if (parts.get_count() != 5) continue;
        // Generic title-format fields can fall back to tags when a provider has no value.
        const auto& tags = info->info();
        if (tags.meta_exists("play_count") || tags.meta_exists("first_played") || tags.meta_exists("last_played")) {
            ++skipped;
            continue;
        }
        upc::record r;
        const char* start = parts[0].c_str();
        const auto end = start + parts[0].length();
        const auto parsed = std::from_chars(start, end, r.playcount);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            if (!parts[3].is_empty() || !parts[4].is_empty()) ++skipped;
            continue;
        }
        r.first_played = upc::parse_local_datetime(parts[1].c_str());
        r.last_played = upc::parse_local_datetime(parts[2].c_str());
        if ((!parts[1].is_empty() && !r.first_played) || (!parts[2].is_empty() && !r.last_played)) {
            ++skipped;
            continue;
        }
        if (!tags.meta_exists("added")) r.added = upc::parse_local_datetime(parts[3].c_str());
        if (!tags.meta_exists("rating") && parts[4].length() == 1 && parts[4][0] >= '1' && parts[4][0] <= '5')
            r.rating = parts[4][0] - '0';
        if (!r.playcount && !r.first_played && !r.last_played && !r.added && !r.rating) continue;
        ++with_data;
        plan.add(track, r);
    }
    if (!with_data) {
        popup_message::g_show("No unambiguous foo_playcount data with a numeric play count was found. "
                              "Check for conflicting file tags.",
                              "Import from foo_playcount");
        return;
    }
    plan.confirm_and_apply("foo_playcount", PFC_string_formatter() << "foo_playcount has data for " << with_data
                                                                   << " of " << tracks.get_count()
                                                                   << " library and playlist tracks. Skipped ambiguous or invalid rows: "
                                                                   << skipped << ". Fields with conflicting file tags are ignored.",
                        replace_rules);
}

void export_foo_playcount() {
    const char title[] = "Export for foo_playcount";
    std::unordered_map<std::string, uint64_t> ids;
    try {
        ids = upc::read_foo_playcount_ids(filesystem::g_get_native_path(core_api::pathInProfile("metadb.sqlite")).c_str());
    } catch (const std::exception& e) {
        popup_message::g_complain("Ultimate Playcount: could not read foo_playcount's track IDs", e);
        return;
    }
    // foo_playcount's import finds tracks by its own ID, which only foo_playcount can make: foobar2000 keeps the ID
    // of every track it has seen, so the export works once foo_playcount has run with these tracks.
    constexpr char install_first[] = "Install foo_playcount and restart foobar2000 first: the export needs the ID "
                                     "foo_playcount gives each track, and only foo_playcount can make it.";
    if (ids.empty()) {
        popup_message::g_show(PFC_string_formatter() << "foobar2000 has no foo_playcount track IDs.\n\n" << install_first,
                              title);
        return;
    }
    std::map<uint64_t, upc::foo_playcount_entry> by_id;
    size_t with_data = 0, no_id = 0;
    for (const auto& track : known_tracks()) {
        std::string key;
        if (!key_of(track, key)) continue;
        const auto rec = g_store.get_stats(key);
        if (!rec || (!rec->playcount && !rec->added && !rec->rating)) continue;
        ++with_data;
        const auto id = ids.find(std::to_string(track->get_subsong_index()) + "+" + track->get_path());
        if (id == ids.end()) {
            ++no_id;
            continue;
        }
        auto& e = by_id[id->second];
        // Tracks foo_playcount counts as one: one entry, numbers combined without adding up.
        e.rec = e.paths.empty() ? *rec : upc::merge(e.rec, *rec);
        e.id = id->second;
        e.paths.emplace_back(native_path(track), track->get_subsong_index());
    }
    if (by_id.empty()) {
        popup_message::g_show(PFC_string_formatter() << "Nothing to export: " << with_data << " library and playlist "
                                                     << "tracks have numbers, none has a foo_playcount ID.\n\n" << install_first,
                              title);
        return;
    }
    pfc::string8 file = "playcount export.xml";
    if (!fb2k::getOpenFileName(core_api::get_main_window(), "XML files|*.xml", 0, "xml", title, nullptr, file, TRUE))
        return;
    std::vector<upc::foo_playcount_entry> entries;
    for (auto& [id, e] : by_id) entries.push_back(std::move(e));
    std::ofstream out(fs_path(file), std::ios::binary);
    out << upc::foo_playcount_xml(entries);
    out.close();
    if (!out) {
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: could not write " << file);
        return;
    }
    pfc::string_formatter msg;
    msg << "Exported " << entries.size() << " foo_playcount entries (" << with_data - no_id << " tracks) to:\n" << file;
    if (no_id) msg << "\n\n" << no_id << " tracks with numbers have no foo_playcount ID yet and were left out. "
                   << install_first;
    msg << "\n\nImport it with foo_playcount's own command in Library > Playback Statistics. Loved marks, skips and "
           "the play history have no place in its format.";
    popup_message::g_show(msg, title);
}

// ---- CSV (Library > Ultimate Playcount) ----

void export_csv() {
    const char title[] = "Export to CSV";
    pfc::string8 file = "ultimate playcount.csv";
    if (!fb2k::getOpenFileName(core_api::get_main_window(), "CSV files|*.csv", 0, "csv", title, nullptr, file, TRUE))
        return;
    std::vector<upc::csv_row> rows;
    size_t plays = 0;
    for (auto& [key, rec] : g_store.all()) {
        rows.push_back({key, std::move(rec), g_store.play_times(key)});
        plays += rows.back().plays.size();
    }
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    const auto zone = upc::zone_name();
    std::ofstream out(fs_path(file), std::ios::binary);
    out << upc::records_csv(rows, zone);
    out.close();
    if (!out) {
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: could not write " << file);
        return;
    }
    popup_message::g_show(
        PFC_string_formatter()
            << "Exported " << rows.size() << " records with " << plays << " dated plays to:\n" << file
            << "\n\nTime zone: added, first_played and last_played are in this computer's local time (" << zone.c_str()
            << "); the play history (plays) is in UTC. Imported on a computer set to another time zone, the local "
               "dates shift by the difference.\n\nIn a spreadsheet: keep the dates as text and save as \"CSV UTF-8\". "
               "A cell holds about 1,500 dated plays; a longer history is cut off when the spreadsheet saves it, and "
               "the import then leaves that row out.",
        title);
}

void import_csv(bool overwrite) {
    const char* title = overwrite ? "Import from CSV, overwriting" : "Import from CSV, adding";
    pfc::string8 file;
    if (!fb2k::getOpenFileName(core_api::get_main_window(), "CSV files|*.csv", 0, "csv", title, nullptr, file, FALSE))
        return;
    std::ifstream in(fs_path(file), std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (!in.is_open() || in.bad()) {
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: could not read " << file);
        return;
    }
    // Keys are compared byte for byte: text in another encoding would make records nothing matches.
    if (!pfc::is_valid_utf8(text.c_str(), text.size())) {
        popup_message::g_show("The file isn't UTF-8 text. In a spreadsheet, save it as \"CSV UTF-8\".", title);
        return;
    }
    upc::csv_file data;
    try {
        data = upc::parse_records_csv(text);
    } catch (const std::exception& e) {
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: cannot import " << file, e);
        return;
    }

    const uint64_t revision = g_store.revision();
    std::vector<std::pair<std::string, upc::record>> batch;
    std::vector<std::pair<std::string, int64_t>> new_plays;
    std::vector<std::string> clear, errors = data.errors;
    std::set<std::string> seen;
    metadb_handle_list tracks;
    size_t fresh = 0, changed = 0, unchanged = 0, by_path = 0, no_track = 0;
    for (const auto& row : data.rows) {
        std::string key = row.key;
        auto existing = g_store.get(key);
        bool found = false;
        if (!row.rec.path.empty()) {
            const pfc::string8 path = row.rec.path.find("://") != std::string::npos
                                          ? pfc::string8(row.rec.path.c_str())
                                          : pfc::string8(PFC_string_formatter() << "file://" << row.rec.path.c_str());
            const auto track = metadb::get()->handle_create(path, row.rec.subsong);
            std::string track_key;
            if (key_of(track, track_key)) {
                found = true;
                tracks.add_item(track);
                // Exported with another record key pattern: the track's key here wins over one we don't have.
                if (!existing && track_key != key) {
                    key = track_key;
                    existing = g_store.get(key);
                    ++by_path;
                }
            }
        }
        if (!seen.insert(key).second) {
            errors.push_back("line " + std::to_string(row.line) + ": same record as an earlier line");
            continue;
        }
        const auto have = existing ? g_store.play_times(key) : std::vector<int64_t>{};
        upc::record base; // a new record: the file's labels, no numbers yet
        if (existing) base = *existing;
        else {
            base.artist = row.rec.artist;
            base.title = row.rec.title;
            base.album = row.rec.album;
            base.path = row.rec.path;
            base.subsong = row.rec.subsong;
        }
        const auto c = overwrite ? upc::csv_overwrite(base, have, row, data.has_plays) : upc::csv_add(base, have, row);
        if (existing && upc::same_stats(*existing, c.rec) && c.add_plays.empty() && !c.clear_plays) {
            ++unchanged;
            continue;
        }
        ++(existing ? changed : fresh);
        if (!existing && !found) ++no_track;
        batch.emplace_back(key, c.rec);
        if (c.clear_plays) clear.push_back(key);
        for (const auto at : c.add_plays) new_plays.emplace_back(key, at);
    }

    pfc::string_formatter msg;
    msg << data.rows.size() + data.errors.size() << " rows in " << file << "\n\nNew records: " << fresh
        << "\nUpdated records: " << changed << "\nAlready up to date: " << unchanged;
    if (by_path) msg << "\nFound by file path (the file has another record key): " << by_path;
    if (no_track) msg << "\nNew records whose track foobar2000 doesn't know right now: " << no_track;
    if (!new_plays.empty()) msg << "\nDated plays to add: " << new_plays.size();
    if (!clear.empty()) msg << "\nPlay histories replaced: " << clear.size();
    if (!errors.empty()) {
        msg << "\n\nLeft out, " << errors.size() << " rows:";
        for (size_t i = 0; i < errors.size() && i < 5; ++i) msg << "\n" << errors[i].c_str();
        if (errors.size() > 5) msg << "\n...";
    }
    const auto zone = upc::zone_name();
    const bool other_zone = !data.zone.empty() && data.zone != zone;
    if (other_zone)
        msg << "\n\nTIME ZONE WARNING: the file's dates were written in " << data.zone.c_str()
            << ", this computer is set to " << zone.c_str() << ". Added, first played and last played will be off by "
               "the difference. The play history is in UTC and is not affected.";
    else
        msg << "\n\nTime zone: added, first played and last played are read as this computer's local time ("
            << zone.c_str() << "); the play history as UTC.";
    if (batch.empty()) {
        popup_message::g_show(msg << "\n\nNothing to import.", title);
        return;
    }
    msg << "\n\n"
        << (overwrite ? "Overwriting: for each record in the file, play count, dates, rating and loved mark become the "
                        "file's, empty ones included."
                      : "Adding: dated plays missing here join the history and the play count. Plays without a date "
                        "aren't added up: the larger number of them is kept. Earliest first played and added, latest "
                        "last played. A rating or loved mark set here stays; empty ones are taken from the file.");
    if (overwrite)
        msg << (data.has_plays ? " Its play history replaces the one here." : " The file has no plays column: "
                                                                               "the play history here stays.");
    msg << " Records not in the file aren't touched.\n\nA backup of your Ultimate Playcount database is made first. "
           "Import now?";
    if (uMessageBox(core_api::get_main_window(), msg, title,
                    MB_YESNO | (other_zone || !errors.empty() ? MB_ICONWARNING : MB_ICONQUESTION)) != IDYES)
        return;

    pfc::string8 backup;
    try {
        backup = make_backup("import");
    } catch (const std::exception& e) {
        popup_message::g_complain("Ultimate Playcount: import failed, nothing was changed", e);
        return;
    }
    try {
        g_store.put_many(batch, {}, {}, new_plays, {}, revision, {}, {}, nullptr, clear);
    } catch (const std::exception& e) {
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: import failed. The backup made "
                                                            "before it: " << backup, e);
        return;
    }
    metadb_io::get()->dispatch_refresh(tracks);
    popup_message::g_show(PFC_string_formatter() << "Imported " << batch.size() << " records.\n\nBackup: " << backup,
                          title);
}

void import_enhanced_stats() {
    if (!import_source("foo_enhanced_playcount", {"played_times_js", "lastfm_played_times_js"})) return;
    // Its storage isn't documented: read its fields while it is installed. Its Last.fm plays and its local ones stay
    // apart here too: the first go to the Last.fm numbers, the second to the play history. No count or date changes.
    const auto tracks = known_tracks();
    const auto local_script = compile("[%played_times_js%]"), lastfm_script = compile("[%lastfm_played_times_js%]");
    import_plan plan([](upc::record ours, const upc::record&) { return ours; });
    size_t with_data = 0, plays = 0, scrobbles = 0;
    pfc::string8 text;
    for (const auto& track : tracks) {
        const auto info = track->query_v2_().info;
        if (!info.is_valid() || info->info().meta_exists("played_times_js") ||
            info->info().meta_exists("lastfm_played_times_js")) continue;
        track->format_title(nullptr, text, local_script, nullptr);
        const auto times = upc::parse_played_times_ms(text.c_str());
        track->format_title(nullptr, text, lastfm_script, nullptr);
        std::optional<upc::lastfm_track> lastfm;
        if (auto scrobbled = upc::parse_played_times_ms(text.c_str()); !scrobbled.empty()) {
            // The count is the scrobbles listed: its %lastfm_play_count% can be one higher (its "increment" option).
            lastfm.emplace();
            lastfm->playcount = static_cast<uint32_t>(scrobbled.size());
            lastfm->times = std::move(scrobbled); // fetched_at 0: "Update Last.fm numbers for all tracks" asks again
        }
        if (times.empty() && !lastfm) continue;
        ++with_data;
        plays += times.size();
        scrobbles += lastfm ? lastfm->times.size() : 0;
        plan.add(track, upc::record{}, times, lastfm);
    }
    if (!with_data) {
        popup_message::g_show("No play times found in the library or playlists. Enhanced Playback Statistics must be "
                              "installed and enabled for the import.",
                              "Import from Enhanced Playback Statistics");
        return;
    }
    plan.confirm_and_apply("Enhanced Playback Statistics",
                           PFC_string_formatter() << "Enhanced Playback Statistics has " << plays << " local plays and "
                                                  << scrobbles << " Last.fm scrobbles of " << with_data << " of "
                                                  << tracks.get_count() << " library and playlist tracks.",
                           "Its Last.fm scrobbles become the Last.fm numbers (upc_lastfm_ fields) of tracks that have "
                           "none yet; tracks already looked up on Last.fm keep theirs. Its local plays go to the play "
                           "history only, those from before the history's first play of the track. Play counts, "
                           "dates, ratings and loved marks are not changed, and nothing is mixed between local and "
                           "Last.fm.");
}

void import_loved(bool listenbrainz) {
    const std::string site = listenbrainz ? "ListenBrainz" : "Last.fm";
    const std::string title = "Import loved tracks from " + site;
    std::vector<upc::lastfm_row> loved;
    if (listenbrainz ? !download_listenbrainz_loved(loved) : !download_lastfm_loved(loved)) return;
    if (loved.empty()) {
        popup_message::g_show((site + " has no loved tracks for this user.").c_str(), title.c_str());
        return;
    }
    std::set<std::string> keys, mbids, ids; // ids: the names that come with an id
    for (const auto& r : loved) {
        if (!r.artist.empty() && !r.track.empty()) {
            const auto key = upc::match_key(r.artist, r.track);
            keys.insert(key);
            if (listenbrainz && !r.mbid.empty()) ids.insert(key);
        }
        if (listenbrainz && !r.mbid.empty()) mbids.insert(r.mbid);
    }
    import_plan plan(upc::merge);
    size_t matched = 0;
    for (const auto& track : known_tracks()) {
        bool hit = false;
        if (listenbrainz) {
            std::vector<std::string> mkeys;
            std::string mbid;
            if (listen_keys(track->query_v2_(), mkeys, mbid)) {
                if (mbid.empty()) {
                    hit = g_store.loved_in(mkeys, keys, mbids);
                } else {
                    // A tagged track goes by its id; by name only when the list has no id for that name.
                    bool named = false, with_id = false;
                    for (const auto& k : mkeys) {
                        named = named || keys.count(k);
                        with_id = with_id || ids.count(k);
                    }
                    hit = mbids.count(mbid) || (named && !with_id);
                }
            }
        } else {
            std::string artist, name;
            hit = names_of(track, artist, name) && keys.count(upc::match_key(artist, name)) > 0;
        }
        if (!hit) continue;
        ++matched;
        upc::record r;
        r.loved = 1; // merge only ever adds the mark: it never removes one or turns a hate into a love
        plan.add(track, r);
    }
    plan.confirm_and_apply((site + " loved tracks").c_str(), PFC_string_formatter() << site.c_str() << " has " << loved.size()
                                                                          << " loved tracks; " << matched
                                                                          << " library and playlist tracks match them.",
                        "Only the loved mark is set; nothing else changes and no mark is removed.");
}

// "1234 records, 5678 plays, last played 2026-12-24 10:00:00"
std::string summary_of(const upc::store& s) {
    uint64_t plays = 0;
    int64_t last = 0;
    const auto records = s.all();
    for (const auto& [key, r] : records) {
        plays += r.playcount;
        last = (std::max)(last, r.last_played);
    }
    return std::to_string(records.size()) + " records, " + std::to_string(plays) + " plays, last played " +
           (last ? upc::format_date(last) : "never");
}

// Checks a copy of the chosen file, then leaves it for the next start (init_stage_impl::finish_restore): background
// lookups and listens use the open database, so it can't be swapped under them.
void restore_backup() {
    constexpr char title[] = "Restore backup";
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(backup_folder(), ec);
    pfc::string8 file;
    if (!fb2k::getOpenFileName(core_api::get_main_window(), "Ultimate Playcount backups|*.db;*.bak", 0, "db", title,
                               utf8_path(backup_folder()), file, FALSE))
        return;
    if (fs::equivalent(fs_path(file), database_path(), ec)) {
        popup_message::g_show("That is the database in use, not a backup.", title);
        return;
    }
    const auto copy = database_path("-restore-check");
    auto discard = [&] { // opening a backup of an older version upgrades the copy, which leaves a .bak of it
        for (const char* suffix : {"", "-journal", "-before-ids.bak", "-before-v4.bak"})
            fs::remove(fs::path(copy) += suffix, ec);
    };
    discard();
    std::string found;
    try {
        if (!fs::copy_file(fs_path(file), copy, ec) || ec)
            throw std::runtime_error("cannot copy the file (error " + std::to_string(ec.value()) + ")");
        upc::store check;
        check.open(utf8_path(copy).c_str());
        if (!check.size()) throw std::runtime_error("the file has no Ultimate Playcount records");
        found = summary_of(check);
    } catch (const std::exception& e) {
        discard();
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: cannot restore " << file, e);
        return;
    }
    pfc::string_formatter msg;
    msg << "Replace the whole Ultimate Playcount database with this backup?\n\nBackup: " << file << "\n" << found.c_str()
        << "\n\nNow: " << (g_store.is_open() ? summary_of(g_store).c_str() : "the database can't be opened")
        << "\n\nEverything recorded since the backup (plays, ratings, marks) is replaced. The database in use now is "
           "kept in the backup folder.\n\nfoobar2000 restarts to do this. Restore and restart now?";
    if (uMessageBox(core_api::get_main_window(), msg, title, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) {
        discard();
        return;
    }
    fs::rename(copy, database_path(restore_suffix), ec);
    const auto error = ec;
    discard();
    if (error) {
        popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: the backup was not restored (error "
                                                         << error.value() << ")");
        return;
    }
    if (!standard_commands::main_restart())
        popup_message::g_show("Restart foobar2000 to finish restoring the backup.", title);
}

constexpr GUID guid_mainmenu_group = {0x6c99a9bb, 0xfc13, 0x4e10, {0xb0, 0x26, 0xc5, 0x6e, 0x32, 0x18, 0x75, 0x1b}};
mainmenu_group_popup_factory g_mainmenu_group(guid_mainmenu_group, mainmenu_groups::library,
                                              mainmenu_commands::sort_priority_dontcare, "Ultimate Playcount");

// Library > Ultimate Playcount, in sections split by a line. The command GUIDs never change: keyboard shortcuts
// and skins point at them.
struct menu_command {
    GUID id;
    const char* name;
    const char* description;
    void (*run)();
};

class mainmenu_section : public mainmenu_commands {
public:
    template <size_t n>
    mainmenu_section(const GUID& group, const menu_command (&commands)[n]) : m_group(group), m_commands(commands), m_count(n) {}
    t_uint32 get_command_count() override { return static_cast<t_uint32>(m_count); }
    GUID get_command(t_uint32 i) override { return m_commands[i].id; }
    void get_name(t_uint32 i, pfc::string_base& out) override { out = m_commands[i].name; }
    bool get_description(t_uint32 i, pfc::string_base& out) override {
        out = m_commands[i].description;
        return true;
    }
    GUID get_parent() override { return m_group; }
    void execute(t_uint32 i, service_ptr_t<service_base>) override {
        // A damaged database is when restoring is needed most.
        if (!g_store.is_open() && m_commands[i].run != restore_backup) {
            popup_message::g_show("The Ultimate Playcount database is not available.", "Ultimate Playcount");
            return;
        }
        m_commands[i].run();
    }

private:
    const GUID m_group;
    const menu_command* const m_commands;
    const size_t m_count;
};

constexpr menu_command import_commands[] = {
    {{0xc1d3152e, 0xbd2b, 0x4898, {0xa6, 0xd5, 0x46, 0xb2, 0xe6, 0x1a, 0x3e, 0xcc}}, "Import from Playcount 2003...",
     "Imports play counts, dates, ratings and loved marks stored by foo_playcount_2003.", import_playcount2003},
    {{0x8b1b2c09, 0x7e2a, 0x4099, {0xa4, 0x02, 0xc0, 0x6c, 0xb7, 0xc5, 0xad, 0x9b}}, "Import from foo_playcount...",
     "Imports play counts, dates and ratings from foo_playcount (it must be installed).", import_foo_playcount},
    {{0x2f6c4a18, 0x93d7, 0x4b5e, {0x8a, 0x61, 0xd0, 0x7e, 0x15, 0xb3, 0xc9, 0x44}},
     "Import from Enhanced Playback Statistics...",
     "Imports every dated play from Enhanced Playback Statistics (it must be installed).", import_enhanced_stats},
    {{0xf9d56263, 0xdc79, 0x4efa, {0xaf, 0xb2, 0xee, 0xc3, 0x9d, 0xd8, 0x0e, 0x2a}}, "Export for foo_playcount...",
     "Writes play counts, dates and ratings as an XML file foo_playcount can import.", export_foo_playcount},
    {{0xe3796c4f, 0x37c9, 0x48ec, {0x8e, 0xd0, 0x28, 0x61, 0xc5, 0xdd, 0x56, 0x10}}, "Export to CSV...",
     "Writes every record, with its dated plays, as a CSV file for spreadsheets or another computer.", export_csv},
    {{0x267d77e6, 0xeb1a, 0x44fa, {0x8c, 0x03, 0xb5, 0x0b, 0xe0, 0x9d, 0x6b, 0x9b}},
     "Import from CSV, adding to existing data...",
     "Adds the records and dated plays of a CSV export to the ones here, without counting a play twice.",
     [] { import_csv(false); }},
    {{0xab98fb24, 0xf7c2, 0x496e, {0x9a, 0x75, 0xd3, 0x6f, 0x3f, 0x38, 0xae, 0xe0}},
     "Import from CSV, overwriting existing data...",
     "Replaces the numbers and play history of each record in a CSV file with the file's.", [] { import_csv(true); }},
};
constexpr menu_command lastfm_commands[] = {
    {{0xa4e19c73, 0x5d02, 0x4f86, {0x9b, 0x3a, 0x71, 0xc8, 0x0e, 0xd5, 0x62, 0xf9}},
     "Update Last.fm numbers for all tracks...",
     "Asks Last.fm about every track that has no recent Last.fm numbers, in the background.", lastfm_update_all},
    {{0x6b3d7f20, 0xe1c4, 0x4a95, {0x82, 0x0d, 0x4c, 0x9e, 0xb7, 0x13, 0xa6, 0x58}}, "Stop Last.fm updates",
     "Drops the tracks still waiting to be looked up on Last.fm.", lastfm_stop_updates},
    {{0xd2f08b35, 0x47a9, 0x4c1e, {0x9d, 0x66, 0x0b, 0xe3, 0x58, 0x21, 0xa7, 0x9c}},
     "Import loved tracks from Last.fm...",
     "Marks the tracks you loved on Last.fm as loved here. Nothing is unmarked.", [] { import_loved(false); }},
};
constexpr menu_command listenbrainz_commands[] = {
    {{0x7e30c9a1, 0x4b85, 0x4d12, {0xb6, 0x4f, 0x28, 0xa0, 0x1d, 0xe7, 0x93, 0x5c}}, "Sync ListenBrainz history...",
     "Adds the listens ListenBrainz has recorded since the last sync.", [] { run_listenbrainz_sync(false); }},
    {{0x19fa5d62, 0xc047, 0x4e38, {0x85, 0xb1, 0x6a, 0xd4, 0x03, 0xf2, 0x8e, 0x77}},
     "Download all ListenBrainz history...",
     "Reads your whole ListenBrainz history again; listens already here are skipped.",
     [] { run_listenbrainz_sync(true); }},
    {{0x4ac7e083, 0x61d9, 0x4b2a, {0x9f, 0x15, 0xc8, 0x3b, 0x70, 0xa4, 0x12, 0xde}},
     "Import loved tracks from ListenBrainz...",
     "Marks the tracks you loved on ListenBrainz as loved here. Nothing is unmarked.", [] { import_loved(true); }},
};
constexpr menu_command database_commands[] = {
    {{0x5b8470dd, 0xcb58, 0x4323, {0xa8, 0x08, 0xaf, 0x24, 0x13, 0x5d, 0x42, 0x04}}, "Clean database...",
     "Lists records whose track is gone or whose tags changed, to merge or remove them.", run_cleanup},
    {{0x6f38e142, 0xfbe2, 0x4152, {0xb2, 0xdb, 0x97, 0x9c, 0xce, 0x0a, 0x3c, 0x47}}, "Restore backup...",
     "Replaces the database with one of its backups, after asking. foobar2000 restarts.", restore_backup},
};

constexpr GUID guid_mainmenu_import = {0x704bbbc6, 0x7658, 0x47d4, {0xb9, 0xa0, 0xa9, 0x73, 0x16, 0x99, 0x42, 0xa2}};
constexpr GUID guid_mainmenu_lastfm = {0x2afdcd79, 0xa2d4, 0x4087, {0xab, 0xd0, 0xeb, 0x29, 0x83, 0x09, 0x35, 0x28}};
constexpr GUID guid_mainmenu_listenbrainz = {0xc9c1647b, 0xb8f8, 0x430e, {0xb8, 0xf8, 0xab, 0x53, 0x2e, 0xba, 0x5b, 0xcf}};
constexpr GUID guid_mainmenu_database = {0x998ba617, 0x2a7b, 0x4ba8, {0xbc, 0x6a, 0xbe, 0x02, 0xc0, 0x82, 0xa2, 0xb0}};
mainmenu_group_factory g_mainmenu_import(guid_mainmenu_import, guid_mainmenu_group, 0);
mainmenu_group_factory g_mainmenu_lastfm(guid_mainmenu_lastfm, guid_mainmenu_group, 1);
mainmenu_group_factory g_mainmenu_listenbrainz(guid_mainmenu_listenbrainz, guid_mainmenu_group, 2);
mainmenu_group_factory g_mainmenu_database(guid_mainmenu_database, guid_mainmenu_group, 3);
service_factory_single_t<mainmenu_section> g_import_section(guid_mainmenu_import, import_commands);
service_factory_single_t<mainmenu_section> g_lastfm_section(guid_mainmenu_lastfm, lastfm_commands);
service_factory_single_t<mainmenu_section> g_listenbrainz_section(guid_mainmenu_listenbrainz, listenbrainz_commands);
service_factory_single_t<mainmenu_section> g_database_section(guid_mainmenu_database, database_commands);

} // namespace
