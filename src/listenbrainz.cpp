#include "stdafx.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

#include "config.h"
#include "core.h"
#include "listenbrainz_core.h"
#include "time_format.h"

namespace cfg = upc_cfg;

namespace upc_fb {

namespace {

constexpr int page_size = 1000; // the most ListenBrainz returns per request

struct fetched {
    std::vector<upc::lastfm_row> rows;
    std::string error;
};

// One request, tried again a few times when ListenBrainz is busy, the connection drops or the reply can't be read
// (it sometimes sends an empty one). `get` returns a page with `error` / `error_code`.
template <typename Page, typename Get> Page with_retries(abort_callback& abort, Get get) {
    Page result;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt) abort.sleep(5.0 * attempt);
        bool retry = false;
        try {
            result = get();
            retry = !result.error.empty() &&
                    (!result.error_code || upc::is_temporary_listenbrainz_error(result.error_code));
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            result = {};
            result.error = std::string("could not reach ListenBrainz: ") + e.what();
            retry = true;
        }
        if (!retry) break;
    }
    return result;
}

upc::listens_page fetch_page(const std::string& user, int64_t max_ts, int64_t min_ts, abort_callback& abort) {
    return with_retries<upc::listens_page>(abort, [&] {
        return upc::parse_listens(http_get(upc::listens_url(user, page_size, max_ts, min_ts), abort));
    });
}

// The whole history (since == 0) or the listens since `since`. Returns the error text, empty = fine.
std::string fetch_listens(const std::string& user, int64_t since, std::vector<upc::lastfm_row>& rows,
                          abort_callback& abort, const std::function<void()>& progress = {}) {
    int64_t max_ts = 0, min_ts = since ? since - 1 : 0;
    for (;;) {
        abort.check();
        if (progress) progress();
        const auto page = fetch_page(user, max_ts, min_ts, abort);
        if (!page.error.empty()) return page.error;
        if (!page.raw_count) return {};
        rows.insert(rows.end(), page.items.begin(), page.items.end());
        if (page.items.empty()) return "Listen page contains no usable dates";
        if (page.raw_count < page_size) return {}; // the last page (unusable listens still fill a page)
        int64_t oldest = page.items.front().at, newest = oldest;
        for (const auto& r : page.items) {
            oldest = (std::min)(oldest, r.at);
            newest = (std::max)(newest, r.at);
        }
        if (!upc::next_page(since != 0, oldest, newest, max_ts, min_ts)) return "Listen history cursor stopped advancing";
        abort.sleep(0.5);
    }
}

// The loved (score 1) or hated (score -1) tracks. Returns the error text, empty = fine.
std::string fetch_feedback(const std::string& user, int score, std::vector<upc::lastfm_row>& rows,
                           abort_callback& abort) {
    size_t offset = 0, total = 0;
    for (;;) {
        abort.check();
        const auto page = with_retries<upc::feedback_page>(abort, [&] {
            return upc::parse_feedback(http_get(upc::feedback_url(user, score, page_size, offset), abort));
        });
        if (!page.error.empty()) return page.error;
        if (!offset) total = page.total;
        if (total != page.total || offset + page.raw_count > total || (!page.raw_count && offset != total))
            return "Feedback download was incomplete or changed while reading";
        rows.insert(rows.end(), page.items.begin(), page.items.end());
        offset += page.raw_count;
        if (offset == total) return {};
        abort.sleep(0.5);
    }
}

// A cheap look at both lists (one entry each): their totals and newest dates. A new love or hate becomes the newest
// entry and a removed one lowers the total, so the same answer as last time means nothing changed. Empty on error.
std::string feedback_seen(const std::string& user, abort_callback& abort) {
    std::string out;
    for (int score : {1, -1}) {
        const auto page = with_retries<upc::feedback_page>(
            abort, [&] { return upc::parse_feedback(http_get(upc::feedback_url(user, score, 1, 0), abort)); });
        if (!page.error.empty()) {
            if (cfg::debug.get()) FB2K_console_formatter() << log_prefix << "ListenBrainz feedback check failed. Reading both lists.";
            return {};
        }
        out += std::to_string(page.total) + ":" + std::to_string(page.newest) + " ";
    }
    return out;
}

