// Unit tests for the foobar2000-independent core. Exit code 0 = all passed.
#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>

#include "../src/import_core.h"
#include "../src/lastfm_core.h"
#include "../src/listenbrainz_core.h"
#include "../src/maintenance.h"
#include "../src/play_counter.h"
#include "../third_party/sqlite/sqlite3.h"
#include "../src/store.h"
#include "../src/time_format.h"

static int g_failed = 0;
#define CHECK(cond)                                                                                                \
    do {                                                                                                           \
        if (!(cond)) {                                                                                             \
            std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                                          \
            ++g_failed;                                                                                            \
        }                                                                                                          \
    } while (0)

using upc::play_counter;

// A steady clock for the tests: each tick is one real second later unless said otherwise.
static double g_clock = 1000;
static bool tick(play_counter& c, double position, double seconds_passed = 1) {
    return c.on_time(position, g_clock += seconds_passed);
}

// Plays from `from` to `to` (exclusive of from) with 1 s ticks; returns how many times a play was logged.
static int play(play_counter& c, int from, int to) {
    int logs = 0;
    for (int t = from + 1; t <= to; ++t) logs += tick(c, t);
    return logs;
}

static void test_threshold() {
    using upc::count_mode;
    CHECK(upc::threshold_for(count_mode::percent, 50, 240) == 120);
    CHECK(upc::threshold_for(count_mode::percent, 100, 240) == 240);
    CHECK(upc::threshold_for(count_mode::percent, 250, 240) == 240); // clamped to 100 %
    CHECK(upc::threshold_for(count_mode::percent, 0, 200) == 2);     // clamped to 1 %
    CHECK(upc::threshold_for(count_mode::seconds, 60, 240) == 60);
    CHECK(upc::threshold_for(count_mode::seconds, 240, 180) == 180); // short track: whole track
    CHECK(upc::threshold_for(count_mode::seconds, 0, 240) == 60);
    CHECK(std::isinf(upc::threshold_for(count_mode::track_end, 0, 240)));
    for (auto m : {count_mode::percent, count_mode::seconds, count_mode::track_end})
        CHECK(upc::threshold_for(m, 50, 0) == 60); // unknown length (stream)
}

static void test_track_end_mode() {
    const double length = 179.6;
    play_counter c;
    c.start(upc::threshold_for(upc::count_mode::track_end, 0, length), length);
    CHECK(play(c, 0, 179) == 0); // listening time alone never counts
    CHECK(c.finish());           // reaching the end does
    CHECK(!c.finish());          // once

    c.start(upc::threshold_for(upc::count_mode::track_end, 0, length), length);
    play(c, 0, 90);
    CHECK(!c.finish()); // skipped away mid-track
}

static void test_basic_logging() {
    play_counter c;
    c.start(120, 240);
    CHECK(play(c, 0, 119) == 0);
    CHECK(tick(c, 120)); // >= threshold, exactly once
    CHECK(play(c, 120, 240) == 0);
    CHECK(c.logged());
}

static void test_refresh_does_not_reset() {
    // The bug being fixed: info refreshes mid-song. The counter has no refresh input at all, and the
    // integration never calls start() on refresh; what matters is that time keeps accumulating.
    play_counter c;
    c.start(100, 200);
    CHECK(play(c, 0, 50) == 0);
    // (refresh happens here: nothing is called)
    CHECK(play(c, 50, 100) == 1);
}

// A skip: left before the end, not counted as played, after at least a second.
static void test_skips() {
    upc::play_counter c;
    c.start(100, 200, 0, 0); // counts after 100 s of a 200 s track
    for (int t = 1; t <= 10; ++t) CHECK(!c.on_time(t, t));
    CHECK(!c.finish() && c.skipped()); // 10 s heard, left at 10 s
    c.stop();
    CHECK(!c.skipped()); // not active any more

    c.start(100, 200, 0, 0);
    c.on_time(0.5, 0.5);
    CHECK(!c.finish() && !c.skipped()); // under a second: tapping through a list
    c.stop();

    c.start(100, 200, 0, 0);
    for (int t = 1; t <= 100; ++t) c.on_time(t, t);
    CHECK(c.logged() && !c.finish() && !c.skipped()); // already counted as played
    c.stop();

    c.start(100, 200, 0, 0);
    c.on_seek(190);
    for (int t = 191; t <= 200; ++t) c.on_time(t, t - 190);
    CHECK(!c.finish() && !c.skipped()); // heard only 10 s but played to the end: no skip
    c.stop();

    c.start(60, 0, 0, 0); // a stream without a length
    for (int t = 1; t <= 5; ++t) c.on_time(t, t);
    CHECK(!c.finish() && c.skipped());
    c.stop();
}

static void test_backward_seek_adds_nothing() {
    play_counter c;
    c.start(100, 200);
    play(c, 0, 60);
    c.on_seek(10); // go back 50 s
    CHECK(c.listened() == 60);
    CHECK(play(c, 10, 49) == 0); // 60 + 39 = 99
    CHECK(tick(c, 50));        // 100: re-listening counts as listening
}

static void test_forward_seek_not_credited() {
    play_counter c;
    c.start(100, 300);
    play(c, 0, 30);
    c.on_seek(250);
    CHECK(c.listened() == 30);
    CHECK(play(c, 250, 300) == 0); // 30 + 50 = 80 < 100
    CHECK(!c.finish());
}

static void test_unreported_jump_capped_by_real_time() {
    play_counter c;
    c.start(100, 300);
    play(c, 0, 10);
    tick(c, 200); // jumps 190 s in one real second, no seek event: credit at most the real time
    CHECK(c.listened() > 10 && c.listened() <= 11.5 + 1e-9);
}

static void test_busy_foobar_still_counts() {
    // foobar2000 busy (tags being written, slow panel): time updates bunch up and jump 5 s every 5 s.
    play_counter c;
    c.start(100, 300, 0, g_clock);
    int logs = 0;
    for (int t = 5; t <= 100; t += 5) logs += tick(c, t, 5);
    CHECK(logs == 1); // all 100 s heard, so it counts
    CHECK(c.last_step() == 5);
}

static void test_backward_tick_without_seek() {
    play_counter c;
    c.start(100, 300);
    play(c, 0, 50);
    tick(c, 5); // e.g. a restart of the same position, no seek event
    CHECK(c.listened() == 50);
    CHECK(play(c, 5, 54) == 0);
    CHECK(tick(c, 55));
}

static void test_stop_and_new_track_reset() {
    play_counter c;
    c.start(100, 200);
    play(c, 0, 90);
    c.stop();
    CHECK(!tick(c, 91)); // inactive after stop
    c.start(100, 200);    // next track (or the same one again)
    CHECK(c.listened() == 0);
    CHECK(play(c, 0, 99) == 0);
    CHECK(tick(c, 100));
}

static void test_threshold_equals_length() {
    // Last tick of a 179.6 s track is at 179; finish() credits the rest.
    play_counter c;
    c.start(179.6, 179.6);
    CHECK(play(c, 0, 179) == 0);
    CHECK(c.finish());
    CHECK(!c.finish()); // still once
}

static void test_finish_far_from_end() {
    play_counter c;
    c.start(100, 200);
    play(c, 0, 90);
    CHECK(!c.finish()); // skipped away at 90 s: no credit for the rest
}

static void test_fractional_ticks() {
    play_counter c;
    c.start(1.0, 10);
    double t = 0;
    int logs = 0;
    for (int i = 0; i < 10; ++i) logs += tick(c, t += 0.1, 0.1);
    CHECK(logs == 1);
}

static void test_resume_mid_track() {
    // Playback starts at 120 s (resume): first tick at 121 adds 1 s, not 121 s.
    play_counter c;
    c.start(60, 300, 120);
    CHECK(play(c, 120, 179) == 0);
    CHECK(tick(c, 180));
}

static void test_reannounce_mid_song() {
    play_counter c;
    c.start(100, 200);
    play(c, 0, 80);
    CHECK(c.continues_at(80.4)); // re-announced mid-song: caller keeps the count
    CHECK(play(c, 80, 99) == 0);
    CHECK(tick(c, 100));
    CHECK(!c.continues_at(0.2)); // repeat-track restart from the top is a new play
    c.on_seek(150);
    CHECK(!c.continues_at(20)); // somewhere else entirely
    c.stop();
    CHECK(!c.continues_at(150)); // nothing playing
}

// The hook's sequence on a mid-song refresh, with or without a stop first.
static void test_refresh_sequence() {
    play_counter c;
    c.start(100, 200);
    play(c, 0, 80);
    CHECK(!play_counter::stop_ends_track(true)); // stop(starting another): wait for the new track
    CHECK(c.reannounced(true, 80.4));            // same file, same spot: keep the count
    CHECK(play(c, 80, 99) == 0);
    CHECK(tick(c, 100));
    CHECK(!c.reannounced(false, 80.4)); // another file is a new track
    CHECK(play_counter::stop_ends_track(false)); // user stop / end of playlist ends the track
}

static void test_time_format() {
    CHECK(upc::format_ago(12) == "12s");
    CHECK(upc::format_ago(250) == "4m 10s");
    CHECK(upc::format_ago(2 * 3600 + 7 * 60) == "2h 7m");
    CHECK(upc::format_ago(5 * 86400 + 4 * 3600) == "5d 4h");
    CHECK(upc::format_ago(23 * 86400) == "3wk 2d");
    const int64_t now = 1760000000;
    CHECK(upc::format_ago2(now - 60, now) == "Today" || upc::format_ago2(now - 60, now) == "Yesterday");
    CHECK(upc::format_ago2(now - 3 * 86400, now) == "3d");
    CHECK(upc::format_ago2(now - 10 * 86400, now) == "1w 3d");
    CHECK(upc::format_ago2(now - 400 * 86400, now) == "1y 1m 5d");
    // Saturday and Sunday evening at UTC+12 / +13, with the clocks changed in between.
    _putenv_s("TZ", "NZS-12NZD");
    _tzset();
    CHECK(upc::format_ago2(1772870400, 1772953200) == "Yesterday");
    _putenv_s("TZ", "");
    _tzset();
    CHECK(upc::format_date(0).size() == 19);
}

static void test_store() {
    const auto path = std::filesystem::temp_directory_path() / "upc_core_tests.db";
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path.string() + ext, ec);
    {
        upc::store s;
        s.open(path.string());
        CHECK(s.size() == 0);
        CHECK(!s.get("a|b"));
        upc::record r;
        r.playcount = 3;
        r.rating = 4;
        r.loved = true;
        r.first_played = 1700000000;
        r.title = "T\xC3\xA9st"; // UTF-8 survives
        r.path = "E:\\rivage\\Music\\x.flac";
        s.put_many({{"a|b", r}});
        s.put_many({{"k1", upc::record{}}, {"k2", r}});
        CHECK(s.size() == 3);
        // Rollback journal: no -wal / -shm files next to the database, even while it is open.
        CHECK(!std::filesystem::exists(path.string() + "-wal") && !std::filesystem::exists(path.string() + "-shm"));
    }
    {
        // A database left in WAL mode by an older version is switched over when opened.
        sqlite3* db = nullptr;
        sqlite3_open(path.string().c_str(), &db);
        sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        upc::store s;
        s.open(path.string());
        s.put_many({{"k3", upc::record{}}});
        CHECK(s.size() == 4 && !std::filesystem::exists(path.string() + "-wal"));
        s.put_many({}, {"k3"});
    }
    {
        upc::store s;
        s.open(path.string()); // reload from disk
        CHECK(s.size() == 3);
        auto r = s.get("a|b");
        CHECK(r && r->playcount == 3 && r->rating == 4 && r->loved && r->first_played == 1700000000);
        CHECK(r && r->title == "T\xC3\xA9st" && r->path == "E:\\rivage\\Music\\x.flac");
        const auto st = s.get_stats("a|b");
        CHECK(st && st->playcount == 3 && st->rating == 4 && st->loved && st->title.empty());
        const auto copy = path.string() + ".backup";
        std::filesystem::remove(copy, ec);
        s.backup_to(copy);
        upc::store b;
        b.open(copy);
        CHECK(b.size() == 3);
        b.close();
        for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(copy + ext, ec);
    }
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path.string() + ext, ec);
}

