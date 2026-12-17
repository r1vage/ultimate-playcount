#include "store.h"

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
        int version = 0;
        {
            statement v(m_db, "PRAGMA user_version");
            if (sqlite3_step(v.s) == SQLITE_ROW) version = sqlite3_column_int(v.s, 0);
        }
        if (version == 1) exec("ALTER TABLE records ADD COLUMN subsong INTEGER NOT NULL DEFAULT 0");
        if (version < 3) {
            bool has_id = false;
            {
                statement c(m_db, "SELECT COUNT(*) FROM pragma_table_info('records') WHERE name = 'id'");
                has_id = sqlite3_step(c.s) == SQLITE_ROW && sqlite3_column_int(c.s, 0) > 0;
            }
            if (!has_id) {
                // Older databases keyed rows by the text key alone. History tables refer to a record by this
                // integer id, so a re-key or tag edit never has to rewrite them.
                bool has_rows = false;
                {
                    statement c(m_db, "SELECT 1 FROM records LIMIT 1");
                    has_rows = sqlite3_step(c.s) == SQLITE_ROW;
                }
                if (has_rows) {
                    const std::string copy = utf8_path + "-before-ids.bak";
                    std::remove(copy.c_str());
                    statement b(m_db, "VACUUM INTO ?");
                    sqlite3_bind_text(b.s, 1, copy.c_str(), -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(b.s) != SQLITE_DONE)
                        throw std::runtime_error(std::string("backup before upgrade failed: ") + sqlite3_errmsg(m_db));
                }
                exec("BEGIN");
                try {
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
                    exec("COMMIT");
                } catch (...) {
                    sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
                    throw;
                }
            }
            exec("PRAGMA user_version=3");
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
            if (sqlite3_step(c.s) == SQLITE_ROW && !sqlite3_column_int(c.s, 0))
                exec("ALTER TABLE lb_loved ADD COLUMN score INTEGER NOT NULL DEFAULT 1"); // before 0.18: loved only
        }
        exec("CREATE TABLE IF NOT EXISTS lb_pending (mkey TEXT PRIMARY KEY, mbid TEXT NOT NULL, artist TEXT NOT NULL,"
             "track TEXT NOT NULL, love INTEGER NOT NULL) WITHOUT ROWID");
        exec("CREATE TABLE IF NOT EXISTS lastfm_track_plays (rec INTEGER NOT NULL, played_at INTEGER NOT NULL,"
             "PRIMARY KEY (rec, played_at)) WITHOUT ROWID");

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