std::string fetch_loved(const std::string& user, std::vector<upc::lastfm_row>& loved,
                        std::vector<upc::lastfm_row>& hated, abort_callback& abort) {
    auto error = fetch_feedback(user, 1, loved, abort);
    return error.empty() ? fetch_feedback(user, -1, hated, abort) : error;
}

bool log_on() { return cfg::debug.get() || cfg::log_brief.get(); }

// One console line per new listen: when, what, and which track it now counts for, so a listen that doesn't reach
// a track can be told from one that never arrived. `candidates`: the tracks with the listens' artists or ids.
void log_listens(const std::vector<upc::lastfm_row>& added, metadb_handle_list_cref candidates) {
    struct counted {
        std::vector<int64_t> times;
        std::string name;
    };
    std::vector<counted> tracks;
    for (const auto& t : candidates) {
        std::vector<std::string> mkeys;
        std::string mbid, artist, title;
        if (!listen_keys(t->query_v2_(), mkeys, mbid)) continue;
        names_of(t, artist, title);
        tracks.push_back({g_store.listen_times(mkeys, mbid), artist + " - " + title});
    }
    for (const auto& r : added) {
        pfc::string_formatter line;
        line << "ListenBrainz: new listen " << upc::format_date(r.at).c_str() << " " << r.artist.c_str() << " - "
             << r.track.c_str();
        size_t hits = 0;
        const counted* first = nullptr;
        for (const auto& t : tracks)
            if (std::binary_search(t.times.begin(), t.times.end(), r.at) && !hits++) first = &t;
        if (!first) {
            line << ": no track matches it (needs the same MUSICBRAINZ_TRACKID tag, or exactly this artist and title)";
        } else {
            line << ": counted for " << first->name.c_str() << ", now " << first->times.size() << " listens";
            if (hits > 1) line << " (and " << hits - 1 << " more tracks)";
        }
        FB2K_console_formatter() << log_prefix << line;
    }
}

// Redraws the tracks the new and corrected listens can belong to (same artist or recording id), and logs the new ones.
// Main thread.
void refresh_listened(const std::vector<upc::lastfm_row>& added, const std::vector<upc::lastfm_row>& corrected = {},
                      bool log = log_on()) {
    const auto tracks = known_tracks();
    if (added.size() + corrected.size() > 500) {
        if (log && !added.empty()) FB2K_console_formatter() << log_prefix << "ListenBrainz: " << added.size() << " new listens";
        metadb_io::get()->dispatch_refresh(tracks);
        return;
    }
    std::set<std::string> artists, mbids;
    for (const auto* rows : {&added, &corrected})
        for (const auto& r : *rows) {
            artists.insert(upc::match_key(r.artist.substr(0, r.artist.find(',')), ""));
            artists.insert(upc::match_key(r.artist, ""));
            if (!r.mbid.empty()) mbids.insert(r.mbid);
        }
    std::vector<char> hit(tracks.get_count(), 0);
    metadb_v2::get()->queryMultiParallel_(tracks, [&](size_t i, const metadb_v2::rec_t& rec) {
        if (!rec.info.is_valid()) return;
        const auto& info = rec.info->info();
        const char* artist = info.meta_get("artist", 0);
        const char* mbid = info.meta_get("musicbrainz_trackid", 0);
        hit[i] = (artist && artists.count(upc::match_key(artist, ""))) || (mbid && mbids.count(mbid));
    });
    metadb_handle_list changed;
    for (size_t i = 0; i < tracks.get_count(); ++i)
        if (hit[i]) changed.add_item(tracks[i]);
    if (changed.get_count()) metadb_io::get()->dispatch_refresh(changed);
    if (log && !added.empty()) {
        if (added.size() <= 20) log_listens(added, changed);
        else FB2K_console_formatter() << log_prefix << "ListenBrainz: " << added.size() << " new listens";
    }
}