static void test_merge() {
    upc::record ours;
    ours.playcount = 3;
    ours.first_played = 2000;
    ours.last_played = 9000;
    ours.rating = 4;
    upc::record old;
    old.playcount = 10;
    old.first_played = 1000;
    old.last_played = 5000;
    old.added = 500;
    old.rating = 2;
    old.loved = true;
    auto m = upc::merge(ours, old);
    CHECK(m.playcount == 10 && m.first_played == 1000 && m.last_played == 9000 && m.added == 500);
    CHECK(m.rating == 4 && m.loved); // existing rating wins
    upc::record hated;
    hated.loved = -1;
    CHECK(upc::merge(hated, old).loved == -1 && upc::merge(upc::record{}, hated).loved == -1); // a set mark stays
    CHECK(upc::same_stats(upc::merge(m, old), m)); // importing twice changes nothing
    CHECK(upc::merge(upc::record{}, old).rating == 2);
    CHECK(!upc::same_stats(m, ours));

    // Last import wins: count and dates replaced, never added up or compared.
    auto r = upc::replace_stats(ours, old);
    CHECK(r.playcount == 10 && r.first_played == 1000 && r.last_played == 5000 && r.added == 500);
    CHECK(r.rating == 2 && r.loved);
    upc::record low;
    low.playcount = 1;
    low.last_played = 4000;
    r = upc::replace_stats(r, low); // a lower count still replaces; empty rating, added and loved leave ours
    CHECK(r.playcount == 1 && r.first_played == 0 && r.last_played == 4000 && r.added == 500 && r.rating == 2 && r.loved);
    CHECK(upc::same_stats(upc::replace_stats(r, low), r)); // importing twice changes nothing
}

static void test_parse_datetime() {
    const int64_t t = upc::parse_local_datetime("2024-03-05 07:08:09");
    CHECK(t > 0 && upc::format_date(t) == "2024-03-05 07:08:09");
    CHECK(upc::parse_local_datetime("") == 0);
    CHECK(upc::parse_local_datetime("?") == 0);
    CHECK(upc::parse_local_datetime("2024-13-05 07:08:09") == 0);
    CHECK(upc::parse_local_datetime("2024-03-05 07:08:09x") == 0);
}

static void test_parse_played_times() {
    using v = std::vector<int64_t>;
    CHECK((upc::parse_played_times_ms("[1760620000000,1760700000999]") == v{1760620000, 1760700000}));
    CHECK((upc::parse_played_times_ms(" [ 3000 , 1000,3000 ] ") == v{1, 3})); // sorted, no duplicates
    CHECK((upc::parse_played_times_ms("[0,-5,\"x\",2000,]") == v{2}));         // junk skipped
    CHECK(upc::parse_played_times_ms("[]").empty());
    CHECK(upc::parse_played_times_ms("").empty());
    CHECK(upc::parse_played_times_ms("?").empty());
    CHECK(upc::parse_played_times_ms("N/A").empty());
    CHECK(upc::parse_played_times_ms("1000,2000").empty()); // not an array
    CHECK((upc::parse_played_times_ms("[5000") == v{5}));   // cut off: keep what is there
}

static void test_listenbrainz() {
    const std::string page = R"({"payload":{"count":3,"user_id":"u","latest_listen_ts":1760620000,"listens":[
        {"listened_at":1760620000,"track_metadata":{"artist_name":"Muse","track_name":"Hysteria","release_name":"Absolution",
          "additional_info":{"recording_mbid":"add-1"},"mbid_mapping":{"recording_mbid":"map-1"}}},
        {"listened_at":1760610000,"track_metadata":{"artist_name":"Arkells","track_name":"Leather Jacket",
          "additional_info":{"recording_mbid":"add-2"}}},
        {"listened_at":1760600000,"track_metadata":{"artist_name":"A","track_name":"T"}}]}})";
    auto r = upc::parse_listens(page);
    CHECK(r.error.empty() && r.items.size() == 3);
    CHECK(r.items[0].artist == "Muse" && r.items[0].track == "Hysteria" && r.items[0].album == "Absolution" &&
          r.items[0].at == 1760620000 && r.items[0].mbid == "map-1"); // ListenBrainz's own mapping wins
    CHECK(r.items[1].mbid == "add-2" && r.items[2].mbid.empty());
    r = upc::parse_listens(R"({"payload":{"count":0,"listens":[]}})");
    CHECK(r.error.empty() && r.items.empty() && r.raw_count == 0);
    // A nameless listen is left out but still counts towards a full page.
    r = upc::parse_listens(R"({"payload":{"listens":[{"listened_at":5,"track_metadata":{}},
        {"listened_at":6,"track_metadata":{"artist_name":"A","track_name":"T"}}]}})");
    CHECK(r.items.size() == 1 && r.raw_count == 2);
    r = upc::parse_listens(R"({"code":404,"error":"Cannot find user: nobody"})");
    CHECK(r.error == "Cannot find user: nobody" && r.error_code == 404 && !upc::is_temporary_listenbrainz_error(404));
    r = upc::parse_listens(R"({"code":429,"error":"Rate limit exceeded"})");
    CHECK(upc::is_temporary_listenbrainz_error(r.error_code));
    CHECK(!upc::parse_listens("<html>").error.empty() && !upc::parse_listens("").error.empty() &&
          !upc::parse_listens("{}").error.empty());
    const auto url = upc::listens_url("a b", 1000, 500, 0);
    CHECK(url.find("/user/a%20b/listens?count=1000") != std::string::npos && url.find("&max_ts=500") != std::string::npos &&
          url.find("min_ts") == std::string::npos);
    CHECK(upc::listens_url("u", 1000, 0, 400).find("&min_ts=400") != std::string::npos);

    // Page cursor. Back from the newest: the next page asks for listens before oldest + 1, so a second split by
    // the page edge is read again rather than lost.
    int64_t max_ts = 0, min_ts = 0;
    CHECK(upc::next_page(false, 500, 900, max_ts, min_ts) && max_ts == 501 && min_ts == 0);
    CHECK(upc::next_page(false, 200, 500, max_ts, min_ts) && max_ts == 201);
    CHECK(!upc::next_page(false, 200, 200, max_ts, min_ts) && max_ts == 201); // stuck on one second: stop
    // Forward from the last sync: listens after newest - 1.
    max_ts = 0, min_ts = 99;
    CHECK(upc::next_page(true, 100, 400, max_ts, min_ts) && min_ts == 399 && max_ts == 0);
    CHECK(!upc::next_page(true, 400, 400, max_ts, min_ts) && min_ts == 399); // stuck on one second: stop

    const auto path = (std::filesystem::temp_directory_path() / "upc_listens.db").string();
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
    const std::vector<upc::lastfm_row> rows = {{"Muse", "Hysteria", "", "map-1", 300},
                                               {"Other Spelling", "Song", "", "map-1", 100}, // same recording id
                                               {"muse", "hysteria", "", "", 200},
                                               {"Muse", "Hysteria", "", "map-1", 300}, // repeated in one batch
                                               {"Arkells", "Leather Jacket", "", "", 50}};
    {
        upc::store s;
        s.open(path);
        CHECK(s.listens_total() == 0 && s.listens_latest() == 0 && s.listen_times({"x"}).empty());
        CHECK(s.preview_listens(rows, false).fresh == 4 && s.add_listens(rows) == 4);
        CHECK(s.add_listens(rows) == 0 && s.preview_listens(rows, false).fresh == 0); // again changes nothing
        const auto muse = upc::match_key("Muse", "Hysteria");
        CHECK((s.listen_times({muse}) == std::vector<int64_t>{100, 200, 300})); // one listen under another name
        CHECK((s.listen_times({muse}, "map-1") == std::vector<int64_t>{100, 200, 300})); // name and id, once each
        CHECK((s.listen_times({}, "map-1") == std::vector<int64_t>{100, 300}));
        CHECK(s.listens_total() == 4 && s.listens_latest() == 300);
    }
    {
        upc::store s;
        s.open(path); // loaded from disk, the id index too
        CHECK(s.listens_total() == 4 && (s.listen_times({}, "map-1") == std::vector<int64_t>{100, 300}));
        CHECK(s.add_listens({{"Muse", "Hysteria", "", "", 400}}) == 1 && s.listens_latest() == 400);
        CHECK(s.add_listens({{"Muse", "Hysteria", "", "map-1", 301}}) == 1); // a double ListenBrainz dropped later
        // ListenBrainz's whole history now: the double at 301 and the 400 listen are gone there
        const std::vector<upc::lastfm_row> now = {{"MUSE", "hysteria", "", "", 200}, {"Muse", "Hysteria", "", "map-1", 300},
                                                  {"Other Spelling", "Song", "", "map-1", 100},
                                                  {"Arkells", "Leather Jacket", "", "", 50}};
        auto preview = s.preview_listens(now, true);
        CHECK(preview.gone == 2 && !preview.remove && s.listens_total() == 6);
        s.apply_listens(now, preview);
        CHECK(s.listens_total() == 6);
        auto keepOne = now;
        keepOne.push_back({"Muse","Hysteria","","",400});
        s.apply_listens(keepOne, s.preview_listens(keepOne, true));
        s.apply_listens(now, s.preview_listens(now, true));
        CHECK(s.preview_listens(now, true).gone == 0);
        const auto muse = upc::match_key("Muse", "Hysteria");
        CHECK((s.listen_times({muse}, "map-1") == std::vector<int64_t>{100, 200, 300}));
        CHECK(s.listens_total() == 4 && s.listens_latest() == 300 && s.artist_listens("muse") == 2);
    }
    {
        upc::store s;
        s.open(path); // the removal is on disk
        CHECK(s.listens_total() == 4 && (s.listen_times({}, "map-1") == std::vector<int64_t>{100, 300}));
    }
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
}

static void test_lastfm_signed_calls() {
    // Sorted by name, format left out by the caller, secret last.
    CHECK(upc::signature_base({{"method", "track.love"}, {"api_key", "K"}, {"track", "123"}}, "S") ==
          "api_keyKmethodtrack.lovetrack123S");
    CHECK(upc::form_body({{"artist", "Girlpool & Co"}, {"track", "123"}}) == "artist=Girlpool%20%26%20Co&track=123");
    CHECK(upc::parse_call(R"({"token":"abc"})", "$.token").value == "abc");
    CHECK(upc::parse_call(R"({"session":{"name":"u","key":"sk1","subscriber":0}})", "$.session.key").value == "sk1");
    const auto waiting = upc::parse_call(R"({"error":14,"message":"Unauthorized Token"})", "$.session.key");
    CHECK(waiting.error_code == 14 && !waiting.error.empty() && waiting.value.empty());
    CHECK(upc::parse_call("{}", "").error.empty());
    CHECK(!upc::parse_call("", "").error.empty() && !upc::parse_call(R"({"x":1})", "$.token").error.empty());
}

// One mark, confirmed by ListenBrainz at once.
static void mark(upc::store& s, const std::string& artist, const std::string& title, const std::string& mbid, int score) {
    s.queue_love({{artist, title, mbid, score}});
    CHECK(s.finish_love(s.pending_loves().back()));
}

