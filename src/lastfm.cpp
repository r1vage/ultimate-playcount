#include "stdafx.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <stdexcept>
#include <unordered_map>
#include <mutex>
#include <set>
#include <thread>

#include "config.h"
#include "core.h"
#include "lastfm_core.h"
#include "version.h"

namespace cfg = upc_cfg;

namespace upc_fb {

namespace {

using clock_type = std::chrono::steady_clock;

std::string download(const std::string& url, abort_callback& abort, const std::string& token = {},
                     const std::string* post_body = nullptr, const char* content_type = "application/json") {
    auto request = http_client::get()->create_request(post_body ? "POST" : "GET");
    request->add_header("User-Agent", "foo_ultimate_playcount/" UPC_VERSION_STRING);
    if (!token.empty()) request->add_header("Authorization", ("Token " + token).c_str());
    if (post_body) {
        http_request_post_v2::ptr post;
        if (!(post &= request)) throw std::runtime_error("HTTP POST is unavailable");
        post->set_post_data(post_body->data(), post_body->size(), content_type);
    }
    // run_ex, not run: both services explain their errors in the body of a 4xx reply.
    file::ptr reply = request->run_ex(url.c_str(), abort);
    std::string body;
    char buf[16384];
    for (;;) {
        const size_t n = reply->read(buf, sizeof buf, abort);
        if (!n) break;
        if (body.size() + n > 32 * 1024 * 1024) throw std::runtime_error("Service reply too large");
        body.append(buf, n);
    }
    return body;
}

// Runs `fetch` (one request, returns Last.fm's error number, 0 = fine) again a few times when Last.fm is busy
// or the connection drops. Anything else it gives up on. Returns the last error text, empty = fine.
template <typename F> std::string with_retries(abort_callback& abort, int& error_code, F fetch) {
    std::string error;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt) abort.sleep(2.0 * attempt);
        error_code = 0;
        try {
            error = fetch(error_code);
            if (error.empty() || !upc::is_temporary_error(error_code)) return error;
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            error = std::string("could not reach Last.fm: ") + e.what();
        }
    }
    return error;
}

// One signed POST (sign-in, Love / Unlove). `path`: see upc::parse_call. Throws when Last.fm can't be reached.
upc::call_reply signed_call(upc::lastfm_params params, const std::string& secret, const std::string& path,
                            abort_callback& abort) {
    const auto md5 = hasher_md5::get()->process_single_string(upc::signature_base(params, secret).c_str());
    params.emplace_back("api_sig", pfc::format_hexdump_lowercase(md5.m_data, sizeof md5.m_data, "").c_str());
    params.emplace_back("format", "json"); // not signed
    const std::string body = upc::form_body(params);
    return upc::parse_call(
        download("https://ws.audioscrobbler.com/2.0/", abort, {}, &body, "application/x-www-form-urlencoded"), path);
}

// A track Last.fm is asked about, in the background, one request at a time.
struct job {
    std::string key, artist, title;
    std::string album; // set when its turn comes, if only this album's scrobbles count (lastfm_compare_album)
    metadb_handle_ptr track;
    clock_type::time_point not_before;
    uint64_t generation = 0, serial = 0;
    int action = 0; // 0 lookup, 1 Love, -1 Unlove
    std::string secret, session;
    const char* why = ""; // for the log: what asked for it
};

std::atomic<bool> key_refused{false};
uint64_t serial = 0;
std::unordered_map<std::string, uint64_t> forgotten;

std::string album_of(const metadb_handle_ptr& track) {
    if (!cfg::lastfm_compare_album.get()) return {};
    static const auto album = compile("[%album%]");
    pfc::string8 s;
    track->format_title(nullptr, s, album, nullptr);
    return s.c_str();
}

bool matches(const job& j) {
    std::string key, artist, title;
    return key_of(j.track, key) && key == j.key && names_of(j.track, artist, title) &&
           artist == j.artist && title == j.title && album_of(j.track) == j.album;
}

// Caller holds lf_account.gate. Forget invalidates both waiting and already downloaded replies.
bool current(const job& j) {
    auto it = forgotten.find(j.key);
    return lf_account.generation == j.generation && (it == forgotten.end() || it->second < j.serial);
}

class updater {
public:
    ~updater() { stop(); }