// Worker thread: queued actions (pending_love::operation) for tracks ListenBrainz doesn't know. Looked up once per run.
std::set<int64_t> g_unknown;

// Bind every pending batch to the verified token owner. Uncertain replies leave the action queued.
void send_loves(uint64_t generation, const std::string& user, const std::string& token, abort_callback& abort) {
    if (token.empty() || user.empty() || generation != lb_account.generation) return;
    const auto pending = g_store.pending_loves();
    if (pending.empty()) return;
    try {
        const auto owner = upc::token_owner(http_get("https://api.listenbrainz.org/1/validate-token", abort, token));
        if (owner.empty() || _stricmp(owner.c_str(), user.c_str())) {
            FB2K_console_formatter() << log_prefix << "ListenBrainz did not confirm the token for this user. Feedback kept.";
            return;
        }
    } catch (const exception_aborted&) { throw; }
    catch (const std::exception&) {
        FB2K_console_formatter() << log_prefix << "ListenBrainz token verification failed. Feedback kept.";
        return;
    }
    size_t sent = 0, unresolved = 0;
    for (const auto& p : pending) {
        abort.check();
        if (generation != lb_account.generation) return;
        try {
            if (p.conflict) {
                ++unresolved;
                FB2K_console_formatter() << log_prefix << "ListenBrainz: conflicting legacy actions for "
                    << p.artist.c_str() << " - " << p.title.c_str() << ". Choose Love, Hate or Unlove again.";
                continue;
            }
            auto id = p.mbid;
            if (id.empty()) {
                const auto known = g_store.listen_mbid({upc::match_key(p.artist, p.title)});
                if (known) id = *known;
                if (known && id.empty()) {
                    if (g_unknown.count(p.operation)) continue;
                    const auto found = upc::parse_lookup(http_get(upc::lookup_url(p.artist, p.title), abort, token));
                    if (found) id = *found;
                    if (found && id.empty()) g_unknown.insert(p.operation);
                }
            }
            if (!upc::is_mbid(id)) {
                ++unresolved;
            } else {
                if (generation != lb_account.generation) return;
                const auto reply = http_post_json("https://api.listenbrainz.org/1/feedback/recording-feedback",
                                                  upc::feedback_body(id, p.score), token, abort);
                if (upc::feedback_accepted(reply)) {
                    std::lock_guard lock(lb_account.gate);
                    if (generation != lb_account.generation) return;
                    if (g_store.finish_love(p, id)) ++sent;
                } else ++unresolved;
            }
        } catch (const exception_aborted&) { throw; }
        catch (const std::exception&) { ++unresolved; }
        abort.sleep(0.3);
    }
    if (sent || unresolved)
        FB2K_console_formatter() << log_prefix << "ListenBrainz: confirmed " << sent << " feedback actions, "
                                 << unresolved << " unresolved and kept for retry";
    if (sent) fb2k::inMainThread([generation] {
        if (generation == lb_account.generation) metadb_io::get()->dispatch_refresh(known_tracks());
    });
}

// One background thread, one job at a time: the automatic sync and sending Love / Hate / Unlove.
class worker {
public:
    ~worker() { stop(); }

    void add(std::function<void(abort_callback&)> job) {
        std::lock_guard lock(m_mutex);
        if (m_stop) return;
        m_jobs.push_back(std::move(job));
        if (!m_thread.joinable()) m_thread = std::thread([this] { run(); });
        m_cv.notify_all();
    }

    void stop() {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
            m_abort.set();
            m_cv.notify_all();
        }
        if (m_thread.joinable()) m_thread.join();
    }