static void test_listenbrainz_loved() {
    const auto f = upc::parse_feedback(R"({"count":3,"total_count":3,"feedback":[
        {"recording_mbid":"id-1","score":1,"track_metadata":{"artist_name":"Muse","track_name":"Hysteria"}},
        {"recording_mbid":null,"recording_msid":"x","score":1,"track_metadata":{"artist_name":"A","track_name":"T"}},
        {"recording_mbid":"id-3","score":1,"track_metadata":null}]})");
    CHECK(f.error.empty() && f.total == 3 && f.raw_count == 3 && f.items.size() == 3 && f.newest == 0);
    const auto top = upc::parse_feedback(R"({"total_count":2612,"feedback":[{"created":1797510464,"score":1,
        "recording_mbid":"id-g","track_metadata":{"artist_name":"Girlpool","track_name":"123"}}]})");
    CHECK(top.error.empty() && top.total == 2612 && top.newest == 1797510464);
    CHECK(upc::parse_feedback(R"({"total_count":0,"feedback":[]})").newest == 0);
    CHECK(f.items[2].mbid == "id-3" && f.items[2].artist.empty());
    // An entry without an id and a name is left out, the others still count.
    const auto odd = upc::parse_feedback(R"({"total_count":2,"feedback":[{"score":1,"recording_mbid":null},
        {"score":1,"recording_mbid":"id-1"}]})");
    CHECK(odd.error.empty() && odd.raw_count == 2 && odd.items.size() == 1 && odd.items[0].mbid == "id-1");
    CHECK(upc::parse_feedback(R"({"code":404,"error":"Cannot find user: x"})").error_code == 404);
    CHECK(!upc::parse_feedback("<html>").error.empty());

    CHECK(upc::parse_listen_count(R"({"payload":{"count":42}})") == 42);
    CHECK(upc::parse_listen_count(R"({"error":"x"})") == -1 && upc::parse_listen_count("<html>") == -1);
    int64_t gap = 5;
    CHECK(!upc::listens_missing(105, 100, gap) && gap == 5);
    CHECK(upc::listens_missing(108, 100, gap) && gap == 5);
    CHECK(!upc::listens_missing(102, 100, gap) && gap == 2);
    CHECK(!upc::listens_missing(99, 100, gap) && gap == 0);
    const std::string id = "40313583-d07e-4ed3-a2db-1a6d3f63906e";
    CHECK(upc::is_mbid(id) && !upc::is_mbid("\"},x") && !upc::is_mbid(""));
    CHECK(upc::parse_lookup("{\"recording_mbid\":\"" + id + "\"}") == id && upc::parse_lookup("{}") == "");
    // An error reply doesn't say the track is unknown.
    for (const char* reply : {R"({"code":429,"error":"Too many requests"})", "<html>", "", "null"})
        CHECK(!upc::parse_lookup(reply));
    CHECK(upc::parse_listens(R"({"code":404,"error":"Cannot find user: x"})").error == "Cannot find user: x");
    CHECK(upc::feedback_body(id, 0) == "{\"recording_mbid\":\"" + id + "\",\"score\":0}");
    CHECK(upc::feedback_body(id, -1) == "{\"recording_mbid\":\"" + id + "\",\"score\":-1}");
    CHECK(upc::feedback_url("u", -1, 1000, 0).find("score=-1&") != std::string::npos);

    const auto path = (std::filesystem::temp_directory_path() / "upc_loved.db").string();
    std::filesystem::remove(path);
    const auto muse = upc::match_key("Muse", "Hysteria");
    const auto bad = upc::match_key("Bad", "Song");
    const std::vector<upc::lastfm_row> hated{{"Bad", "Song", "", "id-h", 0}};
    {
        upc::store s;
        s.open(path);
        CHECK(s.set_loved(f.items, hated) && !s.set_loved(f.items, hated)); // the same again changes nothing
        CHECK(s.lb_score({muse}) == 1 && s.lb_score({}, "id-3") == 1 && !s.lb_score({upc::match_key("", "")}));
        CHECK(s.lb_score({bad}) == -1 && s.lb_score({}, "id-h") == -1);
        CHECK(s.set_loved(f.items, {}) && !s.lb_score({bad})); // a hate taken back on ListenBrainz goes here too
        mark(s, "Bad", "Song", "id-h", -1);
        mark(s, "Bad", "Song", "id-h", 1); // one mark per track: love replaces hate
        CHECK(s.lb_score({bad}, "id-h") == 1);
        mark(s, "Bad", "Song", "id-h", 0);
        CHECK(!s.lb_score({bad}, "id-h"));
        mark(s, "Muse", "Hysteria", "id-1", 0);
        CHECK(!s.lb_score({muse}, "id-1"));
        mark(s, "Muse", "Hysteria", "id-9", 1);

        // Offline: shown at once, kept over what ListenBrainz still says, and the last switch wins.
        const upc::pending_love off{"Muse", "Hysteria", "", 0}, on{"A", "New", "", 1}, hate{"Bad", "Song", "", -1};
        s.queue_love({off, on, hate});
        s.set_loved(f.items, {});
        CHECK(!s.lb_score({muse}) && s.lb_score({upc::match_key("A", "New")}) == 1 && s.lb_score({bad}) == -1);
        CHECK(s.pending_loves().size() == 3);
        const auto previous = s.pending_loves().front();
        s.queue_love({{"Muse", "Hysteria", "", 1}});
        CHECK(!s.finish_love(previous) && s.lb_score({muse}) == 1);
        for (const auto& p : s.pending_loves()) CHECK(s.finish_love(p));
        CHECK(s.pending_loves().empty());
        mark(s, "Muse", "Hysteria", "id-9", 1);
        mark(s, "Bad", "Song", "id-h", -1);
        std::vector<upc::lastfm_row> added;
        CHECK(s.add_listens({{"Muse", "Hysteria", "Absolution", "", 1}, {"muse", "Uprising", "", "", 2}}, &added) == 2);
        CHECK(added.size() == 2 && s.artist_listens("MUSE") == 2 && s.album_listens("Muse", "absolution") == 1);

        // Scrobbled with a suffix, loved under MusicBrainz's plain name: the listen's id ties them.
        const auto cover = upc::match_key("Cover Band", "Old Song (The Originals)");
        s.add_listens({{"Cover Band", "Old Song (The Originals)", "", "id-c", 3}});
        CHECK(!s.lb_score({cover}) && s.listen_mbid({cover}) == "id-c");
        mark(s, "Cover Band", "Old Song", "id-c", 1);
        CHECK(s.lb_score({cover}) == 1);
        // The same recording heard under its plain name counts for the suffixed one too.
        s.add_listens({{"Cover Band", "Old Song", "", "id-c", 4}});
        CHECK((s.listen_times({cover}) == std::vector<int64_t>{3, 4}));
    }
    {
        upc::store s;
        s.open(path);
        CHECK(s.lb_score({muse}) == 1 && s.lb_score({}, "id-9") == 1 && s.lb_score({bad}) == -1);
        CHECK(s.artist_listens("Muse") == 2);
    }
    std::filesystem::remove(path);
    {
        // A database from before 0.18 has no score column: its rows stay loved.
        sqlite3* db = nullptr;
        sqlite3_open(path.c_str(), &db);
        sqlite3_exec(db, "CREATE TABLE lb_loved (mkey TEXT NOT NULL, mbid TEXT NOT NULL, PRIMARY KEY (mkey, mbid)) "
                         "WITHOUT ROWID; INSERT INTO lb_loved VALUES ('old^_one', 'id-o')", nullptr, nullptr, nullptr);
        sqlite3_close(db);
        upc::store s;
        s.open(path);
        CHECK(s.lb_score({}, "id-o") == 1);
    }
    std::filesystem::remove(path);
}

static void put_u32(std::string& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b += static_cast<char>((v >> (8 * i)) & 0xff);
}