void store::put_many(const std::vector<std::pair<std::string, record>>& recs, const std::vector<std::string>& removes,
                     const std::vector<std::pair<std::string, std::string>>& moves,
                     const std::vector<std::pair<std::string, int64_t>>& new_plays,
                     const std::vector<std::pair<std::string, int64_t>>& new_skips) {
    std::lock_guard lock(m_lock);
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

        if (!moves.empty()) {
            // ?1 = old key, ?2 = new key. Only when the new record exists.
            statement move(m_db, "UPDATE plays SET rec = (SELECT id FROM records WHERE key = ?2) "
                                 "WHERE rec = (SELECT id FROM records WHERE key = ?1) "
                                 "AND EXISTS (SELECT 1 FROM records WHERE key = ?2)");
            statement copy(m_db, "INSERT INTO plays (rec, played_at) "
                                 "SELECT (SELECT id FROM records WHERE key = ?2), played_at FROM plays "
                                 "WHERE rec = (SELECT id FROM records WHERE key = ?1) "
                                 "AND EXISTS (SELECT 1 FROM records WHERE key = ?2)");
            statement move_lf(m_db, "UPDATE OR IGNORE lastfm_tracks SET rec = (SELECT id FROM records WHERE key = ?2) "
                                    "WHERE rec = (SELECT id FROM records WHERE key = ?1) "
                                    "AND EXISTS (SELECT 1 FROM records WHERE key = ?2)");
            statement move_lf_plays(m_db, "UPDATE OR IGNORE lastfm_track_plays SET rec = (SELECT id FROM records "
                                          "WHERE key = ?2) WHERE rec = (SELECT id FROM records WHERE key = ?1) "
                                          "AND EXISTS (SELECT 1 FROM records WHERE key = ?2)");
            statement move_sk(m_db, "UPDATE skips SET rec = (SELECT id FROM records WHERE key = ?2) "
                                    "WHERE rec = (SELECT id FROM records WHERE key = ?1) "
                                    "AND EXISTS (SELECT 1 FROM records WHERE key = ?2)");
            statement copy_sk(m_db, "INSERT INTO skips (rec, skipped_at) "
                                    "SELECT (SELECT id FROM records WHERE key = ?2), skipped_at FROM skips "
                                    "WHERE rec = (SELECT id FROM records WHERE key = ?1) "
                                    "AND EXISTS (SELECT 1 FROM records WHERE key = ?2)");
            for (auto& [from, to] : moves) {
                if (from == to || to.empty()) continue;
                const bool moving = gone.count(from) > 0; // the old record goes away: its data moves; else it is copied
                for (sqlite3_stmt* q : {move.s, move_lf.s, move_lf_plays.s, move_sk.s, copy.s, copy_sk.s}) {
                    // a copy leaves the Last.fm numbers with the old record: they are move statements, skipped here
                    if ((q == copy.s || q == copy_sk.s) == moving) continue;
                    sqlite3_bind_text(q, 1, from.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(q, 2, to.c_str(), -1, SQLITE_TRANSIENT);
                    step(q);
                }
            }
        }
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
    for (auto& key : gone) m_records.erase(key);
    for (auto& [key, rec] : recs) m_records[key] = rec;
    if (!moves.empty()) {
        // A re-key, a merge or a tag edit: re-read the history of the keys involved, not the whole database.
        std::unordered_set<std::string> touched(gone);
        for (auto& [from, to] : moves) touched.insert({from, to});
        for (auto& [key, at] : new_plays) touched.insert(key);
        for (auto& [key, at] : new_skips) touched.insert(key);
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
        if (sqlite3_step(lf.s) == SQLITE_ROW) {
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
        while (sqlite3_step(q.s) == SQLITE_ROW) {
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
    return s;
}

} // namespace

std::string match_key(const std::string& artist, const std::string& title) {
    return fold_name(artist) + '\x1f' + fold_name(title);
}

void store::put_lastfm_tracks(const std::vector<std::pair<std::string, lastfm_track>>& tracks) {
    std::lock_guard lock(m_lock);
    auto step = [&](sqlite3_stmt* q) {
        if (sqlite3_step(q) != SQLITE_DONE)
            throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
        sqlite3_reset(q);
    };
    exec("BEGIN");
    try {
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
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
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
    statement q(m_db, "SELECT mkey, mbid, score FROM lb_loved");
    int rc;
    while ((rc = sqlite3_step(q.s)) == SQLITE_ROW) {
        const bool hated = sqlite3_column_int(q.s, 2) < 0;
        if (auto key = column_text(q.s, 0); !key.empty()) (hated ? m_hated : m_loved).insert(std::move(key));
        if (auto mbid = column_text(q.s, 1); !mbid.empty()) (hated ? m_hated_mbid : m_loved_mbid).insert(std::move(mbid));
    }
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(m_db));
}

bool store::set_loved(const std::vector<lastfm_row>& loved, const std::vector<lastfm_row>& hated) {
    std::lock_guard lock(m_lock);
    const auto before = std::make_tuple(m_loved, m_loved_mbid, m_hated, m_hated_mbid);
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
        // What is still waiting to be sent counts over what ListenBrainz says.
        exec("DELETE FROM lb_loved WHERE EXISTS (SELECT 1 FROM lb_pending p WHERE "
             "lb_loved.mkey = p.mkey OR (p.mbid != '' AND lb_loved.mbid = p.mbid))");
        exec("INSERT OR IGNORE INTO lb_loved (mkey, mbid, score) SELECT mkey, mbid, love FROM lb_pending WHERE love != 0");
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    load_loved();
    return before != std::make_tuple(m_loved, m_loved_mbid, m_hated, m_hated_mbid);
}

void store::mark_loved(const std::string& mkey, const std::string& mbid, int score) {
    std::lock_guard lock(m_lock);
    if (!m_db) throw std::runtime_error("database not open");
    auto run = [&](const char* sql) {
        statement q(m_db, sql);
        sqlite3_bind_text(q.s, 1, mkey.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(q.s, 2, mbid.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(q.s, 3, score); // the DELETE has no ?3: SQLITE_RANGE, ignored
        if (sqlite3_step(q.s) != SQLITE_DONE)
            throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
    };
    // One mark per track: the old one goes first, whichever it was.
    run("DELETE FROM lb_loved WHERE ((?1 != '' AND mkey = ?1) OR (?2 != '' AND mbid = ?2))");
    if (score) run("INSERT OR REPLACE INTO lb_loved (mkey, mbid, score) VALUES (?1, ?2, ?3)");
    load_loved(); // a deleted row can take other keys or ids with it
}

void store::queue_love(const pending_love& love) {
    const auto key = match_key(love.artist, love.title);
    mark_loved(key, love.mbid, love.score);
    std::lock_guard lock(m_lock);
    statement q(m_db, "INSERT OR REPLACE INTO lb_pending (mkey, mbid, artist, track, love) VALUES (?, ?, ?, ?, ?)");
    sqlite3_bind_text(q.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q.s, 2, love.mbid.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q.s, 3, love.artist.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(q.s, 4, love.title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(q.s, 5, love.score);
    if (sqlite3_step(q.s) != SQLITE_DONE)
        throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
}

bool store::finish_love(const pending_love& love) {
    std::lock_guard lock(m_lock);
    if (!m_db) return false;
    statement q(m_db, "DELETE FROM lb_pending WHERE mkey = ? AND love = ?");
    sqlite3_bind_text(q.s, 1, match_key(love.artist, love.title).c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(q.s, 2, love.score);
    return sqlite3_step(q.s) == SQLITE_DONE && sqlite3_changes(m_db) > 0;
}

std::vector<pending_love> store::pending_loves() const {
    std::lock_guard lock(m_lock);
    std::vector<pending_love> out;
    if (!m_db) return out;
    statement q(m_db, "SELECT artist, track, mbid, love FROM lb_pending");
    while (sqlite3_step(q.s) == SQLITE_ROW)
        out.push_back({column_text(q.s, 0), column_text(q.s, 1), column_text(q.s, 2), sqlite3_column_int(q.s, 3)});
    return out;
}

int store::lb_score(const std::vector<std::string>& mkeys, const std::string& mbid) const {
    std::lock_guard lock(m_lock);
    auto in = [&](const std::unordered_set<std::string>& keys, const std::unordered_set<std::string>& ids) {
        if (!mbid.empty() && ids.count(mbid)) return true;
        for (auto& key : mkeys) {
            if (keys.count(key)) return true;
            // ListenBrainz lists a track under MusicBrainz's name; the listens tie this name to its id.
            if (auto it = m_listen_ids.find(key); it != m_listen_ids.end())
                for (auto& id : it->second)
                    if (ids.count(id)) return true;
        }
        return false;
    };
    return in(m_loved, m_loved_mbid) ? 1 : in(m_hated, m_hated_mbid) ? -1 : 0;
}

std::string store::listen_mbid(const std::vector<std::string>& mkeys) const {
    std::lock_guard lock(m_lock);
    std::string any;
    for (auto& key : mkeys)
        if (auto it = m_listen_ids.find(key); it != m_listen_ids.end())
            for (auto& id : it->second) {
                if (m_loved_mbid.count(id)) return id;
                any = id;
            }
    return any;
}

size_t store::count_new_listens(const std::vector<lastfm_row>& rows) const {
    std::lock_guard lock(m_lock);
    std::unordered_map<std::string, std::unordered_set<int64_t>> seen; // also catches repeats within `rows`
    size_t fresh = 0;
    for (auto& r : rows) {
        const auto key = match_key(r.artist, r.track);
        auto it = m_listens.find(key);
        if (it != m_listens.end() && std::binary_search(it->second.begin(), it->second.end(), r.at)) continue;
        if (seen[key].insert(r.at).second) ++fresh;
    }
    return fresh;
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

size_t store::count_gone_listens(const std::vector<lastfm_row>& rows) const {
    std::lock_guard lock(m_lock);
    return gone_listens(m_listens, rows).size();
}

size_t store::remove_gone_listens(const std::vector<lastfm_row>& rows) {
    std::lock_guard lock(m_lock);
    const auto gone = gone_listens(m_listens, rows);
    if (gone.empty()) return 0;
    exec("BEGIN");
    try {
        statement del(m_db, "DELETE FROM listens WHERE mkey = ? AND played_at = ?");
        for (auto& [key, at] : gone) {
            sqlite3_bind_text(del.s, 1, key.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(del.s, 2, at);
            if (sqlite3_step(del.s) != SQLITE_DONE)
                throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(m_db));
            sqlite3_reset(del.s);
        }
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
    load_listens(); // the per-artist, per-album and recording id totals too
    return gone.size();
}

size_t store::add_listens(const std::vector<lastfm_row>& rows, std::vector<lastfm_row>* new_rows) {
    std::lock_guard lock(m_lock);
    size_t fresh = 0;
    std::vector<std::pair<std::string, int64_t>> added, added_mbid;
    std::vector<const lastfm_row*> fresh_rows;
    exec("BEGIN");
    try {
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
            }
        }
        exec("COMMIT");
    } catch (...) {
        sqlite3_exec(m_db, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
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
    return sqlite3_step(q.s) == SQLITE_ROW ? column_text(q.s, 0) : "";
}

void store::set_meta(const std::string& name, const std::string& value) {
    std::lock_guard lock(m_lock);
    if (!m_db) throw std::runtime_error("database not open");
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