private:
    void run() {
        for (;;) {
            std::function<void(abort_callback&)> job;
            {
                std::unique_lock lock(m_mutex);
                m_cv.wait(lock, [&] { return m_stop || !m_jobs.empty(); });
                if (m_stop) return;
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
            }
            try {
                job(m_abort);
            } catch (const exception_aborted&) {
                return;
            } catch (const std::exception& e) {
                FB2K_console_formatter() << log_prefix << "ListenBrainz: " << e.what();
            }
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::function<void(abort_callback&)>> m_jobs;
    bool m_stop = false;
    abort_callback_impl m_abort;
    std::thread m_thread;
};

// Built on first use: abort_callback_impl can't be made while the DLL is loading.
worker& the_worker() {
    static worker w;
    return w;
}

constexpr int64_t auto_every = 600; // seconds between two automatic syncs
constexpr int64_t after_track = 30; // the scrobbler needs a moment to send the listen
// Listens sent late (offline players) are older than the newest one stored. Within a day the overlap gets them;
// later ones show up as a difference in the totals, compared once a day, and the whole history is read again.
constexpr int64_t overlap = 86400;
constexpr int64_t compare_every = 86400;
int64_t g_track_due = 0;
int64_t g_due = 0;      // main thread: unix time of the next sync
int64_t g_loved_at = 0; // main thread: when the loved tracks were last checked (not after every track)
// Worker thread: feedback_seen() at the last full download, and when it was. A full download at least once a day
// also picks up what the check can't see (ListenBrainz renaming or re-mapping a recording).
uint64_t g_feedback_generation = 0;
std::string g_feedback_seen;
int64_t g_feedback_read_at = 0;
std::atomic<bool> g_syncing{false};
fb2k::objRef g_timer;

// `asked`: right-click > Update from ListenBrainz: now, even with the automatic fetching off.
void sync_tick(bool asked) {
    const auto user = lb_account.user;
    const auto generation = lb_account.generation.load();
    if (user.empty() || !g_store.is_open() || g_syncing) return;
    const int64_t now = unix_now();
    if (!asked && now < g_due && (!g_track_due || now < g_track_due)) return;
    if (asked || now >= g_due) g_due = now + auto_every;
    g_track_due = 0;
    const std::string token = cfg::listenbrainz_token.get().c_str();
    if (!asked && !cfg::listenbrainz_auto.get()) {
        // Fetching is off, but a Love made offline still has to arrive.
        if (!token.empty())
            the_worker().add([generation, user, token](abort_callback& abort) { send_loves(generation, user, token, abort); });
        return;
    }
    const bool loved_too = asked || now - g_loved_at >= auto_every;
    if (loved_too) g_loved_at = now;
    const int64_t latest = g_store.listens_latest();
    const int64_t since = latest ? (std::max<int64_t>)(latest - overlap, 1) : 0;
    const bool compare = now - cfg::listenbrainz_checked.get() >= compare_every;
    const int64_t gap = cfg::listenbrainz_gap.get();
    g_syncing = true;
    the_worker().add([generation, user, token, since, loved_too, compare, gap, asked](abort_callback& abort) {
        struct done {
            ~done() { g_syncing = false; }
        } reset;
        if (generation != lb_account.generation) return;
        if (g_feedback_generation != generation) {
            g_feedback_generation = generation;
            g_feedback_seen.clear();
            g_feedback_read_at = 0;
        }
        send_loves(generation, user, token, abort);
        std::vector<upc::lastfm_row> rows, loved, hated;
        auto added = std::make_shared<std::vector<upc::lastfm_row>>();
        auto corrected = std::make_shared<std::vector<upc::lastfm_row>>();
        auto save = [&] {
            std::lock_guard lock(lb_account.gate);
            if (generation != lb_account.generation) return false;
            if (!rows.empty()) g_store.add_listens(rows, added.get(), corrected.get());
            return true;
        };
        std::string error = fetch_listens(user, since, rows, abort);
        if (error.empty() && !save()) return;
        if (error.empty() && compare) {
            const int64_t remote = upc::parse_listen_count(http_get(upc::listen_count_url(user), abort));
            const auto local = [] { return static_cast<int64_t>(g_store.listens_total()); };
            int64_t known = gap;
            // since == 0: everything was just read, so the difference is what can't be brought in.
            if (remote >= 0 && since && upc::listens_missing(remote, local(), known)) {
                FB2K_console_formatter() << log_prefix << "ListenBrainz has " << remote << " listens, " << local()
                                         << " are here: reading the whole history again";
                rows.clear();
                error = fetch_listens(user, 0, rows, abort);
                if (error.empty() && !save()) return;
            }
            if (remote >= 0 && remote < local())
                FB2K_console_formatter() << log_prefix << "ListenBrainz has " << remote << " listens, " << local()
                                         << " are here: Library > Ultimate Playcount > Download all ListenBrainz "
                                            "history... removes the ones it no longer has";
            if (remote >= 0 && error.empty()) {
                const int64_t left = (std::max<int64_t>)(remote - local(), 0);
                fb2k::inMainThread([generation, left] {
                    if (generation != lb_account.generation) return;
                    cfg::listenbrainz_gap = left;
                    cfg::listenbrainz_checked = unix_now();
                });
            }
        }
        bool loved_changed = false;
        if (generation != lb_account.generation) return;
        if (error.empty() && loved_too) {
            const std::string seen = feedback_seen(user, abort); // empty (failed): read it all anyway
            if (asked || seen.empty() || seen != g_feedback_seen || unix_now() - g_feedback_read_at >= 86400) {
                error = fetch_loved(user, loved, hated, abort);
                if (error.empty()) {
                    std::lock_guard lock(lb_account.gate);
                    if (generation != lb_account.generation) return;
                    loved_changed = g_store.set_loved(loved, hated);
                    g_feedback_seen = seen;
                    g_feedback_read_at = unix_now();
                    if (cfg::debug.get() || cfg::log_brief.get())
                        FB2K_console_formatter() << log_prefix << "ListenBrainz: read " << loved.size() << " loved, "
                                                 << hated.size() << " hated tracks"
                                                 << (loved_changed ? "" : " (no change)");
                }
            }
        }
        if (!error.empty()) FB2K_console_formatter() << log_prefix << "ListenBrainz: " << error.c_str();
        else if (asked && added->empty()) FB2K_console_formatter() << log_prefix << "ListenBrainz: no new listens";
        if (added->empty() && !loved_changed && corrected->empty()) return;
        fb2k::inMainThread([generation, added, loved_changed, corrected, asked] {
            if (generation != lb_account.generation) return;
            if (!added->empty() || !corrected->empty()) refresh_listened(*added, *corrected, asked || log_on());
            if (loved_changed) metadb_io::get()->dispatch_refresh(known_tracks());
        });
    });
}

class auto_sync : public initquit {
public:
    void on_init() override { g_timer = fb2k::registerTimer(5.0, [] { sync_tick(false); }); }
    void on_quit() override {}
};
FB2K_SERVICE_FACTORY(auto_sync);

} // namespace