static void test_read_playcount2003() {
    // Fake metadb.sqlite with Playcount 2003's two tables, in a folder whose name needs URI escaping.
    const auto dir = std::filesystem::temp_directory_path() / "upc tests #1 %";
    std::filesystem::create_directories(dir);
    const auto path = dir / "metadb.sqlite";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
    sqlite3_exec(db,
                 "CREATE TABLE metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED (key INTEGER NOT NULL, filename "
                 "TEXT NOT NULL UNIQUE PRIMARY KEY);"
                 "CREATE TABLE metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED_data (key INTEGER NOT NULL PRIMARY "
                 "KEY UNIQUE, value BLOB);"
                 "INSERT INTO metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED VALUES "
                 "(7, '0+file://E:\\rivage\\Music\\a.flac'), (7, '2+file://E:\\rivage\\Music\\b.cue'), "
                 "(-5, '0+file://E:\\x.mp3');",
                 nullptr, nullptr, nullptr);
    std::string blob;
    for (uint32_t v : {1000u, 5000u, 1u, 12u, 4u, 500u}) put_u32(blob, v);
    sqlite3_stmt* s = nullptr;
    sqlite3_prepare_v2(db, "INSERT INTO metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED_data VALUES (?, ?)", -1, &s,
                       nullptr);
    for (int64_t key : {7, 99}) { // 99: orphan record
        sqlite3_bind_int64(s, 1, key);
        sqlite3_bind_blob(s, 2, blob.data(), static_cast<int>(blob.size()), SQLITE_TRANSIENT);
        sqlite3_step(s);
        sqlite3_reset(s);
    }
    sqlite3_finalize(s);
    sqlite3_close(db);

    const auto data = upc::read_playcount2003(path.string());
    CHECK(data.records == 2 && data.orphans == 1);
    CHECK(data.rows.size() == 2); // the -5 mapping has no record
    for (auto& r : data.rows) {
        CHECK(r.rec.first_played == 1000 && r.rec.last_played == 5000 && r.rec.loved && r.rec.playcount == 12);
        CHECK(r.rec.rating == 4 && r.rec.added == 500);
        if (r.subsong == 2) CHECK(r.path == "file://E:\\rivage\\Music\\b.cue");
        else CHECK(r.subsong == 0 && r.path == "file://E:\\rivage\\Music\\a.flac");
    }
    sqlite3_open(path.string().c_str(), &db);
    sqlite3_exec(db, "UPDATE metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED_data "
                     "SET value=X'E803000088130000010000000C00000008000000F4010000' WHERE key=7", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    const auto unsupported = upc::read_playcount2003(path.string());
    CHECK(unsupported.unsupported_ratings == 2 && unsupported.invalid == 0);
    // First played after last played (the clock was wrong once): the dates are swapped, the 57 plays kept.
    sqlite3_open(path.string().c_str(), &db);
    sqlite3_exec(db, "UPDATE metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED_data "
                     "SET value=X'88130000E8030000010000003900000004000000F4010000' WHERE key=7", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    const auto swapped = upc::read_playcount2003(path.string());
    CHECK(swapped.invalid == 0 && swapped.rows.size() == 2);
    for (auto& r : swapped.rows)
        CHECK(r.rec.first_played == 1000 && r.rec.last_played == 5000 && r.rec.playcount == 57);
    upc::record rated;
    rated.rating = 3;
    CHECK(!unsupported.rows.empty() && upc::replace_stats(rated, unsupported.rows.front().rec).rating == 3);
    bool threw = false;
    try {
        upc::read_playcount2003((dir / "missing.sqlite").string());
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    std::filesystem::remove_all(dir, ec);
}

static void test_foo_playcount_export() {
    // Two entries copied from a real foo_playcount export (the Friendly dates depend on the time zone).
    upc::foo_playcount_entry a;
    a.id = 0x03b2a6156956bd82;
    a.rec.playcount = 4;
    a.rec.first_played = a.rec.added = 1267554650; // 129120282500000000
    a.rec.last_played = 1442318718;                // 130867923180000000
    a.paths = {{"E:\\rivage\\Music\\A Static Lullaby\\08 - Life In A Museum.mp3", 0}};
    upc::foo_playcount_entry b;
    b.id = 0x7113ddfa9a8b7094;
    b.rec.added = 1267554650;
    b.rec.rating = 5;
    b.paths = {{"E:\\x\\06 - I'm With You.mp3", 0}, {"E:\\x\\Tom & Jerry <\"1\">.mp3", 0}};
    upc::foo_playcount_entry empty; // nothing but an ID: Count="0" and no dates
    empty.id = 1;

    const std::string d = upc::format_date(1267554650), l = upc::format_date(1442318718);
    const std::string want =
        "<PlaybackStatistics Version=\"3.0\" Mapping=\"C653739F-14B3-4EF2-819B-A3E2883230AE\">\n"
        "  <Entry ID=\"03b2a6156956bd82\" Count=\"4\" FirstPlayed=\"129120282500000000\" FirstPlayedFriendly=\"" + d +
        "\" LastPlayed=\"130867923180000000\" LastPlayedFriendly=\"" + l + "\" Added=\"129120282500000000\" "
        "AddedFriendly=\"" + d + "\" >\n"
        "<Item Path=\"E:\\rivage\\Music\\A Static Lullaby\\08 - Life In A Museum.mp3\"></Item>  </Entry>\n"
        "  <Entry ID=\"7113ddfa9a8b7094\" Count=\"0\" Added=\"129120282500000000\" AddedFriendly=\"" + d +
        "\" Rating=\"234\" RatingFriendly=\"5\" >\n"
        "<Item Path=\"E:\\x\\06 - I&apos;m With You.mp3\"></Item><Item Path=\"E:\\x\\Tom &amp; Jerry "
        "&lt;&quot;1&quot;&gt;.mp3\"></Item>  </Entry>\n"
        "  <Entry ID=\"0000000000000001\" Count=\"0\" >\n  </Entry>\n"
        "</PlaybackStatistics>";
    CHECK(upc::foo_playcount_xml({a, b, empty}) == want);
    // foo_playcount's 0-255 scale, as its exports show it
    const int scale[] = {63, 106, 149, 191, 234};
    for (uint32_t r = 1; r <= 5; ++r) {
        b.rec.rating = r;
        CHECK(upc::foo_playcount_xml({b}).find("Rating=\"" + std::to_string(scale[r - 1]) + "\" RatingFriendly=\"" +
                                               std::to_string(r) + "\"") != std::string::npos);
    }
    // CUE tracks share the sheet's path: the subsong tells them apart.
    upc::foo_playcount_entry cue;
    cue.id = 2;
    cue.paths = {{"E:\\x\\album.cue", 3}};
    CHECK(upc::foo_playcount_xml({cue}).find("<Item Path=\"E:\\x\\album.cue\" Subsong=\"3\"></Item>") !=
          std::string::npos);
}

static void test_read_foo_playcount_ids() {
    const auto dir = std::filesystem::temp_directory_path() / "upc tests fp";
    std::filesystem::create_directories(dir);
    const auto path = dir / "metadb.sqlite";
    std::error_code ec;
    std::filesystem::remove(path, ec);
    sqlite3* db = nullptr;
    CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
    sqlite3_close(db);
    CHECK(upc::read_foo_playcount_ids(path.string()).empty()); // foo_playcount never ran
    CHECK(sqlite3_open(path.string().c_str(), &db) == SQLITE_OK);
    sqlite3_exec(db,
                 "CREATE TABLE metadb_index_C653739F_14B3_4EF2_819B_A3E2883230AE (key INTEGER NOT NULL, filename "
                 "TEXT NOT NULL UNIQUE PRIMARY KEY);"
                 "INSERT INTO metadb_index_C653739F_14B3_4EF2_819B_A3E2883230AE VALUES "
                 "(-1383003037282796103, '0+file://E:\\a.mp3'), (5, '2+file://E:\\b.cue');",
                 nullptr, nullptr, nullptr);
    sqlite3_close(db);
    const auto ids = upc::read_foo_playcount_ids(path.string());
    CHECK(ids.size() == 2);
    CHECK(ids.at("0+file://E:\\a.mp3") == 0xecce9610a778fdb9); // the ID foo_playcount exported for that track
    CHECK(ids.at("2+file://E:\\b.cue") == 5);
    std::filesystem::remove_all(dir, ec);
}

static upc::record plays(uint32_t n, int64_t first = 0, int64_t last = 0) {
    upc::record r;
    r.playcount = n;
    r.first_played = first;
    r.last_played = last;
    return r;
}

static void test_lastfm_parse() {
    // track.getInfo for a user
    auto info = upc::parse_track_info(R"({"track":{"name":"T","userplaycount":"12","userloved":"1"}})");
    CHECK(info.error.empty() && info.found && info.playcount == 12 && info.loved);
    info = upc::parse_track_info(R"({"track":{"name":"T","userplaycount":"0","userloved":"0"}})");
    CHECK(info.error.empty() && info.playcount == 0 && !info.loved);
    info = upc::parse_track_info(R"({"track":{"name":"T"}})"); // missing user data must not erase a cached count
    CHECK(!info.error.empty());
    info = upc::parse_track_info(R"({"error":6,"message":"Track not found"})");
    CHECK(info.error.empty() && !info.found && info.playcount == 0); // Last.fm doesn't know it: not a failure
    info = upc::parse_track_info(R"({"error":10,"message":"Invalid API key"})");
    CHECK(info.error == "Invalid API key" && info.error_code == 10 && upc::is_fatal_error(10));
    info = upc::parse_track_info(R"({"error":29,"message":"Rate Limit Exceeded"})");
    CHECK(upc::is_temporary_error(info.error_code) && !upc::is_fatal_error(29));
    CHECK(!upc::parse_track_info("<html>nope").error.empty());
    CHECK(!upc::parse_track_info("").error.empty());
    CHECK(!upc::parse_track_info("{}").error.empty());

    // the user's scrobbles of one track: the one playing right now has no date
    const std::string many =
        R"({"trackscrobbles":{"track":[
          {"artist":{"mbid":"","#text":"Arkells"},"name":"Now","@attr":{"nowplaying":"true"}},
          {"artist":{"mbid":"","#text":"Arkells"},"name":"Leather Jacket","date":{"uts":"1760620000","#text":"x"}},
          {"artist":{"mbid":"","#text":"Arkells"},"name":"Leather Jacket","date":{"uts":"1760610000"}}
        ],"@attr":{"user":"u","totalPages":"3","page":"1","total":"500"}}})";
    auto r = upc::parse_track_scrobbles(many);
    CHECK(r.error.empty() && r.pages == 3 && r.total == 500 && r.items.size() == 2);
    CHECK(r.items[0].at == 1760620000 && r.items[1].at == 1760610000);
    // Last.fm sends a single play as an object, not an array
    r = upc::parse_track_scrobbles(
        R"({"trackscrobbles":{"track":{"artist":{"#text":"A"},"name":"T","date":{"uts":"5"}},"@attr":{"totalPages":"1","total":"1"}}})");
    CHECK(r.error.empty() && r.items.size() == 1 && r.items[0].at == 5 && r.items[0].album.empty());
    // each scrobble carries its album, for lastfm_compare_album
    r = upc::parse_track_scrobbles(
        R"({"trackscrobbles":{"track":{"artist":{"#text":"A"},"album":{"#text":"Live"},"name":"T","date":{"uts":"5"}},"@attr":{"totalPages":"1","total":"1"}}})");
    CHECK(r.error.empty() && r.items.size() == 1 && r.items[0].album == "Live");
    r = upc::parse_track_scrobbles(R"({"trackscrobbles":{"track":[],"@attr":{"totalPages":"0","total":"0"}}})");
    CHECK(r.error.empty() && r.items.empty() && r.pages == 1);
    CHECK(!upc::parse_track_scrobbles("{}").error.empty());
    CHECK(upc::parse_track_scrobbles(R"({"error":6,"message":"x"})").error_code == 6);

    // the user's loved tracks
    const std::string loved = R"({"lovedtracks":{"track":[
        {"name":"Hysteria","mbid":"m1","date":{"uts":"1700000000"},"artist":{"name":"Muse","mbid":""}},
        {"name":"Song","mbid":"","artist":{"name":"A"}}],"@attr":{"totalPages":"2","total":"300"}}})";
    r = upc::parse_loved_tracks(loved);
    CHECK(r.error.empty() && r.pages == 2 && r.items.size() == 2);
    CHECK(r.items[0].artist == "Muse" && r.items[0].track == "Hysteria" && r.items[0].at == 1700000000);
    CHECK(r.items[1].artist == "A" && r.items[1].at == 0); // no date: still loved
    r = upc::parse_loved_tracks(R"({"lovedtracks":{"track":{"name":"T","artist":{"name":"A"}},"@attr":{"totalPages":"1"}}})");
    CHECK(r.error.empty() && r.items.size() == 1);
    r = upc::parse_loved_tracks(R"({"lovedtracks":{"track":[],"@attr":{"totalPages":"0"}}})");
    CHECK(r.error.empty() && r.items.empty());

    const auto url = upc::track_info_url("a b&c", "k", "Sigur Rós", "Sæglópur", true);
    CHECK(url.find("username=a%20b%26c") != std::string::npos && url.find("artist=Sigur%20R%C3%B3s") != std::string::npos &&
          url.find("autocorrect=1") != std::string::npos);
    CHECK(upc::track_info_url("u", "k", "A", "T", false).find("autocorrect=0") != std::string::npos);
    CHECK(upc::track_scrobbles_url("u", "k", "A", "T", 2, true).find("&page=2") != std::string::npos);
    CHECK(upc::track_scrobbles_url("u", "k", "A", "T", 2, false).find("autocorrect=0") != std::string::npos);
    CHECK(upc::loved_tracks_url("u", "k", 3).find("method=user.getlovedtracks") != std::string::npos);
}