    // Main thread. `front`: before the tracks already waiting.
    void add(job j, bool front, const std::string& user, const std::string& api_key) {
        std::lock_guard lock(m_mutex);
        if (m_stop || key_refused) return;
        j.generation = lf_account.generation.load();
        j.serial = ++serial;
        m_user = user;
        m_api_key = api_key;
        m_summary_every = static_cast<size_t>((std::max)(1, static_cast<int>(cfg::lastfm_summary_every.get())));
        if (j.action) {
            m_actions.push_back(std::move(j));
        } else {
            if (!m_queued.insert(j.key).second) { // already waiting
                if (!front) return;
                auto it = std::find_if(m_queue.begin(), m_queue.end(), [&](const job& q) { return q.key == j.key; });
                if (it != m_queue.end()) m_queue.erase(it);
            }
            if (front) m_queue.push_front(std::move(j));
            else m_queue.push_back(std::move(j));
        }
        if (!m_thread.joinable()) m_thread = std::thread([this] { run(); });
        m_cv.notify_all();
    }

    size_t clear(bool actions = false) {
        std::lock_guard lock(m_mutex);
        const size_t n = m_queue.size();
        if (actions) m_actions.clear();
        m_queue.clear();
        m_queued.clear();
        return n;
    }

    size_t pending() {
        std::lock_guard lock(m_mutex);
        return m_queue.size() + m_actions.size();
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
        try {
            for (;;) {
                job j;
                std::string user, key;
                {
                    std::unique_lock lock(m_mutex);
                    m_cv.wait(lock, [&] { return m_stop || !m_actions.empty() || !m_queue.empty(); });
                    if (m_stop) return;
                    if (!m_actions.empty()) {
                        j = std::move(m_actions.front());
                        m_actions.pop_front();
                    } else if (m_queue.front().not_before > clock_type::now()) {
                        // a track just ended: give the scrobbler a moment to reach Last.fm. A track that starts
                        // meanwhile goes in front of it and is looked up right away.
                        const auto until = m_queue.front().not_before;
                        m_cv.wait_until(lock, until, [&] {
                            return m_stop || !m_actions.empty() || m_queue.empty() || m_queue.front().not_before <= clock_type::now();
                        });
                        if (m_stop) return;
                        continue;
                    } else {
                        j = std::move(m_queue.front());
                        m_queue.pop_front();
                        m_queued.erase(j.key);
                    }
                    user = m_user;
                    key = m_api_key;
                }
                {
                    std::lock_guard lock(lf_account.gate);
                    if (!current(j) || key_refused) continue;
                }
                process(j, user, key);
                if (m_checked + m_failed >= m_summary_every) report(false);
                else if ((m_failed || m_reported_any) && !pending()) report(true); // the end of a long run
                note_done(j.track);
                m_abort.sleep(0.25); // Last.fm asks for no more than a few requests a second
            }
        } catch (const exception_aborted&) {
        }
    }

    bool denied(const job& j, int code) {
        if (code != 10 && code != 26 && code != 33) return false; // invalid key, suspended key, no Pro
        std::lock_guard lock(lf_account.gate);
        if (!current(j)) return true;
        clear(true);
        if (!key_refused.exchange(true))
            FB2K_console_formatter() << log_prefix << "Last.fm error " << code << ". Lookups and Love paused. Check the API key"
                                     << (code == 33 ? " owner's Pro subscription" : "")
                                     << ", then request Update from Last.fm to retry.";
        return true;
    }