void stop_listenbrainz() {
    g_timer.release();
    the_worker().stop();
}

void reset_listenbrainz_jobs() {
    g_track_due = g_due = g_loved_at = 0;
}

void listenbrainz_track_ended() {
    if (!g_track_due) g_track_due = unix_now() + after_track;
}

void listenbrainz_update_now() {
    if (lb_account.user.empty()) {
        popup_message::g_show("Enter your ListenBrainz user name first: Preferences > Tools > Ultimate Playcount > "
                              "ListenBrainz.",
                              "Update from ListenBrainz");
        return;
    }
    if (g_syncing) {
        FB2K_console_formatter() << log_prefix << "ListenBrainz: already fetching";
        return;
    }
    sync_tick(true);
}

void listenbrainz_love(metadb_handle_list_cref tracks, int score) {
    const auto user = lb_account.user;
    const auto generation = lb_account.generation.load();
    if (user.empty() || !g_store.is_open()) return;
    std::vector<upc::pending_love> loves;
    for (const auto& track : tracks) {
        upc::pending_love p;
        std::vector<std::string> keys;
        if (!names_of(track, p.artist, p.title) || !listen_keys(track->query_v2_(), keys, p.mbid)) continue;
        if (!upc::is_mbid(p.mbid)) {
            const auto mapped = g_store.listen_mbid(keys);
            if (!mapped) {
                for (const auto& [id, target] : g_store.feedback_targets(keys, score)) {
                    if (!upc::is_mbid(id)) continue;
                    p.mbid = id;
                    p.score = target;
                    loves.push_back(p);
                }
                continue;
            }
            p.mbid = *mapped;
        }
        if (!upc::is_mbid(p.mbid)) p.mbid.clear();
        p.score = score;
        loves.push_back(std::move(p));
    }
    // Queued first, so the mark shows at once and is not lost when offline.
    try {
        g_store.queue_love(loves);
    } catch (const std::exception& e) {
        popup_message::g_complain("ListenBrainz feedback could not be queued. Local marks were saved.", e);
    }
    metadb_io::get()->dispatch_refresh(tracks);
    const std::string token = cfg::listenbrainz_token.get().c_str();
    if (token.empty()) {
        FB2K_console_formatter() << log_prefix << "ListenBrainz: enter your user token to send Love / Hate / Unlove";
        return;
    }
    the_worker().add([generation, user, token](abort_callback& abort) { send_loves(generation, user, token, abort); });
}