static void test_lastfm_store() {
    CHECK(upc::match_key("  The  Muse ", "Hysteria") == upc::match_key("the muse", "HYSTERIA"));
    CHECK(upc::match_key("a", "b c") != upc::match_key("a b", "c")); // the artist/title border is kept
    const auto path = (std::filesystem::temp_directory_path() / "upc_lastfm.db").string();
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
    upc::lastfm_track t;
    t.playcount = 5;
    t.loved = true;
    t.fetched_at = 1000;
    t.times = {300, 100, 200, 100}; // unsorted, a repeat
    {
        upc::store s;
        s.open(path);
        bool threw = false;
        try { s.put_lastfm_track("a", t); } catch (const std::runtime_error&) { threw = true; }
        CHECK(threw && !s.get_lastfm_track("a")); // needs a record first
        s.put_many({{"a", plays(1)}, {"b", plays(1)}});
        s.add_if_missing("a", upc::record{}); // an existing record is left alone
        s.add_if_missing("e", plays(0));
        CHECK(s.get("a")->playcount == 1 && s.get("e"));
        threw = false;
        try { s.put_many({}, {}, {}, {}, {}, {}, {}, {{"a", t}, {"nobody", t}}); } catch (const std::runtime_error&) { threw = true; }
        CHECK(threw && !s.get_lastfm_track("a")); // one in the batch fails: none is stored
        s.put_lastfm_track("a", t);
        auto got = s.get_lastfm_track("a");
        CHECK(got && got->playcount == 5 && got->loved && got->fetched_at == 1000 &&
              (got->times == std::vector<int64_t>{100, 200, 300}));
        auto sum = s.get_lastfm_summary("a");
        CHECK(sum && sum->playcount == 5 && sum->times.empty() && !s.get_lastfm_summary("b"));
        t.playcount = 6;
        t.times = {400};
        s.put_lastfm_track("a", t); // replaces what was there
        CHECK(s.get_lastfm_track("a")->times == std::vector<int64_t>{400} && !s.get_lastfm_track("b"));
        s.put_lastfm_track("b", t);
        s.put_many({{"a", plays(2)}}); // rewriting the record keeps the numbers
        CHECK(s.get_lastfm_track("a") && s.get_lastfm_track("b"));
    }
    {
        upc::store s;
        s.open(path); // loaded from disk
        CHECK(s.get_lastfm_track("a")->playcount == 6 && s.get_lastfm_track("a")->times == std::vector<int64_t>{400});
        CHECK(s.get("e")); // add_if_missing reached the file
        // a -> c is a move (a removed), b -> d a copy of the record (b stays; its numbers stay with it)
        s.put_many({{"c", plays(2)}, {"d", plays(1)}}, {"a"}, {{"a", "c"}, {"b", "d"}});
        CHECK(!s.get_lastfm_track("a") && s.get_lastfm_track("c") && s.get_lastfm_track("c")->playcount == 6);
        CHECK(s.get_lastfm_track("b") && !s.get_lastfm_track("d"));
        s.forget_lastfm({"b", "nobody"});
        CHECK(!s.get_lastfm_track("b"));
        s.put_many({}, {"c"}); // removed with its record
        CHECK(!s.get_lastfm_track("c"));
    }
    {
        upc::store s;
        s.open(path);
        CHECK(!s.get_lastfm_track("a") && !s.get_lastfm_track("b") && !s.get_lastfm_track("c"));
    }
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
}


static const upc::record* find(const upc::change_set& c, const std::string& key) {
    for (auto& [k, r] : c.puts)
        if (k == key) return &r;
    return nullptr;
}

static bool removed(const upc::change_set& c, const std::string& key) {
    return std::find(c.removes.begin(), c.removes.end(), key) != c.removes.end();
}

static void test_combine() {
    auto c = upc::combine(plays(3, 100, 900), plays(4, 50, 500));
    CHECK(c.playcount == 7 && c.first_played == 50 && c.last_played == 900);
}

static void test_rekey() {
    // A and B (same song on two albums) become one key S; C keeps its key; D has no known track.
    std::vector<std::pair<std::string, upc::record>> recs = {
        {"A", plays(2, 10, 20)}, {"B", plays(3, 5, 30)}, {"C", plays(1)}, {"D", plays(9)}};
    auto c = upc::rekey(recs, {{"A", "S"}, {"B", "S"}, {"C", "C"}});
    auto s = find(c, "S");
    CHECK(s && s->playcount == 5 && s->first_played == 5 && s->last_played == 30);
    CHECK(removed(c, "A") && removed(c, "B"));
    CHECK(!find(c, "C") && !removed(c, "C")); // unchanged: not touched
    CHECK(!find(c, "D") && !removed(c, "D")); // no track: kept as is
    CHECK(c.puts.size() == 1);

    // Split: one old key, two new keys -> copied to both; plays already under a new key are kept.
    recs = {{"X", plays(4)}, {"X2", plays(1)}};
    c = upc::rekey(recs, {{"X", "X1"}, {"X", "X2"}});
    CHECK(find(c, "X1") && find(c, "X1")->playcount == 4);
    CHECK(find(c, "X2") && find(c, "X2")->playcount == 5);
    CHECK(removed(c, "X") && !removed(c, "X2"));

    // Swap: P -> Q and Q -> P must not mix.
    recs = {{"P", plays(1)}, {"Q", plays(10)}};
    c = upc::rekey(recs, {{"P", "Q"}, {"Q", "P"}});
    CHECK(find(c, "Q")->playcount == 1 && find(c, "P")->playcount == 10 && c.removes.empty());

    // Partial: old key stays for one file, moves for another.
    recs = {{"K", plays(2)}};
    c = upc::rekey(recs, {{"K", "K"}, {"K", "K9"}});
    CHECK(find(c, "K")->playcount == 2 && find(c, "K9")->playcount == 2 && c.removes.empty());
}

static void test_scan_for_cleanup() {
    upc::record edited = plays(3), gone = plays(1), live = plays(2);
    edited.path = "E:\\m\\a.flac";
    gone.path = "E:\\m\\deleted.flac";
    live.path = "E:\\m\\b.cue";
    live.subsong = 2;
    std::vector<std::pair<std::string, upc::record>> recs = {{"old-a", edited}, {"gone", gone}, {"b2", live}};
    std::map<upc::location, std::string> tracks = {{{"E:\\m\\a.flac", 0}, "new-a"}, {{"E:\\m\\b.cue", 2}, "b2"}};
    auto s = upc::scan_for_cleanup(recs, tracks);
    CHECK(s.reattach.size() == 1 && s.reattach[0].first == "old-a" && s.reattach[0].second == "new-a");
    CHECK(s.orphans.size() == 1 && s.orphans[0] == "gone");
}

static void test_pick_auto_clean() {
    const int64_t now = 1800000000, day = 86400;
    upc::record old_plays = plays(5, 0, now - 400 * day), recent = plays(1, 0, now - 10 * day),
                rated = plays(0, 0, now - 400 * day), on_disk = plays(1, 0, now - 400 * day);
    rated.rating = 3;
    on_disk.path = "exists";
    std::vector<std::pair<std::string, upc::record>> orphans = {
        {"old", old_plays}, {"recent", recent}, {"rated", rated}, {"disk", on_disk}};
    auto gone = [](const upc::record& r) { return r.path != "exists"; };
    auto picked = upc::pick_auto_clean(orphans, 100, now, 365, gone);
    CHECK(picked.size() == 1 && picked[0] == "old");
    CHECK(upc::pick_auto_clean(orphans, 100, now, 0, gone).empty()); // off
    CHECK(upc::pick_auto_clean(orphans, 3, now, 365, gone).empty()); // 1 of 3 > a quarter: missing drive?
}

static void test_backups_to_prune() {
    const std::vector<std::string> names = {
        "ultimate_playcount-auto-20261014-090000.db",          "ultimate_playcount-auto-20261016-090000.db",
        "ultimate_playcount-auto-20261015-090000.db",          "ultimate_playcount-before-import-20261001-120000.db",
        "ultimate_playcount-before-import-20261016-193142.db", "ultimate_playcount.db",
        "notes.txt",                                           "ultimate_playcount-auto-garbage.db"};
    auto del = upc::backups_to_prune(names, 2);
    CHECK(del.size() == 1 && del[0] == "ultimate_playcount-auto-20261014-090000.db"); // oldest auto only
    del = upc::backups_to_prune(names, 1);
    CHECK(del.size() == 3); // 2 older autos + the older import; each kind keeps its newest
    CHECK(std::find(del.begin(), del.end(), "ultimate_playcount-before-import-20261016-193142.db") == del.end());
    CHECK(upc::backups_to_prune(names, 0).size() == 3); // keep at least one of each
    CHECK(upc::backups_to_prune(names, 10).empty());
}

static void test_remove_last_play() {
    upc::record r;
    std::vector<int64_t> times;
    CHECK(!upc::remove_last_play(r, times));
    // Two dated plays, down to never played.
    r.playcount = 2;
    r.first_played = 1000;
    r.last_played = 5000;
    times = {1000, 5000};
    CHECK(upc::remove_last_play(r, times) && r.playcount == 1 && r.last_played == 1000 && times.size() == 1);
    CHECK(upc::remove_last_play(r, times) && !r.playcount && !r.first_played && !r.last_played && times.empty());
    // Older plays without dates: only the first played date is known.
    r.playcount = 10;
    r.first_played = 100;
    r.last_played = 5000;
    times = {5000};
    CHECK(upc::remove_last_play(r, times) && r.playcount == 9 && r.last_played == 100 && times.empty());
    // The newest play is an imported one without a date: the history stays.
    r.playcount = 3;
    r.last_played = 9000;
    times = {5000};
    CHECK(upc::remove_last_play(r, times) && r.playcount == 2 && r.last_played == 5000 && times.size() == 1);
    // The same play, logged by another component two minutes later.
    r.last_played = 5120;
    times = {4000, 5000};
    CHECK(upc::remove_last_play(r, times) && r.last_played == 4000 && times.size() == 1);
}

static void test_play_totals() {
    upc::store s;
    s.open(":memory:");
    auto rec = [](const char* artist, const char* album, uint32_t plays) {
        upc::record r;
        r.artist = artist;
        r.album = album;
        r.playcount = plays;
        return r;
    };
    s.put_many({{"1", rec("Abba", "Gold", 2)}, {"2", rec("ABBA", "gold", 3)}, {"3", rec("Abba", "Live", 4)},
                {"4", rec("?", "?", 9)}});
    CHECK(s.artist_plays("abba") == 9 && s.album_plays("Abba", "Gold") == 5 && s.album_plays("Abba", "Live") == 4);
    CHECK(!s.artist_plays("?") && !s.artist_plays("Other"));
    s.put_many({{"2", rec("ABBA", "Live", 4)}}, {"1"}); // one changed and moved to another album, one removed
    CHECK(s.artist_plays("Abba") == 8 && s.album_plays("Abba", "Gold") == 0 && s.album_plays("Abba", "Live") == 8);
}

static void test_swap_database() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "upc_swap";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const auto db = dir / "a.db", staged = dir / "a.db-restore", aside = dir / "old.db";
    auto make = [](const fs::path& path, uint32_t plays) {
        upc::store s;
        s.open(path.string());
        upc::record r;
        r.playcount = plays;
        s.put_many({{"k", r}});
    };
    auto plays = [](const fs::path& path) {
        upc::store s;
        s.open(path.string());
        return s.get("k")->playcount;
    };
    make(db, 1);
    bool refused = false;
    try { upc::swap_database(db, staged, aside); } catch (const std::runtime_error&) { refused = true; }
    CHECK(refused && !fs::exists(aside) && plays(db) == 1); // nothing to swap in: everything back in place
    make(staged, 2);
    std::ofstream(db.string() + "-journal").close();
    upc::swap_database(db, staged, aside);
    CHECK(!fs::exists(staged) && !fs::exists(db.string() + "-journal") && fs::exists(aside.string() + "-journal"));
    CHECK(plays(db) == 2 && plays(aside) == 1);
    fs::remove_all(dir, ec);
}