    void process(job& j, const std::string& user, const std::string& api_key) {
        try {
            j.album = album_of(j.track); // now, not when it was queued: the setting may have changed since
            if (!matches(j)) return;
            if (j.action) {
                int code = 0;
                const auto error = with_retries(m_abort, code, [&](int& result) {
                    const auto reply = signed_call({{"api_key", api_key}, {"artist", j.artist},
                        {"method", j.action > 0 ? "track.love" : "track.unlove"}, {"sk", j.session}, {"track", j.title}},
                        j.secret, "", m_abort);
                    result = reply.error_code;
                    return reply.error;
                });
                if (denied(j, code)) return;
                if (!error.empty()) {
                    FB2K_console_formatter() << log_prefix << "Last.fm feedback failed: " << error.c_str();
                    if (upc::is_fatal_error(code)) {
                        std::lock_guard lock(lf_account.gate);
                        if (current(j)) clear(true);
                    }
                    return;
                }
                if (!matches(j)) return;
                {
                    std::lock_guard lock(lf_account.gate);
                    if (!current(j) || g_store.set_lastfm_loved(j.key, j.action > 0)) return;
                }
                m_abort.sleep(0.25);
            }
            upc::track_info info;
            int code = 0;
            // The exact title first: autocorrect can map it onto another track (say "You Should've" onto
            // "You Should Have"), whose count and loved mark would then be stored for this one.
            bool autocorrect = false;
            std::string error;
            for (;; autocorrect = true) {
                error = with_retries(m_abort, code, [&](int& error_code) {
                    info = upc::parse_track_info(
                        download(upc::track_info_url(user, api_key, j.artist, j.title, autocorrect), m_abort));
                    error_code = info.error_code;
                    return info.error;
                });
                if (!error.empty() || info.found || autocorrect) break;
                m_abort.sleep(0.25);
            }
            if (!error.empty()) {
                if (denied(j, code)) return;
                if (upc::is_fatal_error(code)) {
                    std::lock_guard lock(lf_account.gate);
                    if (!current(j)) return;
                    clear();
                    FB2K_console_formatter() << log_prefix << "Last.fm refused the request (" << error.c_str()
                                             << "). Check the user name and API key; the waiting tracks were dropped.";
                } else {
                    ++m_failed;
                    m_last_error = error;
                }
                return;
            }
            upc::lastfm_track t;
            t.playcount = info.playcount;
            t.loved = info.loved;
            t.fetched_at = unix_now();
            const bool by_album = !j.album.empty();
            const auto album = upc::match_key(j.album, "");
            std::set<int64_t> all_dates;
            int pages = 0, total = 0;
            std::string dates_error;
            for (int page = 1; info.playcount > 0; ++page) {
                if (lf_account.generation != j.generation) return;
                m_abort.sleep(0.25);
                upc::track_page p;
                const std::string e = with_retries(m_abort, code, [&](int& error_code) {
                    p = upc::parse_track_scrobbles(
                        download(upc::track_scrobbles_url(user, api_key, j.artist, j.title, page, autocorrect), m_abort));
                    error_code = p.error_code;
                    return p.error;
                });
                if (denied(j, code)) return;
                if (!e.empty()) {
                    dates_error = e;
                    break;
                }
                if (page == 1) { pages = p.pages; total = p.total; }
                if (p.pages != pages || p.total != total || p.items.empty() || pages > 25) {
                    dates_error = "Incomplete Last.fm date list";
                    break;
                }
                for (const auto& r : p.items)
                    if (all_dates.insert(r.at).second && (!by_album || upc::match_key(r.album, "") == album))
                        t.times.push_back(r.at);
                if (page >= pages) break;
            }
            if (!dates_error.empty()) {
                if (by_album) throw std::runtime_error(dates_error + ". Saved album data kept.");
                ++m_failed;
                m_last_error = dates_error + ". Retained previous dates.";
                t.fetched_at -= 23 * 3600; // retry after an hour in the daily background sweep
            }
            if (by_album) t.playcount = static_cast<uint32_t>(t.times.size());
            if (!matches(j)) return;
            upc::record r;
            r.added = unix_now();
            set_label(r, j.track);
            std::optional<upc::lastfm_track> before;
            {
                std::lock_guard lock(lf_account.gate);
                if (!current(j)) return;
                g_store.add_if_missing(j.key, r);
                before = g_store.get_lastfm_summary(j.key);
                if (!dates_error.empty()) {
                    t.times.clear();
                    if (auto old = g_store.get_lastfm_track(j.key)) {
                        if (old->times.size() > t.playcount) return;
                        t.times = std::move(old->times);
                    }
                }
                g_store.put_lastfm_track(j.key, t);
            }
            const uint32_t was = before ? before->playcount : 0;
            const bool was_loved = before && before->loved;
            ++m_checked;
            if (t.playcount != was || t.loved != was_loved) {
                ++m_updated;
                if (t.playcount > was) m_new_plays += t.playcount - was;
                if (t.loved && !was_loved) ++m_new_loved;
                if (!t.loved && was_loved) ++m_unloved;
            }
            // the slow background refresh only shows in the summary lines, not one line per track
            if ((cfg::debug.get() || cfg::log_brief.get()) && strcmp(j.why, "background") != 0)
                FB2K_console_formatter() << log_prefix << "Last.fm (" << j.why << "): " << j.artist.c_str() << " - "
                                         << j.title.c_str() << ": " << t.playcount << " plays"
                                         << (t.loved ? ", loved" : "") << ", " << t.times.size() << " dates"
                                         << (info.found ? "" : " (Last.fm doesn't know this track)");
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            ++m_failed;
            m_last_error = e.what();
        }
    }

