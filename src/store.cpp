#include "store.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <locale>
#include <codecvt>
#endif
#include <filesystem>
#include <map>
#include <set>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <tuple>
#include <unordered_set>

#include "../third_party/sqlite/sqlite3.h"

namespace upc {

namespace {

struct statement {
    sqlite3_stmt* s = nullptr;
    statement(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &s, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("SQLite prepare failed: ") + sqlite3_errmsg(db));
    }
    void run() {
        const int rc = sqlite3_step(s);
        sqlite3_reset(s);
        if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(sqlite3_db_handle(s)));
    }
    bool next() {
        const int rc = sqlite3_step(s);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(sqlite3_db_handle(s)));
        return rc == SQLITE_ROW;
    }
    ~statement() { sqlite3_finalize(s); }
};

std::string column_text(sqlite3_stmt* s, int col) {
    const auto* p = sqlite3_column_text(s, col);
    return p ? reinterpret_cast<const char*>(p) : "";
}

} // namespace

void store::open(const std::string& utf8_path) {
    std::lock_guard lock(m_lock);
    if (m_db) throw std::runtime_error("database already open");
    if (sqlite3_open_v2(utf8_path.c_str(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        std::string err = m_db ? sqlite3_errmsg(m_db) : "out of memory";
        sqlite3_close(m_db);
        m_db = nullptr;
        throw std::runtime_error("cannot open " + utf8_path + ": " + err);
    }
    try {
        sqlite3_busy_timeout(m_db, 2000);
        // Rollback journal, not WAL: no -wal / -shm files next to the database, so the .db alone is always the whole
        // database. Reads come from the in-memory copy, so WAL's concurrent reads would buy nothing. FULL: in this
        // mode NORMAL could corrupt the file on a power loss.
        exec("PRAGMA journal_mode=DELETE");
        exec("PRAGMA synchronous=FULL");
        int version;
        {
            statement v(m_db, "PRAGMA user_version");
            if (!v.next()) throw std::runtime_error("Missing schema version");
            version = sqlite3_column_int(v.s, 0);
        }
        if (version > 4) throw std::runtime_error("This database needs a newer Ultimate Playcount");
        if (version < 4 && utf8_path != ":memory:") {
            bool existing;
            {
                statement q(m_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='records'");
                existing = q.next();
            }
            if (existing) {
                const auto base = utf8_path + (version < 3 ? "-before-ids.bak" : "-before-v4.bak");
                auto copy = base;
                for (unsigned i = 1; std::filesystem::exists(std::filesystem::path(reinterpret_cast<const char8_t*>(copy.c_str()))); ++i)
                    copy = base + "." + std::to_string(i);
                statement b(m_db, "VACUUM INTO ?");
                sqlite3_bind_text(b.s, 1, copy.c_str(), -1, SQLITE_TRANSIENT);
                b.run();
            }
        }
        exec("BEGIN IMMEDIATE");
        exec("CREATE TABLE IF NOT EXISTS records ("
             "id INTEGER PRIMARY KEY,"
             "key TEXT NOT NULL UNIQUE,"
             "first_played INTEGER NOT NULL DEFAULT 0,"
             "last_played INTEGER NOT NULL DEFAULT 0,"
             "added INTEGER NOT NULL DEFAULT 0,"
             "playcount INTEGER NOT NULL DEFAULT 0,"
             "rating INTEGER NOT NULL DEFAULT 0,"
             "loved INTEGER NOT NULL DEFAULT 0,"
             "artist TEXT NOT NULL DEFAULT '',"
             "title TEXT NOT NULL DEFAULT '',"
             "album TEXT NOT NULL DEFAULT '',"
             "path TEXT NOT NULL DEFAULT '',"
             "subsong INTEGER NOT NULL DEFAULT 0)");
        exec("CREATE TABLE IF NOT EXISTS meta (name TEXT PRIMARY KEY NOT NULL, value TEXT NOT NULL)");
        if (version < 3) {
            auto has = [&](const char* name) {
                statement c(m_db, "SELECT 1 FROM pragma_table_info('records') WHERE name=?");
                sqlite3_bind_text(c.s, 1, name, -1, SQLITE_TRANSIENT);
                return c.next();
            };
            if (!has("subsong")) exec("ALTER TABLE records ADD COLUMN subsong INTEGER NOT NULL DEFAULT 0");
            if (!has("id")) {
                exec("CREATE TABLE records_new (id INTEGER PRIMARY KEY, key TEXT NOT NULL UNIQUE,"
                     "first_played INTEGER NOT NULL DEFAULT 0, last_played INTEGER NOT NULL DEFAULT 0,"
                     "added INTEGER NOT NULL DEFAULT 0, playcount INTEGER NOT NULL DEFAULT 0,"
                     "rating INTEGER NOT NULL DEFAULT 0, loved INTEGER NOT NULL DEFAULT 0,"
                     "artist TEXT NOT NULL DEFAULT '', title TEXT NOT NULL DEFAULT '',"
                     "album TEXT NOT NULL DEFAULT '', path TEXT NOT NULL DEFAULT '',"
                     "subsong INTEGER NOT NULL DEFAULT 0)");
                exec("INSERT INTO records_new (key,first_played,last_played,added,playcount,rating,loved,artist,"
                     "title,album,path,subsong) SELECT key,first_played,last_played,added,playcount,rating,loved,"
                     "artist,title,album,path,subsong FROM records");
                exec("DROP TABLE records");
                exec("ALTER TABLE records_new RENAME TO records");
            }
        }
        // One row per logged play. Refers to the record by id, so a re-key never rewrites history.
        exec("CREATE TABLE IF NOT EXISTS plays (rec INTEGER NOT NULL, played_at INTEGER NOT NULL)");
        exec("CREATE INDEX IF NOT EXISTS plays_by_rec ON plays (rec, played_at)");
        exec("CREATE TABLE IF NOT EXISTS skips (rec INTEGER NOT NULL, skipped_at INTEGER NOT NULL)");
        exec("CREATE INDEX IF NOT EXISTS skips_by_rec ON skips (rec, skipped_at)");
        exec("DROP TABLE IF EXISTS lastfm_plays"); // the history download of 0.6 / 0.7, replaced by per-track numbers
        exec("CREATE TABLE IF NOT EXISTS lastfm_tracks (rec INTEGER PRIMARY KEY, playcount INTEGER NOT NULL,"
             "loved INTEGER NOT NULL DEFAULT 0, fetched_at INTEGER NOT NULL)");
        exec("CREATE TABLE IF NOT EXISTS listens (mkey TEXT NOT NULL, played_at INTEGER NOT NULL,"
             "artist TEXT NOT NULL, track TEXT NOT NULL, release TEXT NOT NULL DEFAULT '', mbid TEXT NOT NULL DEFAULT '',"
             "PRIMARY KEY (mkey, played_at)) WITHOUT ROWID");
        // score: 1 = loved, -1 = hated (ListenBrainz's own scale).
        exec("CREATE TABLE IF NOT EXISTS lb_loved (mkey TEXT NOT NULL, mbid TEXT NOT NULL, score INTEGER NOT NULL "
             "DEFAULT 1, PRIMARY KEY (mkey, mbid)) WITHOUT ROWID");
        {
            statement c(m_db, "SELECT COUNT(*) FROM pragma_table_info('lb_loved') WHERE name = 'score'");
            if (c.next() && !sqlite3_column_int(c.s, 0))
                exec("ALTER TABLE lb_loved ADD COLUMN score INTEGER NOT NULL DEFAULT 1"); // before 0.18: loved only
        }
        if (version < 4) migrate_names();
        exec("CREATE TABLE IF NOT EXISTS lastfm_track_plays (rec INTEGER NOT NULL, played_at INTEGER NOT NULL,"
             "PRIMARY KEY (rec, played_at)) WITHOUT ROWID");

        if (version < 4) exec("PRAGMA user_version=4");
        exec("COMMIT");
        ++m_revision;
        ++m_listen_revision;
        statement q(m_db, "SELECT key,first_played,last_played,added,playcount,rating,loved,artist,title,album,path,"
                          "subsong FROM records");
        int rc;
        while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
            record r;
            r.first_played = sqlite3_column_int64(q.s, 1);
            r.last_played = sqlite3_column_int64(q.s, 2);
            r.added = sqlite3_column_int64(q.s, 3);
            r.playcount = static_cast<uint32_t>(sqlite3_column_int64(q.s, 4));
            r.rating = static_cast<uint32_t>(sqlite3_column_int64(q.s, 5));
            r.loved = sqlite3_column_int(q.s, 6);
            r.artist = column_text(q.s, 7);
            r.title = column_text(q.s, 8);
            r.album = column_text(q.s, 9);
            r.path = column_text(q.s, 10);
            r.subsong = static_cast<uint32_t>(sqlite3_column_int64(q.s, 11));
            m_records.emplace(column_text(q.s, 0), std::move(r));
        }
        if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
        load_plays();
        load_skips();
        load_lastfm();
        load_listens();
        load_loved();
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(m_db);
        m_db = nullptr;
        m_records.clear();
        m_plays.clear();
        m_skips.clear();
        m_lastfm.clear();
        m_listens.clear();
        m_listens_mbid.clear();
        m_listen_ids.clear();
        m_artist_listens.clear();
        m_album_listens.clear();
        m_loved.clear();
        m_loved_mbid.clear();
        m_hated.clear();
        m_hated_mbid.clear();
        throw;
    }
}

void store::close() {
    std::lock_guard lock(m_lock);
    if (m_db) sqlite3_close(m_db);
    m_db = nullptr;
    m_records.clear();
    m_plays.clear();
    m_skips.clear();
    m_lastfm.clear();
    m_listens.clear();
    m_listens_mbid.clear();
    m_listen_ids.clear();
    m_listens_total = 0;
    m_listens_latest = 0;
    m_artist_listens.clear();
    m_album_listens.clear();
    m_loved.clear();
    m_loved_mbid.clear();
    m_hated.clear();
    m_hated_mbid.clear();
    m_feedback_ids.clear();
}

bool store::is_open() const {
    std::lock_guard lock(m_lock);
    return m_db != nullptr;
}

std::optional<record> store::get(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_records.find(key);
    if (it == m_records.end()) return std::nullopt;
    return it->second;
}

std::optional<record> store::get_stats(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_records.find(key);
    if (it == m_records.end()) return std::nullopt;
    const record& r = it->second;
    record out;
    out.first_played = r.first_played;
    out.last_played = r.last_played;
    out.added = r.added;
    out.playcount = r.playcount;
    out.rating = r.rating;
    out.loved = r.loved;
    return out;
}

size_t store::size() const {
    std::lock_guard lock(m_lock);
    return m_records.size();
}


uint64_t store::revision() const {
    std::lock_guard lock(m_lock);
    return m_revision;
}

void store::transfer_history(const std::vector<std::pair<std::string, std::string>>& moves,
                             const std::unordered_set<std::string>& gone) {
    // All reads use the original in-memory snapshot, including chains and swaps.
    std::map<std::string, std::set<std::string>> sources, targets;
    for (const auto& [from, to] : moves) {
        if (!m_records.count(from)) continue;
        if (to.empty()) throw std::runtime_error("Empty move destination");
        targets[from].insert(to);
        if (from != to) sources[to].insert(from);
    }
    statement id(m_db, "SELECT id FROM records WHERE key=?");
    statement clear_p(m_db, "DELETE FROM plays WHERE rec=?");
    statement clear_s(m_db, "DELETE FROM skips WHERE rec=?");
    statement clear_t(m_db, "DELETE FROM lastfm_tracks WHERE rec=?");
    statement clear_d(m_db, "DELETE FROM lastfm_track_plays WHERE rec=?");
    statement play(m_db, "INSERT INTO plays VALUES(?,?)");
    statement skip(m_db, "INSERT INTO skips VALUES(?,?)");
    std::vector<std::pair<std::string, lastfm_track>> snapshots;
    for (auto& [to, froms] : sources) {
        sqlite3_bind_text(id.s, 1, to.c_str(), -1, SQLITE_TRANSIENT);
        if (!id.next() || gone.count(to)) throw std::runtime_error("Missing move destination");
        const auto dest = sqlite3_column_int64(id.s, 0);
        sqlite3_reset(id.s);
        if (m_records.count(to) && (!targets.count(to) || targets.at(to).count(to))) froms.insert(to);
        for (auto* q : {&clear_p, &clear_s, &clear_t, &clear_d}) {
            sqlite3_bind_int64(q->s, 1, dest);
            q->run();
        }
        for (const auto& from : froms) {
            auto copy = [&](const auto& history, statement& q) {
                const auto it = history.find(from);
                if (it == history.end()) return;
                for (auto at : it->second) {
                    sqlite3_bind_int64(q.s, 1, dest);
                    sqlite3_bind_int64(q.s, 2, at);
                    q.run();
                }
            };
            copy(m_plays, play);
            copy(m_skips, skip);
            // A shared original keeps its snapshot. Ambiguous merges need a fresh lookup.
            if (froms.size() == 1 && targets.at(from).size() == 1 &&
                (gone.count(from) || sources.count(from)) && m_lastfm.count(from))
                snapshots.emplace_back(to, m_lastfm.at(from));
        }
    }
    if (!snapshots.empty()) write_snapshots(snapshots);
}

void store::put_many(const std::vector<std::pair<std::string, record>>& recs, const std::vector<std::string>& removes,
                     const std::vector<std::pair<std::string, std::string>>& moves,
                     const std::vector<std::pair<std::string, int64_t>>& new_plays,
                     const std::vector<std::pair<std::string, int64_t>>& new_skips,
                     std::optional<uint64_t> expected, const std::string& pattern,
                     const std::vector<std::pair<std::string, lastfm_track>>& snapshots, bool* committed,
                     const std::vector<std::string>& clear_plays) {
    std::lock_guard lock(m_lock);
    for (const auto& pair : snapshots)
        if (m_lastfm.count(pair.first)) throw std::runtime_error("Last.fm updated during import. Review the changes again.");
    if (expected && *expected != m_revision)
        throw std::runtime_error("Records changed during the preview. Please review the changes again.");
    for (const auto& pair : recs)
        if (pair.first.find_first_not_of(" \t\r\n") == std::string::npos) throw std::runtime_error("Empty record key");
    std::unordered_set<std::string> put_keys;
    for (auto& r : recs) put_keys.insert(r.first);
    std::unordered_set<std::string> gone;
    for (auto& key : removes)
        if (!put_keys.count(key)) gone.insert(key);

    auto step = [&](sqlite3_stmt* q) {
        if (sqlite3_step(q) != SQLITE_DONE)
            throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
        sqlite3_reset(q);
    };
    exec("BEGIN");
    try {
        // Prepared once per batch: a library-sized batch is tens of thousands of rows.
        // An upsert, not INSERT OR REPLACE: a replace would delete the row and give it a new id.
        statement ins(m_db, "INSERT INTO records "
                            "(key,first_played,last_played,added,playcount,rating,loved,artist,title,album,path,subsong) "
                            "VALUES (?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(key) DO UPDATE SET "
                            "first_played=excluded.first_played,last_played=excluded.last_played,"
                            "added=excluded.added,playcount=excluded.playcount,rating=excluded.rating,"
                            "loved=excluded.loved,artist=excluded.artist,title=excluded.title,"
                            "album=excluded.album,path=excluded.path,subsong=excluded.subsong");
        for (auto& [key, rec] : recs) write_row(ins.s, key, rec);

        if (!moves.empty()) transfer_history(moves, gone);
        if (!pattern.empty()) write_meta("key_pattern", pattern);
        if (!snapshots.empty()) write_snapshots(snapshots);
        statement del_plays(m_db, "DELETE FROM plays WHERE rec = (SELECT id FROM records WHERE key = ?1)");
        statement del_skips(m_db, "DELETE FROM skips WHERE rec = (SELECT id FROM records WHERE key = ?1)");
        statement del_lf_plays(m_db, "DELETE FROM lastfm_track_plays WHERE rec = (SELECT id FROM records WHERE key = ?1)");
        statement del_lf(m_db, "DELETE FROM lastfm_tracks WHERE rec = (SELECT id FROM records WHERE key = ?1)");
        statement del(m_db, "DELETE FROM records WHERE key = ?1");
        for (auto& key : gone) {
            for (auto* q : {del_plays.s, del_skips.s, del_lf_plays.s, del_lf.s}) {
                sqlite3_bind_text(q, 1, key.c_str(), -1, SQLITE_TRANSIENT);
                step(q);
            }
            sqlite3_bind_text(del.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            step(del.s);
        }
        for (auto& key : clear_plays) {
            sqlite3_bind_text(del_plays.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            step(del_plays.s);
        }
        statement add_play(m_db, "INSERT INTO plays (rec, played_at) SELECT id, ?2 FROM records WHERE key = ?1");
        for (auto& [key, at] : new_plays) {
            sqlite3_bind_text(add_play.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(add_play.s, 2, at);
            step(add_play.s);
        }
        statement add_skip(m_db, "INSERT INTO skips (rec, skipped_at) SELECT id, ?2 FROM records WHERE key = ?1");
        for (auto& [key, at] : new_skips) {
            sqlite3_bind_text(add_skip.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(add_skip.s, 2, at);
            step(add_skip.s);
        }
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    if (committed) *committed = true;
    ++m_revision;
    cache_snapshots(snapshots);
    for (auto& key : gone) m_records.erase(key);
    for (auto& [key, rec] : recs) m_records[key] = rec;
    if (!moves.empty()) {
        // A re-key, a merge or a tag edit: re-read the history of the keys involved, not the whole database.
        std::unordered_set<std::string> touched(gone);
        for (auto& [from, to] : moves) touched.insert({from, to});
        for (auto& [key, at] : new_plays) touched.insert(key);
        for (auto& [key, at] : new_skips) touched.insert(key);
        touched.insert(clear_plays.begin(), clear_plays.end());
        reload_history(touched);
        return;
    }
    for (auto& key : gone) {
        m_plays.erase(key);
        m_skips.erase(key);
        m_lastfm.erase(key);
    }
    for (auto& [key, at] : new_skips) {
        auto& times = m_skips[key];
        times.insert(std::upper_bound(times.begin(), times.end(), at), at);
    }
    for (auto& key : clear_plays) m_plays.erase(key);
    for (auto& [key, at] : new_plays) {
        auto& times = m_plays[key];
        times.insert(std::upper_bound(times.begin(), times.end(), at), at);
    }
}

void store::add_if_missing(const std::string& key, const record& rec) {
    std::lock_guard lock(m_lock);
    if (m_records.count(key)) return;
    if (!m_db) throw std::runtime_error("database not open");
    statement ins(m_db, "INSERT OR IGNORE INTO records "
                        "(key,first_played,last_played,added,playcount,rating,loved,artist,title,album,path,subsong) "
                        "VALUES (?,?,?,?,?,?,?,?,?,?,?,?)");
    write_row(ins.s, key, rec);
    ++m_revision;
    m_records.emplace(key, rec);
}

void store::reload_history(const std::unordered_set<std::string>& keys) {
    const char* by_key = "(SELECT id FROM records WHERE key = ?1)";
    statement plays(m_db, (std::string("SELECT played_at FROM plays WHERE rec = ") + by_key + " ORDER BY played_at").c_str());
    statement skips(m_db, (std::string("SELECT skipped_at FROM skips WHERE rec = ") + by_key + " ORDER BY skipped_at").c_str());
    statement lf(m_db, (std::string("SELECT playcount, loved, fetched_at FROM lastfm_tracks WHERE rec = ") + by_key).c_str());
    statement lf_plays(m_db, (std::string("SELECT played_at FROM lastfm_track_plays WHERE rec = ") + by_key +
                              " ORDER BY played_at").c_str());
    auto read_times = [&](sqlite3_stmt* q, const std::string& key, std::vector<int64_t>& out) {
        sqlite3_bind_text(q, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        int rc;
        while ((rc = sqlite3_step(q)) == SQLITE_ROW) out.push_back(sqlite3_column_int64(q, 0));
        sqlite3_reset(q);
        if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
    };
    for (auto& key : keys) {
        m_plays.erase(key);
        m_skips.erase(key);
        m_lastfm.erase(key);
        std::vector<int64_t> times;
        read_times(plays.s, key, times);
        if (!times.empty()) m_plays[key] = std::move(times);
        times.clear();
        read_times(skips.s, key, times);
        if (!times.empty()) m_skips[key] = std::move(times);
        sqlite3_bind_text(lf.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        if (lf.next()) {
            lastfm_track t;
            t.playcount = static_cast<uint32_t>(sqlite3_column_int64(lf.s, 0));
            t.loved = sqlite3_column_int(lf.s, 1) != 0;
            t.fetched_at = sqlite3_column_int64(lf.s, 2);
            sqlite3_reset(lf.s);
            read_times(lf_plays.s, key, t.times);
            m_lastfm.emplace(key, std::move(t));
        } else {
            sqlite3_reset(lf.s);
        }
    }
}

void store::load_skips() {
    m_skips.clear();
    statement q(m_db, "SELECT r.key, s.skipped_at FROM skips s JOIN records r ON r.id = s.rec ORDER BY r.key, s.skipped_at");
    int rc;
    while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) m_skips[column_text(q.s, 0)].push_back(sqlite3_column_int64(q.s, 1));
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
}

size_t store::skip_count(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_skips.find(key);
    return it == m_skips.end() ? 0 : it->second.size();
}

int64_t store::last_skip(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_skips.find(key);
    return it == m_skips.end() || it->second.empty() ? 0 : it->second.back();
}

void store::load_plays() {
    m_plays.clear();
    statement q(m_db, "SELECT r.key, p.played_at FROM plays p JOIN records r ON r.id = p.rec ORDER BY r.key, p.played_at");
    int rc;
    while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) m_plays[column_text(q.s, 0)].push_back(sqlite3_column_int64(q.s, 1));
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
}

void store::load_lastfm() {
    m_lastfm.clear();
    {
        statement q(m_db, "SELECT r.key, t.playcount, t.loved, t.fetched_at FROM lastfm_tracks t "
                          "JOIN records r ON r.id = t.rec");
        while (q.next()) {
            lastfm_track t;
            t.playcount = static_cast<uint32_t>(sqlite3_column_int64(q.s, 1));
            t.loved = sqlite3_column_int(q.s, 2) != 0;
            t.fetched_at = sqlite3_column_int64(q.s, 3);
            m_lastfm.emplace(column_text(q.s, 0), std::move(t));
        }
    }
    statement q(m_db, "SELECT r.key, p.played_at FROM lastfm_track_plays p JOIN records r ON r.id = p.rec "
                      "ORDER BY r.key, p.played_at");
    int rc;
    while ((rc = sqlite3_step(q.s)) == SQLITE_ROW)
        if (auto it = m_lastfm.find(column_text(q.s, 0)); it != m_lastfm.end())
            it->second.times.push_back(sqlite3_column_int64(q.s, 1));
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
}

namespace {

std::string fold_name(const std::string& in) {
    std::string s;
    bool space = true;
    for (unsigned char c : in) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            space = true;
            continue;
        }
        if (space && !s.empty()) s += ' ';
        space = false;
        s += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    }
    if (std::none_of(s.begin(), s.end(), [](unsigned char c) { return c >= 128; })) return s;
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, nullptr, 0);
    if (!n) return s;
    std::wstring wide(n, 0);
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, wide.data(), n)) return s;
    n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.c_str(), -1, nullptr, 0, nullptr, nullptr, 0);
    if (!n) return s;
    std::wstring lower(n, 0);
    if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide.c_str(), -1, lower.data(), n, nullptr, nullptr, 0)) return s;
    n = WideCharToMultiByte(CP_UTF8, 0, lower.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (!n) return s;
    std::string out(n, 0);
    if (!WideCharToMultiByte(CP_UTF8, 0, lower.c_str(), -1, out.data(), n, nullptr, nullptr)) return s;
    out.pop_back();
    return out;
#else
    static const std::locale locale("C.UTF-8");
    try {
        std::wstring_convert<std::codecvt_utf8<wchar_t>> utf8;
        auto wide = utf8.from_bytes(s);
        for (auto& ch : wide) ch = std::tolower(ch, locale);
        return utf8.to_bytes(wide);
    } catch (const std::range_error&) { return s; }
#endif
}

} // namespace