bool download_listenbrainz_loved(std::vector<upc::lastfm_row>& out) {
    const char* title = "Import loved tracks from ListenBrainz";
    const auto user = lb_account.user;
    const auto generation = lb_account.generation.load();
    if (user.empty()) {
        popup_message::g_show("Enter your ListenBrainz user name first: Preferences > Tools > Ultimate Playcount > "
                              "ListenBrainz.",
                              title);
        return false;
    }
    auto result = std::make_shared<fetched>();
    auto task = threaded_process_callback_lambda::create([=](threaded_process_status&, abort_callback& abort) {
        try {
            result->error = fetch_feedback(user, 1, result->rows, abort);
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            result->error = e.what();
        }
    });
    if (!threaded_process::g_run_modal(task, threaded_process::flag_show_abort, core_api::get_main_window(), title))
        return false;
    if (!result->error.empty()) {
        popup_message::g_show(PFC_string_formatter() << "ListenBrainz: " << result->error.c_str()
                                                     << "\n\nNothing was changed.",
                              title);
        return false;
    }
    if (generation != lb_account.generation) return false;
    out = std::move(result->rows);
    return true;
}

void run_listenbrainz_sync(bool everything) {
    const char* title = everything ? "Download all ListenBrainz history" : "Sync ListenBrainz history";
    if (!g_store.is_open()) {
        popup_message::g_show("The Ultimate Playcount database is not available.", title);
        return;
    }
    const auto user = lb_account.user;
    const auto generation = lb_account.generation.load();
    if (user.empty()) {
        popup_message::g_show("Enter your ListenBrainz user name first: Preferences > Tools > Ultimate Playcount > "
                              "ListenBrainz.",
                              title);
        return;
    }
    if (g_syncing.exchange(true)) {
        popup_message::g_show("A ListenBrainz sync is already running. Try again when it finishes.", title);
        return;
    }
    struct release_sync { ~release_sync() { g_syncing = false; } } release;
    // Overlapping the last stored second is harmless: a listen already stored is skipped.
    const int64_t since = everything ? 0 : g_store.listens_latest();

    auto result = std::make_shared<fetched>();
    auto task = threaded_process_callback_lambda::create([=](threaded_process_status& status, abort_callback& abort) {
        try {
            result->error = fetch_listens(user, since, result->rows, abort, [&] {
                status.set_item(PFC_string_formatter() << result->rows.size() << " listens so far");
            });
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            result->error = e.what();
        }
    });
    const unsigned flags = threaded_process::flag_show_abort | threaded_process::flag_show_item;
    if (!threaded_process::g_run_modal(task, flags, core_api::get_main_window(), title)) return; // aborted
    if (!result->error.empty()) {
        popup_message::g_show(PFC_string_formatter() << "ListenBrainz: " << result->error.c_str()
                                                     << "\n\nNothing was changed.",
                              title);
        return;
    }

    // Pages overlap by a second: drop the listens that came twice, so the counts below are right.
    auto& rows = result->rows;
    const auto order = [](const upc::lastfm_row& a, const upc::lastfm_row& b) {
        return std::tie(a.at, a.artist, a.track) < std::tie(b.at, b.artist, b.track);
    };
    std::sort(rows.begin(), rows.end(), order);
    rows.erase(std::unique(rows.begin(), rows.end(),
                           [&](const auto& a, const auto& b) { return !order(a, b) && !order(b, a); }),
               rows.end());
    if (generation != lb_account.generation) return;
    upc::store::listen_plan plan;
    try { plan = g_store.preview_listens(rows, everything); }
    catch (const std::exception& e) {
        popup_message::g_complain("Could not compare ListenBrainz history", e);
        return;
    }
    const size_t fresh = plan.fresh;
    const size_t here = g_store.listens_total();
    size_t gone = plan.gone;
    const bool too_many = gone && !plan.remove;
    pfc::string_formatter msg;
    msg << "ListenBrainz sent " << result->rows.size() << " listens" << (since ? " since your last sync" : "")
        << ".\n\nNew: " << fresh << "\nAlready here: " << result->rows.size() - fresh;
    if (plan.corrected) msg << "\nUpdated release or recording ID: " << plan.corrected;
    if (everything) msg << "\nHere but no longer on ListenBrainz: " << gone;
    if (too_many) {
        msg << "\n\nThat is more than a quarter of the " << here << " listens here, so none are removed: the download "
               "may have stopped short.";
        gone = 0;
    }
    if (!fresh && !gone && !plan.corrected) {
        popup_message::g_show(msg << "\n\nNothing to change.", title);
        return;
    }
    msg << "\n\nListenBrainz has no per-track number to ask for, so the listens are kept as they come and counted per "
           "track here: a listen belongs to a track when its MusicBrainz recording id (MUSICBRAINZ_TRACKID) is the "
           "same or its artist and title are exactly the same (case and extra spaces ignored). They are kept apart "
           "from the plays counted here; the listenbrainz_ fields show them. A backup of your Ultimate Playcount "
           "database is made first. ";
    if (fresh && gone) msg << "Add the new ones and remove the ones ListenBrainz no longer has?";
    else if (gone) msg << "Remove the listens ListenBrainz no longer has?";
    else msg << "Apply these changes now?";
    if (uMessageBox(core_api::get_main_window(), msg, title, MB_YESNO | MB_ICONQUESTION) != IDYES) return;

    pfc::string8 backup;
    std::vector<upc::lastfm_row> added;
    size_t removed = 0;
    try {
        if (generation != lb_account.generation) return;
        backup = make_backup("listenbrainz");
        g_store.apply_listens(result->rows, plan, &added);
        removed = gone;
    } catch (const std::exception& e) {
        if (backup.is_empty())
            popup_message::g_complain("Ultimate Playcount: could not save the ListenBrainz listens, nothing was changed", e);
        else
            popup_message::g_complain(PFC_string_formatter() << "Ultimate Playcount: could not save the ListenBrainz "
                                                                "listens. The backup made before: " << backup, e);
        return;
    }
    if (removed || plan.corrected) metadb_io::get()->dispatch_refresh(known_tracks());
    refresh_listened(added);
    popup_message::g_show(PFC_string_formatter() << "Added " << added.size() << " listens, corrected " << plan.corrected << ", removed " << removed
                                                 << ".\n\nBackup: " << backup,
                          title);
}

} // namespace upc_fb