static void test_store_v2() {
    const auto path = (std::filesystem::temp_directory_path() / "upc_v1.db").string();
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
    { // a database as version 0.1.0 wrote it
        sqlite3* db = nullptr;
        sqlite3_open(path.c_str(), &db);
        sqlite3_exec(db,
                     "CREATE TABLE records (key TEXT PRIMARY KEY NOT NULL, first_played INTEGER NOT NULL DEFAULT 0,"
                     "last_played INTEGER NOT NULL DEFAULT 0, added INTEGER NOT NULL DEFAULT 0, playcount INTEGER NOT "
                     "NULL DEFAULT 0, rating INTEGER NOT NULL DEFAULT 0, loved INTEGER NOT NULL DEFAULT 0, artist TEXT "
                     "NOT NULL DEFAULT '', title TEXT NOT NULL DEFAULT '', album TEXT NOT NULL DEFAULT '', path TEXT "
                     "NOT NULL DEFAULT ''); INSERT INTO records (key, playcount) VALUES ('old', 7); PRAGMA "
                     "user_version=1;",
                     nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }
    {
        upc::store s;
        s.open(path);
        CHECK(s.get("old") && s.get("old")->playcount == 7 && s.get("old")->subsong == 0);
        CHECK(s.get_meta("key_pattern").empty());
        s.set_meta("key_pattern", "%title%");
        upc::record r = plays(2);
        r.subsong = 3;
        s.put_many({{"new", r}}, {"old"});
        CHECK(!s.get("old") && s.size() == 1);
    }
    {
        upc::store s;
        s.open(path);
        CHECK(s.get_meta("key_pattern") == "%title%");
        CHECK(!s.get("old") && s.get("new") && s.get("new")->subsong == 3 && s.get("new")->playcount == 2);
    }
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
}

static int64_t row_id(const std::string& path, const char* key) {
    sqlite3* db = nullptr;
    sqlite3_open(path.c_str(), &db);
    sqlite3_stmt* q = nullptr;
    sqlite3_prepare_v2(db, "SELECT id FROM records WHERE key = ?", -1, &q, nullptr);
    sqlite3_bind_text(q, 1, key, -1, SQLITE_TRANSIENT);
    int64_t id = sqlite3_step(q) == SQLITE_ROW ? sqlite3_column_int64(q, 0) : -1;
    sqlite3_finalize(q);
    sqlite3_close(db);
    return id;
}

// Records get an integer id on upgrade, and rewriting a record keeps it.
static void test_store_ids() {
    const auto path = (std::filesystem::temp_directory_path() / "upc_ids.db").string();
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm", "-before-ids.bak"}) std::filesystem::remove(path + ext, ec);
    { // a version 2 database: text key only
        sqlite3* db = nullptr;
        sqlite3_open(path.c_str(), &db);
        sqlite3_exec(db,
                     "CREATE TABLE records (key TEXT PRIMARY KEY NOT NULL, first_played INTEGER NOT NULL DEFAULT 0,"
                     "last_played INTEGER NOT NULL DEFAULT 0, added INTEGER NOT NULL DEFAULT 0, playcount INTEGER NOT "
                     "NULL DEFAULT 0, rating INTEGER NOT NULL DEFAULT 0, loved INTEGER NOT NULL DEFAULT 0, artist TEXT "
                     "NOT NULL DEFAULT '', title TEXT NOT NULL DEFAULT '', album TEXT NOT NULL DEFAULT '', path TEXT "
                     "NOT NULL DEFAULT '', subsong INTEGER NOT NULL DEFAULT 0);"
                     "INSERT INTO records (key, playcount) VALUES ('a', 3); INSERT INTO records (key, playcount) VALUES "
                     "('b', 5); PRAGMA user_version=2;",
                     nullptr, nullptr, nullptr);
        sqlite3_close(db);
    }
    int64_t id_a = 0;
    {
        upc::store s;
        s.open(path);
        CHECK(s.size() == 2 && s.get("a")->playcount == 3 && s.get("b")->playcount == 5);
        CHECK(std::filesystem::exists(path + "-before-ids.bak"));
        id_a = row_id(path, "a");
        CHECK(id_a > 0 && row_id(path, "b") > 0 && id_a != row_id(path, "b"));
        s.put_many({{"a", plays(9)}});
        CHECK(s.get("a")->playcount == 9);
    }
    CHECK(row_id(path, "a") == id_a);
    {
        upc::store s; // already upgraded: opens again without another backup or change
        std::filesystem::remove(path + "-before-ids.bak", ec);
        s.open(path);
        CHECK(s.size() == 2 && !std::filesystem::exists(path + "-before-ids.bak"));
    }
    for (auto ext : {"", "-wal", "-shm", "-before-ids.bak"}) std::filesystem::remove(path + ext, ec);
}

// Skips follow the record like plays do.
static void test_store_skips() {
    const auto path = (std::filesystem::temp_directory_path() / "upc_skips.db").string();
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
    {
        upc::store s;
        s.open(path);
        CHECK(s.skip_count("a") == 0 && s.last_skip("a") == 0);
        s.put_many({{"a", plays(0)}, {"b", plays(0)}}, {}, {}, {}, {{"a", 300}, {"a", 100}, {"b", 500}});
        CHECK(s.skip_count("a") == 2 && s.last_skip("a") == 300 && s.skip_count("b") == 1);
        s.put_many({{"a", plays(1)}}); // a rewrite keeps them
        CHECK(s.skip_count("a") == 2);
    }
    {
        upc::store s;
        s.open(path); // loaded from disk
        CHECK(s.skip_count("a") == 2 && s.last_skip("b") == 500);
        // a -> c moves (a removed), b -> d copies (b stays)
        s.put_many({{"c", plays(1)}, {"d", plays(1)}}, {"a"}, {{"a", "c"}, {"b", "d"}});
        CHECK(s.skip_count("a") == 0 && s.skip_count("c") == 2 && s.skip_count("b") == 1 && s.skip_count("d") == 1);
        s.put_many({}, {"c"}); // removed with its record
        CHECK(s.skip_count("c") == 0);
    }
    {
        upc::store s;
        s.open(path);
        CHECK(s.skip_count("c") == 0 && s.skip_count("b") == 1 && s.skip_count("d") == 1);
    }
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
}

// Play history: logged with the record, follows moves, copies on shared keys, goes with removed records.
static void test_csv() {
    using v = std::vector<int64_t>;
    upc::csv_row a{"k,1", plays(3), {1760000000, 1760100000}};
    a.rec.artist = "Say \"hi\"; ok";
    a.rec.title = "Line\nbreak";
    a.rec.path = "E:\\Music\\a.flac";
    a.rec.subsong = 2;
    a.rec.rating = 4;
    a.rec.loved = -1;
    a.rec.added = upc::parse_local_datetime("2024-03-05 07:08:09");
    a.rec.first_played = upc::parse_local_datetime("2024-03-06 07:08:09");
    a.rec.last_played = upc::parse_local_datetime("2025-03-06 07:08:09");
    const upc::csv_row b{"plain", upc::record{}, {}};
    const auto text = upc::records_csv({a, b}, "UTC+03:00");
    CHECK(text.rfind("\xEF\xBB\xBFkey,artist,", 0) == 0);
    CHECK(text.find(",\"added (local, UTC+03:00)\",") != std::string::npos);
    CHECK(text.find("2025-10-09T08:53:20Z|2025-10-10T12:40:00Z") != std::string::npos);

    auto f = upc::parse_records_csv(text);
    CHECK(f.errors.empty() && f.has_plays && f.zone == "UTC+03:00" && f.rows.size() == 2);
    if (f.rows.size() == 2) {
        const auto& r = f.rows[0];
        CHECK(r.key == "k,1" && r.rec.artist == a.rec.artist && r.rec.title == a.rec.title && r.rec.path == a.rec.path);
        CHECK(r.rec.subsong == 2 && r.rec.playcount == 3 && r.rec.rating == 4 && r.rec.loved == -1);
        CHECK(upc::same_stats(r.rec, a.rec) && r.plays == a.plays && r.line == 2);
        CHECK(f.rows[1].key == "plain" && f.rows[1].plays.empty() && f.rows[1].line == 4); // the line break moved it
    }

    // A spreadsheet's re-save: ';', columns moved, unknown ones, no BOM, no plays column.
    f = upc::parse_records_csv("Notes;playcount;key\r\nx;7;a\r\n\r\n;8;b\n");
    CHECK(f.errors.empty() && !f.has_plays && f.zone.empty() && f.rows.size() == 2);
    CHECK(f.rows.size() == 2 && f.rows[0].rec.playcount == 7 && f.rows[1].key == "b" && f.rows[1].line == 4);

    // Bad rows are left out whole, with their line.
    f = upc::parse_records_csv("key,rating,playcount,last_played,plays\n"
                               "a,6,,,\n"
                               "b,,x,,\n"
                               "c,,,16.10.2026 13:05,\n"
                               "d,,,,2026-10-16T11:05:09\n"
                               ",,,,\n"
                               "e,,,,2026-10-16T11:05:09Z|2026-02-30T11:05:09Z\n"
                               "f,,1,,2026-10-16T11:05:09Z|2026-10-16T11:05:09Z\n"
                               "f,,,,\n");
    CHECK(f.rows.size() == 1 && f.errors.size() == 7);
    CHECK(f.rows.size() == 1 && f.rows[0].key == "f" && f.rows[0].plays.size() == 1); // duplicates dropped
    CHECK(!f.errors.empty() && f.errors[0].rfind("line 2: bad rating", 0) == 0 && f.errors.back().rfind("line 9:", 0) == 0);
    CHECK(f.errors.size() == 7 && f.errors[3].find("expected 2026-10-16T11:05:09Z") != std::string::npos);
    f = upc::parse_records_csv("key,plays\na,\"" + std::string(32767, 'x') + "\"\n");
    CHECK(f.rows.empty() && f.errors.size() == 1 && f.errors[0].find("32,767") != std::string::npos);
    // A longer history that no spreadsheet cut comes back whole.
    upc::csv_row most{"most", plays(1600), {}};
    for (int i = 0; i < 1600; ++i) most.plays.push_back(1700000000 + i * 1000);
    f = upc::parse_records_csv(upc::records_csv({most}, "UTC+00:00"));
    CHECK(f.errors.empty() && f.rows.size() == 1 && f.rows[0].plays == most.plays);
    bool threw = false;
    try { upc::parse_records_csv("artist,title\nx,y\n"); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);

    // Adding: histories joined, undated plays not added up, idempotent.
    upc::record ours = plays(5, 100, 300);
    ours.rating = 2;
    upc::csv_row row{"k", plays(4, 50, 400), {50, 200, 400}};
    row.rec.rating = 5;
    auto c = upc::csv_add(ours, {100, 300}, row); // ours: 2 dated + 3 undated; file: 3 dated + 1 undated
    CHECK(c.add_plays == (v{50, 200, 400}) && !c.clear_plays);
    CHECK(c.rec.playcount == 8 && c.rec.first_played == 50 && c.rec.last_played == 400 && c.rec.rating == 2);
    const auto again = upc::csv_add(c.rec, {50, 100, 200, 300, 400}, row);
    CHECK(again.add_plays.empty() && upc::same_stats(again.rec, c.rec));
    c = upc::csv_add(upc::record{}, {}, row); // a new record
    CHECK(c.rec.playcount == 4 && c.add_plays == (v{50, 200, 400}) && c.rec.rating == 5);

    // Overwriting: the file's numbers, empty ones included; the history replaced only when it differs.
    row.rec.rating = 0;
    c = upc::csv_overwrite(ours, {100, 300}, row, true);
    CHECK(c.clear_plays && c.add_plays == (v{50, 200, 400}) && c.rec.playcount == 4 && c.rec.rating == 0);
    CHECK(c.rec.first_played == 50 && c.rec.last_played == 400);
    c = upc::csv_overwrite(ours, {50, 200, 400}, row, true);
    CHECK(!c.clear_plays && c.add_plays.empty());
    c = upc::csv_overwrite(ours, {100, 300}, row, false); // no plays column: history stays
    CHECK(!c.clear_plays && c.add_plays.empty() && c.rec.playcount == 4);
    row.rec.playcount = 1;
    CHECK(upc::csv_overwrite(ours, {}, row, true).rec.playcount == 3); // never below the dated plays

    CHECK(upc::zone_name().rfind("UTC", 0) == 0 && upc::zone_name().size() == 9);
}

static void test_store_plays() {
    const auto path = (std::filesystem::temp_directory_path() / "upc_plays.db").string();
    std::error_code ec;
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
    {
        upc::store s;
        s.open(path);
        s.put_many({{"a", plays(1)}, {"b", plays(1)}}, {}, {}, {{"a", 300}, {"a", 100}, {"b", 500}});
        CHECK((s.play_times("a") == std::vector<int64_t>{100, 300}));
        CHECK(s.plays_since("a", 100) == 2 && s.plays_since("a", 101) == 1 && s.plays_since("a", 301) == 0);
        CHECK(s.plays_since("nobody", 0) == 0 && s.play_times("nobody").empty());
        s.put_many({{"a", plays(2)}}); // a rewrite keeps the history
        CHECK(s.play_times("a").size() == 2);
    }
    {
        upc::store s;
        s.open(path); // loaded from disk
        CHECK((s.play_times("a") == std::vector<int64_t>{100, 300}) && s.play_times("b").size() == 1);
        // a -> c is a move (a removed), b -> d a copy (b stays)
        s.put_many({{"c", plays(2)}, {"d", plays(1)}}, {"a"}, {{"a", "c"}, {"b", "d"}, {"c", "c"}});
        CHECK(s.play_times("a").empty() && s.play_times("c").size() == 2);
        CHECK(s.play_times("b").size() == 1 && s.play_times("d").size() == 1);
        // two records merged into one
        s.put_many({{"d", plays(2)}}, {"c"}, {{"c", "d"}});
        CHECK((s.play_times("d") == std::vector<int64_t>{100, 300, 500}));
    }
    {
        upc::store s;
        s.open(path);
        CHECK((s.play_times("d") == std::vector<int64_t>{100, 300, 500}) && s.play_times("c").empty());
        s.put_many({}, {"d"}); // removed with no move: history goes too
        CHECK(s.play_times("d").empty());
    }
    {
        upc::store s;
        s.open(path);
        CHECK(s.play_times("d").empty() && s.play_times("b").size() == 1 && s.size() == 1);
        s.put_many({{"b", plays(2)}}, {}, {}, {{"b", 700}, {"b", 600}}, {}, {}, {}, {}, nullptr, {"b"}); // replaced
        CHECK((s.play_times("b") == std::vector<int64_t>{600, 700}));
    }
    {
        upc::store s;
        s.open(path);
        CHECK((s.play_times("b") == std::vector<int64_t>{600, 700}));
    }
    for (auto ext : {"", "-wal", "-shm"}) std::filesystem::remove(path + ext, ec);
}

namespace regression {
using namespace upc;
using Dates = std::vector<int64_t>;
using Moves = std::vector<std::pair<std::string, std::string>>;
void check(bool ok, const char* name) {
    if (!ok) std::printf("FAILED: %s\n", name);
    CHECK(ok);
}

void sql(const std::string& path, const char* command) {
    sqlite3* db = nullptr;
    int rc = sqlite3_open(path.c_str(), &db);
    if (rc == SQLITE_OK) rc = sqlite3_exec(db, command, nullptr, nullptr, nullptr);
    std::string error = rc == SQLITE_OK ? "" : sqlite3_errmsg(db);
    sqlite3_close(db);
    if (rc != SQLITE_OK) throw std::runtime_error(error);
}

void movement(const std::string& path, const Moves& moves, const char* dest,
              Dates expected, const char* name) {
    store s;
    s.open(path);
    record a, b;
    a.playcount = 1;
    b.playcount = 2;
    s.put_many({{"A", a}, {"B", b}}, {}, {}, {{"A", 10}, {"B", 20}, {"B", 30}},
               {{"A", 11}, {"B", 21}, {"B", 31}});
    const auto changes = rekey(s.all(), moves);
    s.put_many(changes.puts, changes.removes, moves);
    s.close();
    s.open(path);
    const auto times = s.play_times(dest);
    const auto rec = s.get(dest);
    check(rec && rec->playcount == expected.size() && times == expected &&
          s.skip_count(dest) == expected.size() && s.last_skip(dest) == expected.back() + 1, name);
}

void storage(const std::string& dir) {
    movement(dir + "/simple", {{"A","C"}}, "C", {10}, "Simple move survives reopen");
    movement(dir + "/kept", {{"A","A"},{"A","C"}}, "C", {10}, "A shared original can stay");
    movement(dir + "/split", {{"A","C"},{"A","D"}}, "D", {10}, "Split gives both targets their dates");
    movement(dir + "/swap", {{"A","B"},{"B","A"}}, "A", {20,30}, "Swap reads the original B");
    movement(dir + "/chain", {{"A","B"},{"B","C"}}, "C", {20,30}, "A chain does not send A to C");
    movement(dir + "/duplicate", {{"A","A"},{"A","C"},{"A","C"}}, "C", {10}, "Same move is applied once");

    store s;
    s.open(":memory:");
    s.put_many({{"A",{}},{"B",{}}});
    s.put_lastfm_track("A", {1,false,10,{10}});
    s.put_lastfm_track("B", {1,true,20,{20}});
    const Moves mergeKeys{{"A","B"}};
    const auto changes = rekey(s.all(), mergeKeys);
    s.put_many(changes.puts, changes.removes, mergeKeys);
    const auto merged = s.get_lastfm_track("B");
    check(!merged || merged->times.size() <= merged->playcount, "Last.fm merge keeps a coherent snapshot");
    s.close();

    std::string keys = "ABC";
    do {
        store cycle;
        cycle.open(":memory:");
        cycle.put_many({{"A",plays(1)},{"B",plays(1)},{"C",plays(1)}}, {}, {},
                       {{"A",10},{"B",20},{"C",30}}, {{"A",11},{"B",21},{"C",31}});
        Moves permutation;
        for (size_t i = 0; i < 3; ++i) permutation.emplace_back(std::string(1, "ABC"[i]), std::string(1, keys[i]));
        const auto change = rekey(cycle.all(), permutation);
        cycle.put_many(change.puts, change.removes, permutation);
        for (int64_t i = 0; i < 3; ++i) {
            const std::string dest(1, keys[size_t(i)]);
            CHECK(cycle.play_times(dest) == Dates{10 * (i + 1)});
            CHECK(cycle.skip_count(dest) == 1 && cycle.last_skip(dest) == 10 * (i + 1) + 1);
        }
    } while (std::next_permutation(keys.begin(), keys.end()));

    const auto path = dir + "/v1";
    sql(path, "CREATE TABLE records(key TEXT PRIMARY KEY,first_played INT,last_played INT,added INT,"
              "playcount INT,rating INT,loved INT,artist TEXT,title TEXT,album TEXT,path TEXT);"
              "INSERT INTO records VALUES('A',1,2,1,7,2,0,'a','t','x','p');"
              "PRAGMA user_version=1; CREATE TABLE records_new(x);");
    bool blocked = false;
    try { s.open(path); } catch (const std::runtime_error&) {
        blocked = true;
    }
    check(blocked, "Migration fixture stops inside schema rebuild");
    s.close();
    sql(path, "DROP TABLE records_new");
    try { s.open(path); } catch (const std::runtime_error&) {
    }
    check(s.is_open() && s.get("A") && s.get("A")->playcount == 7, "Migration is retryable after failure");
    s.close();
    // The failed attempt's backup contains the injected obstruction. The retry's copy must open as clean v1.
    s.open(path + "-before-ids.bak.1");
    CHECK(s.get("A") && s.get("A")->playcount == 7);
    s.close();

    const auto queue = dir + "/queue";
    s.open(queue);
    sql(queue, "CREATE TRIGGER refuse BEFORE INSERT ON lb_pending WHEN NEW.track='T2' BEGIN "
               "SELECT RAISE(ABORT,'test failure'); END");
    bool refused = false;
    try { s.queue_love({{"A","T","",1}, {"A","T2","",1}}); } catch (const std::runtime_error&) { refused = true; }
    s.close();
    s.open(queue);
    check(refused && s.pending_loves().empty() && !s.lb_score({match_key("A","T")}),
          "Failed queue insert also rolls back the optimistic marks, the earlier tracks' too");
}

void feedback_and_sync() {
    store s;
    s.open(":memory:");
    const std::string x = "12345678-1000-4000-8000-000000000001";
    const std::string y = "12345678-1000-4000-8000-000000000002";
    const auto key = match_key("A","T");
    s.set_loved({{"A","T","",x}}, {{"A","T","",y}});
    check(s.lb_score({},y) == -1, "The hated recording exists by ID");
    check(s.lb_score({key},y) == -1, "Exact hate wins over another recording's name");
    mark(s, "A", "T", x, 0);
    check(s.lb_score({},y) == -1, "Clearing one ID preserves the other");
    const pending_love first{"A","T",x,1};
    s.queue_love({first});
    const auto old = s.pending_loves().front();
    s.queue_love({{"A","T",y,1}});
    check(s.pending_loves().size() == 2, "Two distinct recordings can wait independently");
    check(s.finish_love(old), "Exact ID acknowledgement succeeds");
    const auto pending = s.pending_loves();
    check(pending.size() == 1 && pending.front().mbid == y, "Old acknowledgement cannot consume the other ID");

    s.add_listens({{"A","T","old","",10}});
    s.add_listens({{"A","T","new",x,10}});
    check(s.listens_total() == 1 && s.album_listens("A","new") == 1 && s.listen_times({},x) == Dates{10},
          "Resync applies corrected metadata without duplicating a listen");

    std::vector<lastfm_row> remote{{"A","T","",x,11},{"A","T","",x,12},{"A","T","",x,13}};
    s.add_listens(remote);
    const auto preview = s.preview_listens(remote, true);
    check(preview.gone == 1 && preview.remove, "One removal is allowed at preview");
    s.add_listens({{"A","T","",x,14}});
    bool stale = false;
    try { s.apply_listens(remote, preview); } catch (const std::runtime_error&) { stale = true; }
    check(stale && s.listens_total() == 5 && s.listens_latest() == 14, "Stale preview cannot delete a new listen");
}

// One song, no id in the file, several recordings on ListenBrainz: the marks they agree on count.
void several_recordings() {
    store s;
    s.open(":memory:");
    const auto key = match_key("A","T"), other = match_key("A","T (live)");
    using targets = std::vector<std::pair<std::string, int>>;
    auto press = [&](int score) {
        std::vector<pending_love> loves;
        for (const auto& [id, target] : s.feedback_targets({key}, score)) loves.push_back({"A","T",id,target});
        s.queue_love(loves);
    };
    s.add_listens({{"A","T","","x",1}, {"A","T","","y",2}, {"A","T","","y",3}});
    s.set_loved({{"A","T","","v"}, {"A","T","","w"}}, {});
    CHECK(!s.listen_mbid({key}) && s.lb_score({key}) == 1);
    check(!s.lb_score({key},"x"), "A track with its own id does not borrow another recording's mark");
    CHECK((s.feedback_targets({key}, 1) == targets{{"y",1}}));
    CHECK((s.feedback_targets({key}, 0) == targets{{"v",0},{"w",0}}));
    press(0);
    check(!s.lb_score({key}) && s.pending_loves().size() == 2, "Unlove clears every recording of the song");
    press(1);
    CHECK(s.lb_score({key}) == 1 && s.lb_score({},"y") == 1 && !s.lb_score({},"x"));

    s.set_loved({{"A","T","","y"}}, {{"A","T","","w"}});
    for (const auto& p : s.pending_loves()) s.finish_love(p);
    s.set_loved({{"A","T","","y"}}, {{"A","T","","w"}});
    check(!s.lb_score({key}), "Recordings that disagree show no mark");
    press(-1);
    check(s.lb_score({key}) == -1 && s.lb_score({},"y") == -1, "Hate replaces the love");
    press(1);
    check(s.lb_score({key}) == 1 && !s.lb_score({},"w"), "Love clears the hate on the other recording");

    // Loved on ListenBrainz under another name; only the listens' ids tie the two.
    s.add_listens({{"A","T (live)","","l1",4}, {"A","T (live)","","l2",5}});
    CHECK(!s.lb_score({other}));
    s.set_loved({{"A","T","","l2"}}, {});
    CHECK(s.lb_score({other}) == 1 && (s.feedback_targets({other}, 0) == targets{{"l2",0}}));

    // Import loved tracks: the downloaded list by name or by a listen's id, unless a recording is hated.
    CHECK(s.loved_in({key}, {key}, {"y"}) && s.loved_in({other}, {}, {"l2"}) && !s.loved_in({other}, {key}, {"y"}));
    for (const auto& p : s.pending_loves()) s.finish_love(p);
    s.set_loved({}, {{"A","T","","y"}});
    check(!s.loved_in({key}, {key}, {"x"}), "A hated recording keeps the song out of the import");
    check(s.loved_in({key}, {key}, {"y"}), "The downloaded list is newer than a hate stored here");
}

// A correction changes the loaded copy in place: it must end up as a fresh load of the file would.
void corrected_listens(const std::string& path) {
    store s;
    s.open(path);
    s.add_listens({{"A","T","one","x",10}, {"A","T","one","",20}, {"A","T","","x",30}, {"B","T","two","x",20}, {"D","T","","p",50}});
    std::vector<lastfm_row> corrected;
    // An id replaced, a release and an id at once, a release, no change, a new listen corrected in the same call.
    const auto fresh = s.add_listens({{"A","T","one","y",10}, {"a","t","new","x",20}, {"A","T","new","",30}, {"B","T","two","x",20},
                                      {"D","T","","q",50}, {"C","T","","",40}, {"C","T","three","z",40}}, nullptr, &corrected);
    CHECK(fresh == 1 && corrected.size() == 10 && corrected[0].mbid == "y" && corrected[1].mbid == "x");
    CHECK(s.album_listens("A","one") == 1 && s.album_listens("A","new") == 2 && s.album_listens("C","three") == 1);
    CHECK(s.listen_times({},"x") == Dates({20,30}) && s.listen_times({},"y") == Dates{10} && s.listen_times({},"p").empty());
    CHECK(s.listen_mbid({match_key("D","T")}) == "q" && !s.listen_mbid({match_key("A","T")}));
    auto state = [&] {
        std::vector<std::string> ids;
        for (auto artist : {"A", "B", "C", "D"}) ids.push_back(s.listen_mbid({match_key(artist,"T")}).value_or("several"));
        std::vector<size_t> counts{s.listens_total(), s.artist_listens("A"), s.album_listens("A","one"), s.album_listens("A","new"),
                                   s.album_listens("B","two"), s.album_listens("C","three")};
        std::vector<Dates> times{s.listen_times({match_key("A","T")})};
        for (auto id : {"x", "y", "z", "p", "q"}) times.push_back(s.listen_times({}, id));
        return std::make_tuple(ids, counts, times, s.listens_latest());
    };
    const auto live = state();
    s.close();
    s.open(path);
    check(live == state(), "Corrected listens match a fresh load");
}

void parsers_and_clock() {
    check(!parse_track_scrobbles("{}").error.empty(), "Last.fm rejects missing root");
    check(!parse_track_scrobbles(R"({"trackscrobbles":{"@attr":{"totalPages":"1","total":"2"}}})").error.empty(),
          "Last.fm rejects missing track list with positive total");
    check(!parse_track_info(R"({"track":null})").error.empty(), "Last.fm rejects a null track");
    check(!parse_listens(R"({"payload":{"listens":[{"listened_at":1,"track_metadata":{"artist_name":"A","track_name":"T"}},"bad"]}})").error.empty(),
          "Invalid listen item cannot silently truncate the page");
    check(!parse_feedback(R"({"feedback":["bad"],"total_count":1})").error.empty(),
          "Invalid feedback cannot become an empty successful page");
    check(match_key("Кино","A") == match_key("кино","A"), "External matches ignore Cyrillic case");
    check(parse_local_datetime("2024-02-30 14:15:00") == 0, "Import rejects an impossible date");
    check(backups_to_prune({"ultimate_playcount-auto-00000000-ABCDEF.db",
                            "ultimate_playcount-auto-20261216-012345.db"},1).empty(),
          "Malformed backup names are kept");
    play_counter c;
    c.start(1,2,0,0);
    check(!c.finish(play_counter::end_reason::stopped, 0), "An immediate manual stop of a 2s track earns no play");
    c.start(threshold_for(count_mode::track_end,0,180),180,0,0);
    c.on_seek(178);
    check(!c.finish(play_counter::end_reason::stopped, 0), "Seeking near the end then manually stopping is not EOF");
    c.start(5,10,0,0);
    for (int i = 1; i <= 5; ++i) c.on_time(i,5);
    check(c.logged(), "Five one-second callbacks delivered together count five seconds");
}


void extra(const std::string& dir) {
    play_counter c;
    c.start(5, 5, 0.1, 0);
    for (int i = 1; i < 5; ++i) c.on_time(i, i);
    CHECK(c.finish(play_counter::end_reason::eof, 5));
    c.start(5, 5, 0, 0);
    c.on_time(1, 1);
    CHECK(c.finish(play_counter::end_reason::eof, 5));
    c.start(5, 10, 0, 0);
    c.on_time(1, 1);
    c.on_pause(true, 1);
    c.on_pause(false, 80);
    CHECK(!c.on_time(6, 81));
    CHECK(c.listened() <= 2.5);
    CHECK(is_fatal_error(33));
    CHECK(!parse_track_info(R"({"error":6,"message":"The artist you supplied could not be found"})").found);
    CHECK(parse_call(R"({"session":{"name":"A","key":"value"}})", "$.session.key").user == "A");
    CHECK(token_owner(R"({"valid":true,"user_name":"A"})") == "A");
    CHECK(token_owner(R"({"valid":false,"user_name":"A"})").empty());
    CHECK(feedback_accepted(R"({"status":"ok"})"));
    CHECK(!feedback_accepted(R"({"error":"not accepted","ok":false})"));
    CHECK(!feedback_accepted(R"({"error":"bad","status":"ok"})"));
    CHECK(!feedback_accepted("{"));
    store s;
    s.open(":memory:");
    s.put_many({{"A", {}}});
    const auto before = s.revision();
    record newer;
    newer.playcount = 6;
    s.put_many({{"A",newer}}, {}, {}, {{"A",900}});
    bool stale = false;
    try { s.put_many({{"A",{}}}, {}, {}, {}, {}, before); }
    catch (const std::runtime_error&) { stale = true; }
    CHECK(stale && s.get("A")->playcount == 6 && s.play_times("A") == Dates{900});
    bool refused = false;
    try { s.put_many({{"",{}}}, {"A"}, {{"A",""}}); }
    catch (const std::runtime_error&) { refused = true; }
    CHECK(refused && s.get("A") && s.play_times("A") == Dates{900});
    s.put_many({{"A",newer}}, {}, {}, {}, {}, s.revision(), "pattern", {{"A",{1,false,10,{10}}}});
    CHECK(s.get_meta("key_pattern") == "pattern");
    CHECK(s.set_lastfm_loved("A", true) && s.get_lastfm_track("A")->times == Dates{10});
    // A Last.fm lookup in the background (a new record, then its numbers) doesn't refuse a tag edit or an import
    // under way, and the numbers it brought stay.
    s.put_many({{"old", newer}}, {}, {}, {{"old", 900}});
    const auto during = s.revision();
    s.add_if_missing("looked up", {});
    s.put_lastfm_track("looked up", {3, false, 50, {50}});
    s.put_many({{"new", newer}}, {"old"}, {{"old", "new"}}, {}, {}, during);
    CHECK(!s.get("old") && s.get("new")->playcount == 6 && s.play_times("new") == Dates{900});
    s.put_many({{"looked up", newer}}, {}, {}, {}, {}, s.revision(), {},
               {{"looked up", {1, false, 0, {10}}}, {"new", {2, false, 0, {20}}}});
    CHECK(s.get("looked up")->playcount == 6 && s.get_lastfm_track("looked up")->times == Dates{50});
    CHECK(s.get_lastfm_track("new")->times == Dates{20});
    s.bind_account(true, "A", false);
    s.queue_love({{"A","T","id",1}});
    auto pending = s.pending_loves().front();
    s.queue_love({{"A","T","id",1}});
    CHECK(!s.finish_love(pending));
    s.add_listens({{"A","T","","id",30}});
    s.bind_account(true, "B", true);
    CHECK(s.pending_loves().empty() && !s.listens_total() && s.get_meta("lb_user") == "B");
    CHECK(s.get_lastfm_track("A")->loved && s.get("A")->playcount == 6);
    s.bind_account(false, "B", true);
    CHECK(!s.get_lastfm_track("A") && s.get("A")->playcount == 6);
    s.close();

    const auto db = dir + "/upgrade";
    s.open(db);
    s.close();
    sql(db, "DROP TABLE lb_pending; CREATE TABLE lb_pending(mkey TEXT PRIMARY KEY, mbid TEXT, artist TEXT, track TEXT, love INT);"
            "INSERT INTO lb_pending VALUES('Кино'||char(31)||'t','X','Кино','T',1);"
            "INSERT INTO lb_loved VALUES('Кино'||char(31)||'t','X',1);"
            "INSERT INTO listens VALUES('Кино'||char(31)||'t',1,'Кино','T','','X');"
            "PRAGMA user_version=3;");
    s.open(db);
    const auto name = match_key("кино", "t");
    CHECK(s.listen_times({name}) == Dates{1} && s.lb_score({name}) == 1);
    CHECK(s.pending_loves().size() == 1 && s.finish_love(s.pending_loves().front()));
    s.close();
    sql(db, "PRAGMA user_version=99;");
    refused = false;
    try { s.open(db); } catch (const std::runtime_error&) { refused = true; }
    CHECK(refused && !s.is_open());
}

void run() {
    const auto dir = "upc-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    if (!std::filesystem::create_directory(dir)) throw std::runtime_error("Need a fresh test directory");
    storage(dir);
    feedback_and_sync();
    several_recordings();
    corrected_listens(dir + "/corrected");
    parsers_and_clock();
    extra(dir);
    std::filesystem::remove_all(dir);
}
} // namespace regression

int main() {
    test_threshold();
    test_track_end_mode();
    test_basic_logging();
    test_refresh_does_not_reset();
    test_skips();
    test_backward_seek_adds_nothing();
    test_forward_seek_not_credited();
    test_unreported_jump_capped_by_real_time();
    test_busy_foobar_still_counts();
    test_backward_tick_without_seek();
    test_stop_and_new_track_reset();
    test_threshold_equals_length();
    test_finish_far_from_end();
    test_fractional_ticks();
    test_resume_mid_track();
    test_reannounce_mid_song();
    test_refresh_sequence();
    test_time_format();
    test_merge();
    test_combine();
    test_rekey();
    test_scan_for_cleanup();
    test_pick_auto_clean();
    test_backups_to_prune();
    test_remove_last_play();
    test_parse_datetime();
    test_parse_played_times();
    test_csv();
    test_lastfm_parse();
    test_lastfm_store();
    test_listenbrainz();
    test_lastfm_signed_calls();
    test_listenbrainz_loved();
    try {
        regression::run();
        test_read_playcount2003();
        test_read_foo_playcount_ids();
        test_foo_playcount_export();
        test_store();
        test_store_v2();
        test_play_totals();
        test_swap_database();
        test_store_ids();
        test_store_plays();
        test_store_skips();
    } catch (std::exception& e) {
        std::printf("FAILED store: %s\n", e.what());
        ++g_failed;
    }
    std::printf(g_failed ? "%d check(s) failed\n" : "All tests passed\n", g_failed);
    return g_failed ? 1 : 0;
}