void store::migrate_names() {
    exec("CREATE TABLE IF NOT EXISTS lb_pending (mkey TEXT PRIMARY KEY, mbid TEXT NOT NULL, artist TEXT NOT NULL,"
         "track TEXT NOT NULL, love INTEGER NOT NULL) WITHOUT ROWID");
    exec("ALTER TABLE lb_pending RENAME TO pending_old");
    exec("CREATE TABLE lb_pending (op INTEGER PRIMARY KEY AUTOINCREMENT, mkey TEXT NOT NULL, mbid TEXT NOT NULL,"
         "artist TEXT NOT NULL, track TEXT NOT NULL, love INTEGER NOT NULL, conflict INTEGER NOT NULL DEFAULT 0)");
    exec("CREATE INDEX pending_key ON lb_pending(mkey, mbid)");
    exec("CREATE INDEX IF NOT EXISTS feedback_mbid ON lb_loved(mbid)");
    exec("CREATE TEMP TABLE folded (old TEXT PRIMARY KEY, name TEXT NOT NULL) WITHOUT ROWID");
    {
        statement keys(m_db, "SELECT mkey FROM listens UNION SELECT mkey FROM lb_loved UNION SELECT mkey FROM pending_old");
        statement add(m_db, "INSERT INTO folded VALUES(?, ?)");
        while (keys.next()) {
            const auto key = column_text(keys.s, 0);
            sqlite3_bind_text(add.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(add.s, 2, fold_name(key).c_str(), -1, SQLITE_TRANSIENT);
            add.run();
        }
    }
    // The same second and normalized name identify one listen. Fill missing metadata on collisions.
    exec("CREATE TEMP TABLE changed AS SELECT name,played_at,artist,track,release,mbid FROM listens "
         "JOIN folded ON old=mkey WHERE old<>name");
    exec("DELETE FROM listens WHERE mkey IN (SELECT old FROM folded WHERE old<>name)");
    exec("INSERT INTO listens SELECT * FROM changed WHERE 1 ORDER BY artist,track "
         "ON CONFLICT(mkey,played_at) DO UPDATE SET mbid=CASE WHEN mbid='' THEN excluded.mbid ELSE mbid END,"
         "release=CASE WHEN release='' THEN excluded.release ELSE release END");
    exec("DROP TABLE changed");
    exec("CREATE TEMP TABLE marks AS SELECT name,mbid,MIN(score) AS lo,MAX(score) AS hi FROM lb_loved JOIN folded ON old=mkey GROUP BY name,mbid");
    exec("DELETE FROM lb_loved");
    exec("INSERT INTO lb_loved SELECT name,mbid,lo FROM marks WHERE lo=hi");
    exec("DROP TABLE marks");
    exec("INSERT INTO lb_pending(mkey,mbid,artist,track,love) SELECT name,mbid,artist,track,love "
         "FROM pending_old JOIN folded ON old=mkey");
    // Opposite legacy actions for one normalized identity have no trustworthy order.
    exec("UPDATE lb_pending SET conflict=1 WHERE op IN (SELECT p.op FROM lb_pending p JOIN lb_pending q "
         "ON ((p.mbid<>'' AND p.mbid=q.mbid) OR (p.mbid='' AND q.mbid='' AND p.mkey=q.mkey)) AND p.love<>q.love)");
    exec("DROP TABLE pending_old");
    exec("DROP TABLE folded");
}

void store::bind_account(bool lb, const std::string& user, bool clear) {
    std::lock_guard lock(m_lock);
    if (!m_db || user.empty()) throw std::runtime_error("Missing database or account");
    exec("BEGIN");
    try {
        if (clear) {
            if (lb) exec("DELETE FROM listens; DELETE FROM lb_loved; DELETE FROM lb_pending");
            else exec("DELETE FROM lastfm_tracks; DELETE FROM lastfm_track_plays");
        }
        write_meta(lb ? "lb_user" : "lf_user", user);
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    ++m_revision;
    if (!clear) return;
    if (lb) {
        ++m_listen_revision;
        load_listens();
        load_loved();
    } else m_lastfm.clear();
}

std::string match_key(const std::string& artist, const std::string& title) {
    return fold_name(artist) + '\x1f' + fold_name(title);
}

void store::put_lastfm_tracks(const std::vector<std::pair<std::string, lastfm_track>>& tracks) {
    std::lock_guard lock(m_lock);
    exec("BEGIN");
    try {
        write_snapshots(tracks);
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    cache_snapshots(tracks);
}

void store::write_snapshots(const std::vector<std::pair<std::string, lastfm_track>>& tracks) {
    auto step = [&](sqlite3_stmt* q) {
        if (sqlite3_step(q) != SQLITE_DONE)
            throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
        sqlite3_reset(q);
    };
    statement id(m_db, "SELECT id FROM records WHERE key = ?");
    statement ins(m_db, "INSERT OR REPLACE INTO lastfm_tracks (rec,playcount,loved,fetched_at) VALUES (?,?,?,?)");
    statement del(m_db, "DELETE FROM lastfm_track_plays WHERE rec = ?");
    statement add(m_db, "INSERT OR IGNORE INTO lastfm_track_plays (rec, played_at) VALUES (?, ?)");
    for (const auto& [key, t] : tracks) {
        sqlite3_bind_text(id.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        const int64_t rec = sqlite3_step(id.s) == SQLITE_ROW ? sqlite3_column_int64(id.s, 0) : -1;
        sqlite3_reset(id.s);
        if (rec < 0) throw std::runtime_error("no record for this track");
        sqlite3_bind_int64(ins.s, 1, rec);
        sqlite3_bind_int64(ins.s, 2, t.playcount);
        sqlite3_bind_int(ins.s, 3, t.loved ? 1 : 0);
        sqlite3_bind_int64(ins.s, 4, t.fetched_at);
        step(ins.s);
        sqlite3_bind_int64(del.s, 1, rec);
        step(del.s);
        for (const auto at : t.times) {
            sqlite3_bind_int64(add.s, 1, rec);
            sqlite3_bind_int64(add.s, 2, at);
            step(add.s);
        }
    }
}

void store::cache_snapshots(const std::vector<std::pair<std::string, lastfm_track>>& tracks) {
    for (const auto& [key, t] : tracks) {
        auto copy = t;
        std::sort(copy.times.begin(), copy.times.end());
        copy.times.erase(std::unique(copy.times.begin(), copy.times.end()), copy.times.end());
        m_lastfm[key] = std::move(copy);
    }
}

std::optional<lastfm_track> store::get_lastfm_track(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_lastfm.find(key);
    if (it == m_lastfm.end()) return std::nullopt;
    return it->second;
}

std::optional<lastfm_track> store::get_lastfm_summary(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_lastfm.find(key);
    if (it == m_lastfm.end()) return std::nullopt;
    lastfm_track out;
    out.playcount = it->second.playcount;
    out.loved = it->second.loved;
    out.fetched_at = it->second.fetched_at;
    return out;
}

bool store::set_lastfm_loved(const std::string& key, bool loved) {
    std::lock_guard lock(m_lock);
    auto it = m_lastfm.find(key);
    if (it == m_lastfm.end()) return false;
    statement q(m_db, "UPDATE lastfm_tracks SET loved=? WHERE rec=(SELECT id FROM records WHERE key=?)");
    sqlite3_bind_int(q.s, 1, loved);
    sqlite3_bind_text(q.s, 2, key.c_str(), -1, SQLITE_TRANSIENT);
    q.run();
    it->second.loved = loved;
    return true;
}

void store::forget_lastfm(const std::vector<std::string>& keys) {
    std::lock_guard lock(m_lock);
    exec("BEGIN");
    try {
        statement a(m_db, "DELETE FROM lastfm_track_plays WHERE rec = (SELECT id FROM records WHERE key = ?1)");
        statement b(m_db, "DELETE FROM lastfm_tracks WHERE rec = (SELECT id FROM records WHERE key = ?1)");
        for (auto& key : keys)
            for (auto* q : {a.s, b.s}) {
                sqlite3_bind_text(q, 1, key.c_str(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(q) != SQLITE_DONE)
                    throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
                sqlite3_reset(q);
            }
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    ++m_revision;
    for (auto& key : keys) m_lastfm.erase(key);
}

void store::load_listens() {
    m_listens.clear();
    m_listens_mbid.clear();
    m_listen_ids.clear();
    m_listens_total = 0;
    m_listens_latest = 0;
    m_artist_listens.clear();
    m_album_listens.clear();
    statement q(m_db, "SELECT mkey, played_at, mbid, artist, release FROM listens ORDER BY mkey, played_at");
    int rc;
    while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
        const int64_t at = sqlite3_column_int64(q.s, 1);
        m_listens[column_text(q.s, 0)].push_back(at);
        if (const auto mbid = column_text(q.s, 2); !mbid.empty()) {
            m_listens_mbid[mbid].push_back(at);
            m_listen_ids[column_text(q.s, 0)].insert(mbid);
        }
        count_listen(column_text(q.s, 3), column_text(q.s, 4));
        ++m_listens_total;
        m_listens_latest = (std::max)(m_listens_latest, at);
    }
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
    for (auto& [mbid, times] : m_listens_mbid) std::sort(times.begin(), times.end());
}

void store::count_listen(const std::string& artist, const std::string& release) {
    ++m_artist_listens[match_key(artist, "")];
    if (!release.empty()) ++m_album_listens[match_key(artist, release)];
}

size_t store::artist_listens(const std::string& artist) const {
    std::lock_guard lock(m_lock);
    auto it = m_artist_listens.find(match_key(artist, ""));
    return it == m_artist_listens.end() ? 0 : it->second;
}

size_t store::album_listens(const std::string& artist, const std::string& release) const {
    std::lock_guard lock(m_lock);
    auto it = m_album_listens.find(match_key(artist, release));
    return it == m_album_listens.end() ? 0 : it->second;
}

void store::load_loved() {
    m_loved.clear();
    m_loved_mbid.clear();
    m_hated.clear();
    m_hated_mbid.clear();
    m_feedback_ids.clear();
    statement q(m_db, "SELECT mkey, mbid, score FROM lb_loved");
    int rc;
    while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
        const auto key = column_text(q.s, 0), id = column_text(q.s, 1);
        if (!key.empty() && !id.empty()) {
            auto [it, first] = m_feedback_ids.emplace(key, id);
            if (!first && it->second != id) it->second.clear();
        }
        const bool hated = sqlite3_column_int(q.s, 2) < 0;
        if (auto key = column_text(q.s, 0); !key.empty()) (hated ? m_hated : m_loved).insert(std::move(key));
        if (auto mbid = column_text(q.s, 1); !mbid.empty()) (hated ? m_hated_mbid : m_loved_mbid).insert(std::move(mbid));
    }
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
}

bool store::set_loved(const std::vector<lastfm_row>& loved, const std::vector<lastfm_row>& hated) {
    std::lock_guard lock(m_lock);
    const auto before = std::make_tuple(m_loved, m_loved_mbid, m_hated, m_hated_mbid, m_feedback_ids);
    exec("BEGIN");
    try {
        exec("DELETE FROM lb_loved");
        statement ins(m_db, "INSERT OR IGNORE INTO lb_loved (mkey, mbid, score) VALUES (?, ?, ?)");
        for (const auto* rows : {&loved, &hated})
            for (auto& r : *rows) {
                // A nameless entry (ListenBrainz knows only the id) gets an empty key, never match_key("", "").
                const auto key = r.artist.empty() || r.track.empty() ? std::string() : match_key(r.artist, r.track);
                sqlite3_bind_text(ins.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(ins.s, 2, r.mbid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(ins.s, 3, rows == &loved ? 1 : -1);
                if (sqlite3_step(ins.s) != SQLITE_DONE)
                    throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
                sqlite3_reset(ins.s);
            }
        statement pending(m_db, "SELECT mkey,mbid,love FROM lb_pending WHERE conflict=0 ORDER BY op");
        while (pending.next()) write_mark(column_text(pending.s, 0), column_text(pending.s, 1), sqlite3_column_int(pending.s, 2));
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    load_loved();
    return before != std::make_tuple(m_loved, m_loved_mbid, m_hated, m_hated_mbid, m_feedback_ids);
}

void store::write_mark(const std::string& key, const std::string& id, int score) {
    // A name-only action may replace a unique match, never a set of different recordings.
    statement del(m_db, "DELETE FROM lb_loved WHERE (?2!='' AND mbid=?2) OR "
                         "(mkey=?1 AND ?1!='' AND (mbid='' OR (?2='' AND "
                         "(SELECT COUNT(*) FROM lb_loved WHERE mkey=?1 AND mbid!='')=1)))");
    sqlite3_bind_text(del.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(del.s, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    del.run();
    if (!score) return;
    statement ins(m_db, "INSERT INTO lb_loved(mkey,mbid,score) VALUES(?,?,?)");
    sqlite3_bind_text(ins.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins.s, 2, id.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(ins.s, 3, score);
    ins.run();
}

void store::mark_loved(const std::string& key, const std::string& id, int score) {
    std::lock_guard lock(m_lock);
    exec("BEGIN");
    try {
        write_mark(key, id, score);
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    load_loved();
}

void store::queue_love(const pending_love& p) {
    std::lock_guard lock(m_lock);
    const auto key = match_key(p.artist, p.title);
    exec("BEGIN");
    try {
        statement del(m_db, "DELETE FROM lb_pending WHERE (mbid=?2 AND ?2!='') OR (mbid='' AND mkey=?1)");
        sqlite3_bind_text(del.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(del.s, 2, p.mbid.c_str(), -1, SQLITE_TRANSIENT);
        del.run();
        write_mark(key, p.mbid, p.score);
        statement q(m_db, "INSERT INTO lb_pending(mkey,mbid,artist,track,love) VALUES(?,?,?,?,?)");
        sqlite3_bind_text(q.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q.s, 2, p.mbid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q.s, 3, p.artist.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q.s, 4, p.title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(q.s, 5, p.score);
        q.run();
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    load_loved();
}

bool store::finish_love(const pending_love& p, const std::string& resolved) {
    std::lock_guard lock(m_lock);
    if (!m_db || !p.operation || p.conflict) return false;
    const auto key = match_key(p.artist, p.title);
    exec("BEGIN");
    bool current;
    try {
        statement q(m_db, "DELETE FROM lb_pending WHERE op=? AND mkey=? AND mbid=? AND love=? AND conflict=0");
        sqlite3_bind_int64(q.s, 1, p.operation);
        sqlite3_bind_text(q.s, 2, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q.s, 3, p.mbid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(q.s, 4, p.score);
        q.run();
        current = sqlite3_changes(m_db) > 0;
        if (current) write_mark(key, resolved.empty() ? p.mbid : resolved, p.score);
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    if (current) load_loved();
    return current;
}

std::vector<pending_love> store::pending_loves() const {
    std::lock_guard lock(m_lock);
    std::vector<pending_love> out;
    if (!m_db) return out;
    statement q(m_db, "SELECT artist,track,mbid,love,op,conflict FROM lb_pending ORDER BY op");
    while (q.next())
        out.push_back({column_text(q.s, 0), column_text(q.s, 1), column_text(q.s, 2), sqlite3_column_int(q.s, 3),
                       sqlite3_column_int64(q.s, 4), sqlite3_column_int(q.s, 5) != 0});
    return out;
}

std::optional<std::string> store::unique_id(const std::vector<std::string>& keys) const {
    std::string found;
    for (const auto& key : keys) {
        if (auto it = m_feedback_ids.find(key); it != m_feedback_ids.end()) {
            if (it->second.empty() || (!found.empty() && it->second != found)) return {};
            found = it->second;
        }
        if (auto it = m_listen_ids.find(key); it != m_listen_ids.end())
            for (const auto& id : it->second) {
                if (!found.empty() && id != found) return {};
                found = id;
            }
    }
    return found;
}

int store::lb_score(const std::vector<std::string>& keys, const std::string& mbid) const {
    std::lock_guard lock(m_lock);
    auto score = [&](const std::string& id) {
        return int(m_loved_mbid.count(id)) - int(m_hated_mbid.count(id));
    };
    if (!mbid.empty() && (m_loved_mbid.count(mbid) || m_hated_mbid.count(mbid))) return score(mbid);
    const auto id = unique_id(keys);
    if (!id || (!mbid.empty() && !id->empty() && *id != mbid)) return 0;
    if (!id->empty() && score(*id)) return score(*id);
    int result = 0;
    for (const auto& key : keys) {
        const int mark = int(m_loved.count(key)) - int(m_hated.count(key));
        if (result && mark && mark != result) return 0;
        if (mark) result = mark;
    }
    return result;
}

std::optional<std::string> store::listen_mbid(const std::vector<std::string>& keys) const {
    std::lock_guard lock(m_lock);
    return unique_id(keys);
}

namespace {
// Stored listens (match key, time) that aren't in `rows`.
std::vector<std::pair<std::string, int64_t>> gone_listens(
    const std::unordered_map<std::string, std::vector<int64_t>>& stored, const std::vector<lastfm_row>& rows) {
    std::unordered_map<std::string, std::unordered_set<int64_t>> remote;
    for (auto& r : rows) remote[match_key(r.artist, r.track)].insert(r.at);
    std::vector<std::pair<std::string, int64_t>> out;
    for (auto& [key, times] : stored) {
        const auto it = remote.find(key);
        for (const auto at : times)
            if (it == remote.end() || !it->second.count(at)) out.emplace_back(key, at);
    }
    return out;
}
} // namespace

store::listen_plan store::preview_listens(const std::vector<lastfm_row>& rows, bool complete) const {
    std::lock_guard lock(m_lock);
    listen_plan plan;
    plan.revision = m_listen_revision;
    if (complete) plan.approved = gone_listens(m_listens, rows);
    plan.gone = plan.approved.size();
    plan.remove = plan.gone && plan.gone <= m_listens_total / 4;
    std::unordered_map<std::string, std::unordered_set<int64_t>> seen;
    statement q(m_db, "SELECT release,mbid FROM listens WHERE mkey=? AND played_at=?");
    for (const auto& r : rows) {
        const auto key = match_key(r.artist, r.track);
        if (!seen[key].insert(r.at).second) continue;
        sqlite3_bind_text(q.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(q.s, 2, r.at);
        if (!q.next()) ++plan.fresh;
        else if ((!r.album.empty() && column_text(q.s, 0) != r.album) ||
                 (!r.mbid.empty() && column_text(q.s, 1) != r.mbid)) ++plan.corrected;
        sqlite3_reset(q.s);
    }
    return plan;
}

size_t store::add_listens(const std::vector<lastfm_row>& rows, std::vector<lastfm_row>* added, size_t* corrected) {
    return apply_listens(rows, {}, added, corrected);
}

size_t store::apply_listens(const std::vector<lastfm_row>& rows, const listen_plan& plan,
                            std::vector<lastfm_row>* new_rows, size_t* corrected) {
    std::lock_guard lock(m_lock);
    if (plan.revision && plan.revision != m_listen_revision)
        throw std::runtime_error("Listens changed. Please review the sync again.");
    size_t updated = 0;
    size_t fresh = 0;
    std::vector<std::pair<std::string, int64_t>> added, added_mbid;
    std::vector<const lastfm_row*> fresh_rows;
    exec("BEGIN");
    try {
        if (plan.remove) {
            const auto& gone = plan.approved;
            if (!plan.revision || gone.size() != plan.gone || gone.size() > m_listens_total / 4)
                throw std::runtime_error("Removal preview changed");
            statement del(m_db, "DELETE FROM listens WHERE mkey=? AND played_at=?");
            for (const auto& [key, at] : gone) {
                sqlite3_bind_text(del.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(del.s, 2, at);
                del.run();
            }
        }
        statement fix(m_db, "UPDATE listens SET release=COALESCE(NULLIF(?3,''),release),"
                             "mbid=COALESCE(NULLIF(?4,''),mbid) WHERE mkey=?1 AND played_at=?2 AND "
                             "((?3<>'' AND release<>?3) OR (?4<>'' AND mbid<>?4))");
        statement ins(m_db, "INSERT OR IGNORE INTO listens (mkey,played_at,artist,track,release,mbid) "
                            "VALUES (?,?,?,?,?,?)");
        for (auto& r : rows) {
            const auto key = match_key(r.artist, r.track);
            sqlite3_bind_text(ins.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(ins.s, 2, r.at);
            sqlite3_bind_text(ins.s, 3, r.artist.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins.s, 4, r.track.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins.s, 5, r.album.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins.s, 6, r.mbid.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(ins.s) != SQLITE_DONE)
                throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
            sqlite3_reset(ins.s);
            if (sqlite3_changes(m_db) > 0) {
                ++fresh;
                fresh_rows.push_back(&r);
                added.emplace_back(key, r.at);
                if (!r.mbid.empty()) added_mbid.emplace_back(r.mbid, r.at);
            } else if (!r.album.empty() || !r.mbid.empty()) {
                sqlite3_bind_text(fix.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(fix.s, 2, r.at);
                sqlite3_bind_text(fix.s, 3, r.album.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(fix.s, 4, r.mbid.c_str(), -1, SQLITE_TRANSIENT);
                fix.run();
                updated += sqlite3_changes(m_db);
            }
        }
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    if (plan.remove || fresh || updated) ++m_listen_revision;
    if (corrected) *corrected += updated;
    if (updated || plan.remove) {
        load_listens();
        if (new_rows) for (auto r : fresh_rows) new_rows->push_back(*r);
        return fresh;
    }
    for (auto& [key, at] : added) {
        auto& times = m_listens[key];
        times.insert(std::upper_bound(times.begin(), times.end(), at), at);
        m_listens_latest = (std::max)(m_listens_latest, at);
    }
    for (auto& [mbid, at] : added_mbid) {
        auto& times = m_listens_mbid[mbid];
        times.insert(std::upper_bound(times.begin(), times.end(), at), at);
    }
    for (const auto* r : fresh_rows) {
        count_listen(r->artist, r->album);
        if (!r->mbid.empty()) m_listen_ids[match_key(r->artist, r->track)].insert(r->mbid);
        if (new_rows) new_rows->push_back(*r);
    }
    m_listens_total += fresh;
    return fresh;
}

std::vector<int64_t> store::listen_times(const std::vector<std::string>& mkeys, const std::string& mbid) const {
    std::lock_guard lock(m_lock);
    std::vector<int64_t> out;
    // The track's id and the ids ListenBrainz gave the listens under its names: listens of the same recording
    // sent under another name count too.
    std::unordered_set<std::string> ids;
    if (!mbid.empty()) ids.insert(mbid);
    for (auto& key : mkeys) {
        if (auto it = m_listens.find(key); it != m_listens.end()) out.insert(out.end(), it->second.begin(), it->second.end());
        if (auto it = m_listen_ids.find(key); it != m_listen_ids.end()) ids.insert(it->second.begin(), it->second.end());
    }
    for (auto& id : ids)
        if (auto it = m_listens_mbid.find(id); it != m_listens_mbid.end())
            out.insert(out.end(), it->second.begin(), it->second.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

int64_t store::listens_latest() const {
    std::lock_guard lock(m_lock);
    return m_listens_latest;
}

size_t store::listens_total() const {
    std::lock_guard lock(m_lock);
    return m_listens_total;
}

std::vector<int64_t> store::play_times(const std::string& key) const {
    std::lock_guard lock(m_lock);
    auto it = m_plays.find(key);
    return it == m_plays.end() ? std::vector<int64_t>{} : it->second;
}

size_t store::plays_since(const std::string& key, int64_t since) const {
    std::lock_guard lock(m_lock);
    auto it = m_plays.find(key);
    if (it == m_plays.end()) return 0;
    return static_cast<size_t>(it->second.end() - std::lower_bound(it->second.begin(), it->second.end(), since));
}

std::vector<std::pair<std::string, record>> store::all() const {
    std::lock_guard lock(m_lock);
    return {m_records.begin(), m_records.end()};
}

std::string store::get_meta(const std::string& name) {
    std::lock_guard lock(m_lock);
    if (!m_db) throw std::runtime_error("database not open");
    statement q(m_db, "SELECT value FROM meta WHERE name = ?");
    sqlite3_bind_text(q.s, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    return q.next() ? column_text(q.s, 0) : "";
}

void store::set_meta(const std::string& name, const std::string& value) {
    std::lock_guard lock(m_lock);
    if (!m_db) throw std::runtime_error("database not open");
    write_meta(name, value);
}

void store::write_meta(const std::string& name, const std::string& value) {
    statement q(m_db, "INSERT OR REPLACE INTO meta (name, value) VALUES (?, ?)");
    sqlite3_bind_text(q.s, 1, name.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q.s, 2, value.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(q.s) != SQLITE_DONE)
        throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
}

void store::backup_to(const std::string& utf8_path) {
    std::lock_guard lock(m_lock);
    if (!m_db) throw std::runtime_error("database not open");
    statement q(m_db, "VACUUM INTO ?");
    sqlite3_bind_text(q.s, 1, utf8_path.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(q.s) != SQLITE_DONE)
        throw std::runtime_error(std::string("backup failed: ") + sqlite3_errmsg(m_db));
}

void store::exec(const char* sql) {
    if (!m_db) throw std::runtime_error("database not open");
    char* err = nullptr;
    if (sqlite3_exec(m_db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::string msg = err ? err : "unknown error";
        sqlite3_free(err);
        throw std::runtime_error("SQLite: " + msg);
    }
}

void store::write_row(sqlite3_stmt* s, const std::string& key, const record& r) {
    sqlite3_bind_text(s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 2, r.first_played);
    sqlite3_bind_int64(s, 3, r.last_played);
    sqlite3_bind_int64(s, 4, r.added);
    sqlite3_bind_int64(s, 5, r.playcount);
    sqlite3_bind_int64(s, 6, r.rating);
    sqlite3_bind_int(s, 7, r.loved);
    sqlite3_bind_text(s, 8, r.artist.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 9, r.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 10, r.album.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(s, 11, r.path.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(s, 12, r.subsong);
    if (sqlite3_step(s) != SQLITE_DONE)
        throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
    sqlite3_reset(s);
}

} // namespace upc