    // One line for a batch of lookups: "checked 50 tracks, updated 7 tracks with 23 new plays, ...".
    void report(bool final) {
        if (m_checked || m_failed) {
            const size_t waiting = pending();
            console::formatter line; // prints when it goes out of scope
            line << log_prefix << "Last.fm: checked " << m_checked << (m_checked == 1 ? " track" : " tracks")
                 << ", updated " << m_updated << (m_updated == 1 ? " track" : " tracks");
            if (m_updated) line << " with " << m_new_plays << " new plays";
            if (m_new_loved) line << ", " << m_new_loved << " newly loved";
            if (m_unloved) line << ", " << m_unloved << " no longer loved";
            if (m_failed) line << ", " << m_failed << " failed (" << m_last_error.c_str() << ")";
            if (waiting) line << "; " << waiting << " waiting";
        }
        m_checked = m_updated = m_failed = m_new_loved = m_unloved = 0;
        m_new_plays = 0;
        m_last_error.clear();
        m_reported_any = !final;
    }

    // Shows new numbers: refreshes in batches, so a long run doesn't redraw for every track.
    void note_done(const metadb_handle_ptr& track) {
        m_dirty.push_back(track);
        const auto now = clock_type::now();
        if (now - m_last_flush < std::chrono::seconds(2) && pending()) return;
        m_last_flush = now;
        auto list = std::move(m_dirty);
        m_dirty.clear();
        fb2k::inMainThread([list] {
            metadb_handle_list items;
            for (const auto& t : list) items.add_item(t);
            metadb_io::get()->dispatch_refresh(items);
        });
    }

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<job> m_queue, m_actions;
    std::set<std::string> m_queued;
    std::string m_user, m_api_key;
    bool m_stop = false;
    abort_callback_impl m_abort;
    std::thread m_thread;
    // worker thread only
    size_t m_checked = 0, m_updated = 0, m_failed = 0, m_new_loved = 0, m_unloved = 0; // since the last summary line
    uint64_t m_new_plays = 0;
    std::string m_last_error;
    bool m_reported_any = false; // a summary line was printed: the end of the run gets one too
    std::atomic<size_t> m_summary_every{50};
    std::vector<metadb_handle_ptr> m_dirty;
    clock_type::time_point m_last_flush{};
};

// Built on first use, not at DLL load: abort_callback_impl asks foobar2000 for a service in its constructor, which
// fails while the DLL is still loading ("DLL initialization routine failed").
updater& the_updater() {
    static updater u;
    return u;
}

bool credentials(std::string& user, std::string& key) {
    user = cfg::lastfm_user.get().c_str();
    key = cfg::lastfm_key.get().c_str();
    return !user.empty() && user == lf_account.user && !key.empty();
}

constexpr int refresh_days = 30;

// Adds the track unless it is outside the library and ignored, or has no usable names. Main thread.
bool queue_track(const metadb_handle_ptr& track, bool front, std::chrono::seconds delay, const std::string& user,
                 const std::string& api_key, const char* why) {
    job j;
    j.why = why;
    if (is_ignored(track) || !key_of(track, j.key) || !names_of(track, j.artist, j.title)) return false;
    j.track = track;
    j.not_before = clock_type::now() + delay;
    the_updater().add(std::move(j), front, user, api_key);
    return true;
}

} // namespace

std::string http_get(const std::string& url, abort_callback& abort, const std::string& token) {
    return download(url, abort, token);
}
std::string http_post_json(const std::string& url, const std::string& json, const std::string& token,
                           abort_callback& abort) {
    return download(url, abort, token, &json);
}

void lastfm_update(metadb_handle_list_cref tracks) {
    std::string user, key;
    if (!credentials(user, key)) {
        popup_message::g_show("Enter your Last.fm user name and API key first: Preferences > Tools > Ultimate "
                              "Playcount > Last.fm.",
                              "Update from Last.fm");
        return;
    }
    key_refused = false;
    // Reverse, so the first selected track is looked up first.
    for (size_t i = tracks.get_count(); i-- > 0;) queue_track(tracks[i], true, std::chrono::seconds(0), user, key, "on request");
}

void lastfm_forget(metadb_handle_list_cref tracks) {
    if (!g_store.is_open()) return;
    std::set<std::string> keys;
    for (const auto& track : tracks) {
        std::string key;
        if (key_of(track, key)) keys.insert(key);
    }
    try {
        std::lock_guard lock(lf_account.gate);
        for (const auto& key : keys) forgotten[key] = ++serial;
        g_store.forget_lastfm({keys.begin(), keys.end()});
    } catch (const std::exception& e) {
        popup_message::g_complain("Ultimate Playcount: could not forget the Last.fm numbers", e);
        return;
    }
    metadb_io::get()->dispatch_refresh(tracks);
}

void lastfm_love(metadb_handle_list_cref tracks, bool love) {
    const std::string key = cfg::lastfm_key.get().c_str(), secret = cfg::lastfm_secret.get().c_str(),
                      session = cfg::lastfm_session.get().c_str();
    if (key.empty() || secret.empty() || session.empty() || lf_account.user.empty() ||
        lf_account.user != cfg::lastfm_session_user.get().c_str()) return;
    if (key_refused) {
        FB2K_console_formatter() << log_prefix << "Last.fm feedback skipped. Check API access and run Update from Last.fm.";
        return;
    }
    for (const auto& track : tracks) {
        job j;
        if (!names_of(track, j.artist, j.title) || !key_of(track, j.key)) continue;
        j.track = track;
        j.action = love ? 1 : -1;
        j.secret = secret;
        j.session = session;
        j.why = "feedback";
        the_updater().add(std::move(j), false, lf_account.user, key);
    }
}

bool lastfm_sign_in(HWND parent, const std::string& user, const std::string& key, const std::string& secret) {
    const char* title = "Sign in to Last.fm";
    if (user.empty() || user != lf_account.user) {
        popup_message::g_show("Apply your Last.fm username first, then sign in.", title);
        return false;
    }
    if (key.empty() || secret.empty()) {
        popup_message::g_show("Enter your API key and its shared secret first (both are on last.fm/api/accounts).",
                              title);
        return false;
    }
    auto result = std::make_shared<upc::call_reply>();
    auto task = threaded_process_callback_lambda::create([=](threaded_process_status& status, abort_callback& abort) {
        try {
            const auto token = signed_call({{"api_key", key}, {"method", "auth.getToken"}}, secret, "$.token", abort);
            if (!token.error.empty()) {
                *result = token;
                return;
            }
            const std::string url = upc::auth_url(key, token.value);
            fb2k::inMainThread([url] {
                ShellExecuteW(nullptr, L"open", pfc::stringcvt::string_wide_from_utf8(url.c_str()), nullptr, nullptr,
                              SW_SHOWNORMAL);
            });
            status.set_item("Click \"Yes, allow access\" on the Last.fm page that opened in your browser.");
            for (int i = 0; i < 100; ++i) { // 5 minutes
                abort.sleep(3);
                *result = signed_call({{"api_key", key}, {"method", "auth.getSession"}, {"token", token.value}},
                                      secret, "$.session.key", abort);
                if (result->error_code != 14) return; // 14: not allowed yet
            }
            result->error = "Access was not allowed within 5 minutes.";
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            result->error = std::string("could not reach Last.fm: ") + e.what();
        }
    });
    if (!threaded_process::g_run_modal(task, threaded_process::flag_show_abort | threaded_process::flag_show_item,
                                       parent, title))
        return false;
    if (!result->error.empty()) {
        popup_message::g_show(PFC_string_formatter() << "Last.fm: " << result->error.c_str(), title);
        return false;
    }
    if (result->user.empty() || _stricmp(result->user.c_str(), user.c_str()) || lf_account.user != user) {
        popup_message::g_show("The signed-in Last.fm account differs from the configured username.", title);
        return false;
    }
    // Selecting drops the lookups and Loves still waiting: only for another key.
    if (key != cfg::lastfm_key.get().c_str() && !lf_account.select(user)) return false;
    cfg::lastfm_session_user = user.c_str();
    cfg::lastfm_key = key.c_str();
    cfg::lastfm_secret = secret.c_str();
    cfg::lastfm_session = result->value.c_str();
    return true;
}

void lastfm_track_started(const metadb_handle_ptr& track) {
    std::string user, key;
    if (key_refused || !cfg::lastfm_update.get() || !g_store.is_open() || !credentials(user, key)) return;
    queue_track(track, true, std::chrono::seconds(0), user, key, "track started");
}

void lastfm_track_ended(const metadb_handle_ptr& track) {
    std::string user, key;
    if (key_refused || !cfg::lastfm_on_end.get() || !g_store.is_open() || !credentials(user, key)) return;
    queue_track(track, true, std::chrono::seconds(30), user, key, "track ended"); // the scrobble needs a moment to arrive
}

void lastfm_update_all() {
    const char* title = "Update Last.fm numbers";
    std::string user, key;
    if (!g_store.is_open() || !credentials(user, key)) {
        popup_message::g_show("Enter your Last.fm user name and API key first: Preferences > Tools > Ultimate "
                              "Playcount > Last.fm.",
                              title);
        return;
    }
    const int64_t stale = unix_now() - int64_t{refresh_days} * 86400;
    metadb_handle_list todo;
    std::set<std::string> seen;
    for (const auto& track : known_tracks()) {
        std::string track_key;
        if (is_ignored(track) || !key_of(track, track_key) || !seen.insert(track_key).second) continue;
        const auto have = g_store.get_lastfm_summary(track_key);
        if (!have || have->fetched_at < stale) todo.add_item(track);
    }
    if (!todo.get_count()) {
        popup_message::g_show(PFC_string_formatter() << "Every track has Last.fm numbers from the last "
                                                     << refresh_days << " days.",
                              title);
        return;
    }
    // A request every quarter second; a track with plays needs a second one for the dates.
    const size_t minutes = todo.get_count() * 3 / 4 / 60 + 1;
    if (uMessageBox(core_api::get_main_window(),
                    PFC_string_formatter() << todo.get_count() << " tracks have no Last.fm numbers yet (or only old "
                                           << "ones). Last.fm will be asked about each of them in the background, "
                                           << "which takes up to about " << minutes << " minutes. You can keep "
                                           << "using foobar2000; a summary is printed to the console after every "
                                           << cfg::lastfm_summary_every.get() << " tracks. Stop any time with Library > Ultimate Playcount > Stop "
                                           << "Last.fm updates.\n\nStart?",
                    title, MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    key_refused = false;
    for (const auto& track : todo) queue_track(track, false, std::chrono::seconds(0), user, key, "update all");
}

namespace {

// Slow background refresh, for scrobbles that reach Last.fm after the track's lookups and for tracks not played
// lately: whenever nothing else waits, one track every few seconds, the longest-unasked first. Main thread only.
constexpr double background_every = 10;          // seconds per track: a 25,000-track library takes about 3 days
constexpr int64_t background_min_age = 86400;    // tracks asked within the last day are left for the next round
metadb_handle_list g_round;                      // this round's tracks, oldest numbers first
size_t g_round_next = 0;
int64_t g_next_round_at = 0;                     // unix time; a round with nothing to do waits a while
fb2k::objRef g_background_timer;

bool is_stale(const metadb_handle_ptr& track, int64_t now) {
    std::string key;
    if (is_ignored(track) || !key_of(track, key)) return false;
    const auto have = g_store.get_lastfm_summary(key);
    return !have || have->fetched_at < now - background_min_age;
}

// The tracks to go through, the ones without numbers first, then the oldest numbers.
metadb_handle_list make_round() {
    const auto now = unix_now();
    std::vector<std::pair<int64_t, metadb_handle_ptr>> stale;
    std::set<std::string> seen;
    // This runs on the main thread: the keys of a whole library are worked out in parallel.
    const auto tracks = known_tracks();
    std::vector<std::string> keys(tracks.get_count());
    std::vector<char> has_key(tracks.get_count(), 0);
    metadb_v2::get()->queryMultiParallel_(
        tracks, [&](size_t i, const metadb_v2::rec_t& rec) { has_key[i] = key_of(tracks[i], rec, keys[i]); });
    for (size_t i = 0; i < tracks.get_count(); ++i) {
        const auto& track = tracks[i];
        const std::string& key = keys[i];
        if (!has_key[i] || is_ignored(track) || !seen.insert(key).second) continue;
        const auto have = g_store.get_lastfm_summary(key);
        const int64_t fetched = have ? have->fetched_at : -1;
        if (fetched < now - background_min_age) stale.emplace_back(fetched, track);
    }
    std::stable_sort(stale.begin(), stale.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    metadb_handle_list out;
    for (const auto& [fetched, track] : stale) out.add_item(track);
    return out;
}

void background_tick() {
    std::string user, key;
    if (key_refused || !cfg::lastfm_background.get() || !g_store.is_open() || !credentials(user, key) || the_updater().pending())
        return;
    if (!library_manager_v4::get()->is_initialized()) return;
    const auto now = unix_now();
    while (g_round_next < g_round.get_count()) {
        const auto& track = g_round[g_round_next++];
        if (is_stale(track, now)) { // played since the round began: already fresh
            queue_track(track, false, std::chrono::seconds(0), user, key, "background");
            return;
        }
    }
    if (now < g_next_round_at) return;
    g_round = make_round();
    g_round_next = 0;
    if (!g_round.get_count()) g_next_round_at = now + 3600;
}

class background_init : public initquit {
public:
    void on_init() override { g_background_timer = fb2k::registerTimer(background_every, background_tick); }
    void on_quit() override {}
};
FB2K_SERVICE_FACTORY(background_init);

} // namespace

void reset_lastfm_jobs() {
    std::lock_guard lock(lf_account.gate);
    forgotten.clear();
    the_updater().clear(true);
    key_refused = false;
    g_round.remove_all();
    g_round_next = 0;
    g_next_round_at = 0;
}

void stop_lastfm() {
    g_background_timer.release();
    g_round.remove_all();
    the_updater().stop();
}

void lastfm_stop_updates() {
    const size_t n = the_updater().clear();
    popup_message::g_show(PFC_string_formatter() << "Dropped " << n << " waiting tracks.", "Update Last.fm numbers");
}

bool download_lastfm_loved(std::vector<upc::lastfm_row>& out) {
    const char* title = "Import loved tracks from Last.fm";
    std::string user, key;
    if (!credentials(user, key)) {
        popup_message::g_show("Enter your Last.fm user name and API key first: Preferences > Tools > Ultimate "
                              "Playcount > Last.fm.",
                              title);
        return false;
    }
    const auto generation = lf_account.generation.load();
    struct fetched {
        std::vector<upc::lastfm_row> rows;
        std::string error;
    };
    auto result = std::make_shared<fetched>();
    auto task = threaded_process_callback_lambda::create([=](threaded_process_status& status, abort_callback& abort) {
        try {
            int pages = 0, total = 0;
            for (int page = 1;; ++page) {
                abort.check();
                status.set_item(PFC_string_formatter() << "Page " << page << (pages ? " of " : "") << (pages ? pages : 0)
                                                       << ", " << result->rows.size() << " loved tracks so far");
                upc::track_page p;
                int code = 0;
                const std::string error = with_retries(abort, code, [&](int& error_code) {
                    p = upc::parse_loved_tracks(download(upc::loved_tracks_url(user, key, page), abort));
                    error_code = p.error_code;
                    return p.error;
                });
                if (!error.empty()) {
                    result->error = error;
                    return;
                }
                if (page == 1) { pages = p.pages; total = p.total; }
                if (pages != p.pages || total != p.total || (page < pages && p.items.empty())) {
                    result->error = "Loved tracks changed during download. Try again.";
                    return;
                }
                result->rows.insert(result->rows.end(), p.items.begin(), p.items.end());
                status.set_progress(static_cast<t_size>(page), static_cast<t_size>(pages));
                if (page >= pages) {
                    if (total && result->rows.size() != size_t(total)) result->error = "Incomplete loved track list";
                    return;
                }
                abort.sleep(0.25);
            }
        } catch (const exception_aborted&) {
            throw;
        } catch (const std::exception& e) {
            result->error = e.what();
        }
    });
    const unsigned flags = threaded_process::flag_show_abort | threaded_process::flag_show_progress |
                           threaded_process::flag_show_item;
    if (!threaded_process::g_run_modal(task, flags, core_api::get_main_window(), title)) return false; // aborted
    if (!result->error.empty()) {
        popup_message::g_show(PFC_string_formatter() << "Last.fm: " << result->error.c_str() << "\n\nNothing was changed.",
                              title);
        return false;
    }
    if (generation != lf_account.generation) return false;
    out = std::move(result->rows);
    return true;
}

} // namespace upc_fb
