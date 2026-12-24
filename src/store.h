#pragma once
// The play statistics database: an SQLite file with an in-memory copy for fast field lookups.
// No foobar2000 dependency. Thread-safe.
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace upc {

struct record {
    int64_t first_played = 0, last_played = 0, added = 0; // unix time, 0 = never
    uint32_t playcount = 0;
    uint32_t rating = 0; // 0 = none, 1..5
    int loved = 0;       // 1 = loved, -1 = hated, 0 = neither
    // Readable label, refreshed on every write, so a cleanup tool can show records whose track is gone.
    std::string artist, title, album, path;
    uint32_t subsong = 0; // with path: which track of a multi-track file (cue sheet)
};

// One loved track as Last.fm lists it.
struct lastfm_row {
    std::string artist, track, album, mbid;
    int64_t at = 0; // unix time, 0 = not given
};

// For comparing names: invariant Unicode lowercase, spaces collapsed. Nothing cleverer.
std::string match_key(const std::string& artist, const std::string& title);

// A Love / Hate / Unlove that ListenBrainz has not confirmed yet.
struct pending_love {
    std::string artist, title, mbid; // mbid empty: looked up when it is sent
    int score = 1;                   // ListenBrainz's own scale: 1 = love, -1 = hate, 0 = neither
    int64_t operation = 0;
    bool conflict = false;
};

// What Last.fm itself reports for one track of the user.
struct lastfm_track {
    uint32_t playcount = 0;
    bool loved = false;
    int64_t fetched_at = 0;     // unix time of the request
    std::vector<int64_t> times; // dates of the plays, oldest first; can be fewer than playcount
};

class store {
public:
    store() = default;
    store(const store&) = delete;
    store& operator=(const store&) = delete;
    ~store() { close(); }

    // Opens or creates the database and loads it. Throws std::runtime_error on failure.
    void open(const std::string& utf8_path);
    void close();
    bool is_open() const;

    uint64_t revision() const;
    void bind_account(bool listenbrainz, const std::string& user, bool clear);
    std::optional<record> get(const std::string& key) const;
    // Numbers only, labels left empty: cheap enough for display fields evaluated per row.
    std::optional<record> get_stats(const std::string& key) const;
    // Writes `recs`, then moves play history, then removes, all in one transaction. Throws std::runtime_error on
    // failure.
    // `moves` (old key, new key): the history of the old record goes to the new one (moved if the old record is
    // removed, copied if it stays). History of removed records that aren't moved is deleted.
    // `new_plays` (key, unix time): plays to add to the history, in the same transaction as the record.
    // A key in both `recs` and `removes` is kept.
    // `snapshots`: Last.fm numbers for records that have none; a record that has some keeps its own.
    // `clear_plays`: keys whose play history is deleted before `new_plays` are added (a history replaced).
    void put_many(const std::vector<std::pair<std::string, record>>& recs, const std::vector<std::string>& removes = {},
                  const std::vector<std::pair<std::string, std::string>>& moves = {},
                  const std::vector<std::pair<std::string, int64_t>>& new_plays = {},
                  const std::vector<std::pair<std::string, int64_t>>& new_skips = {},
                  std::optional<uint64_t> expected = {}, const std::string& pattern = {},
                  std::vector<std::pair<std::string, lastfm_track>> snapshots = {}, bool* committed = nullptr,
                  const std::vector<std::string>& clear_plays = {});
    // Writes `rec` unless the key already has a record, as one step: safe against another thread writing the same
    // key at the same time. Throws std::runtime_error on failure.
    void add_if_missing(const std::string& key, const record& rec);
    // Unix times of every logged play of the record, oldest first. Empty if none.
    std::vector<int64_t> play_times(const std::string& key) const;
    // Skips (a track left before it counted as played): how many, and when the last one was (0 = never).
    size_t skip_count(const std::string& key) const;
    int64_t last_skip(const std::string& key) const;
    // Plays at or after `since` (unix time).
    size_t plays_since(const std::string& key, int64_t since) const;

    // Last.fm's own numbers for a track, kept apart from the plays counted here. The record of `key` must exist.
    // Replaces what was stored for the track. Throws std::runtime_error on failure.
    void put_lastfm_track(const std::string& key, const lastfm_track& t);
    std::optional<lastfm_track> get_lastfm_track(const std::string& key) const;
    // Same without the dates, cheap enough for display fields evaluated per row.
    std::optional<lastfm_track> get_lastfm_summary(const std::string& key) const;
    bool set_lastfm_loved(const std::string& key, bool loved);
    void forget_lastfm(const std::vector<std::string>& keys);

    // ListenBrainz offers no per-track number, so its listens are kept as they come (`album` = release name) and
    // tied to a track by MusicBrainz recording id or by exact artist and title (match_key). Apart from the local
    // plays and from Last.fm. Returns how many of `rows` were new (same name key and time = already there).
    // `corrected`: the listens whose release or recording id changed, each as it is now and as it was.
    size_t add_listens(const std::vector<lastfm_row>& rows, std::vector<lastfm_row>* added = nullptr,
                       std::vector<lastfm_row>* corrected = nullptr);
    struct listen_plan {
        uint64_t revision = 0;
        size_t fresh = 0, corrected = 0, gone = 0;
        std::vector<std::pair<std::string, int64_t>> approved;
        bool remove = false;
    };
    listen_plan preview_listens(const std::vector<lastfm_row>& rows, bool complete) const;
    size_t apply_listens(const std::vector<lastfm_row>& rows, const listen_plan& plan,
                         std::vector<lastfm_row>* added = nullptr, std::vector<lastfm_row>* corrected = nullptr);
    // Unix times of the listens that belong to a track: those under any of its match keys and those carrying its
    // recording id or one given to a listen under those keys. Oldest first, a listen found twice is counted once.
    std::vector<int64_t> listen_times(const std::vector<std::string>& mkeys, const std::string& mbid = {}) const;
    // All stored listens of an artist, or of one of their releases (case and extra spaces ignored).
    size_t artist_listens(const std::string& artist) const;
    size_t album_listens(const std::string& artist, const std::string& release) const;
    // Play counts of all records of an artist, or of one of their albums, added up (case and extra spaces ignored).
    size_t artist_plays(const std::string& artist) const;
    size_t album_plays(const std::string& artist, const std::string& album) const;
    // The tracks loved and hated on ListenBrainz (`mbid` and/or artist and title). set_loved replaces them all and
    // says whether anything changed.
    bool set_loved(const std::vector<lastfm_row>& loved, const std::vector<lastfm_row>& hated);
    // 1 = loved, -1 = hated, 0 = neither. Without an id, the mark all recordings under these names agree on.
    int lb_score(const std::vector<std::string>& mkeys, const std::string& mbid = {}) const;
    // A name can stand in for an ID only when it maps to a single recording.
    std::optional<std::string> listen_mbid(const std::vector<std::string>& mkeys) const;
    // What to send as (id, score) for a track without an id whose name covers several recordings: the mark goes to
    // the one listened to most and marks that disagree with it are cleared. Unlove (0) clears them all.
    std::vector<std::pair<std::string, int>> feedback_targets(const std::vector<std::string>& mkeys, int score) const;
    // Whether a track without an id is in a downloaded loved list (its names and ids), by name or by the id of a
    // listen, with none of its recordings hated here.
    bool loved_in(const std::vector<std::string>& mkeys, const std::set<std::string>& names,
                  const std::set<std::string>& ids) const;
    void queue_love(const std::vector<pending_love>& loves); // all of them, or none if it throws
    bool finish_love(const pending_love& love, const std::string& resolved = {});
    std::vector<pending_love> pending_loves() const;
    int64_t listens_latest() const; // 0 = nothing stored
    size_t listens_total() const;
    std::vector<std::pair<std::string, record>> all() const;
    // Small named values kept with the data (e.g. the key pattern the records were made with).
    std::string get_meta(const std::string& name);
    void set_meta(const std::string& name, const std::string& value);
    size_t size() const;
    // Consistent copy of the database to a new file. Throws std::runtime_error.
    void backup_to(const std::string& utf8_path);

private:
    std::optional<std::string> unique_id(const std::vector<std::string>& keys) const;
    void write_mark(const std::string& key, const std::string& id, int score);
    void write_meta(const std::string& name, const std::string& value);
    void write_snapshots(const std::vector<std::pair<std::string, lastfm_track>>& tracks);
    void cache_snapshots(const std::vector<std::pair<std::string, lastfm_track>>& tracks);
    void transfer_history(const std::vector<std::pair<std::string, std::string>>& moves,
                          const std::unordered_set<std::string>& gone);
    void migrate_names();
    uint64_t m_revision = 0, m_listen_revision = 0;
    void exec(const char* sql);
    template <typename F> void transaction(F work); // all that `work` writes, or nothing if it throws
    void reset();                                   // closes the database and empties the in-memory copy
    void write_row(sqlite3_stmt* insert, const std::string& key, const record& rec);
    void reload_history(const std::unordered_set<std::string>& keys); // plays, skips, Last.fm numbers of these keys
    void load_plays();
    void load_skips();
    void load_lastfm();
    void load_listens();
    void load_loved();
    void count_listen(const std::string& artist, const std::string& release); // into the artist and album totals

    void count_plays(const record& rec, bool add); // into or out of the artist and album totals

    mutable std::mutex m_lock;
    sqlite3* m_db = nullptr;
    std::unordered_map<std::string, record> m_records;
    std::unordered_map<std::string, size_t> m_artist_plays, m_album_plays; // by folded artist [+ album]
    std::unordered_map<std::string, std::vector<int64_t>> m_plays; // by record key, each sorted
    std::unordered_map<std::string, std::vector<int64_t>> m_skips; // by record key, each sorted
    std::unordered_map<std::string, lastfm_track> m_lastfm; // by record key
    std::unordered_map<std::string, std::vector<int64_t>> m_listens;      // ListenBrainz, by match key, each sorted
    std::unordered_map<std::string, std::vector<int64_t>> m_listens_mbid; // by recording id, each sorted
    std::unordered_map<std::string, std::unordered_set<std::string>> m_listen_ids; // match key -> recording ids
    std::unordered_map<std::string, size_t> m_artist_listens, m_album_listens; // by folded artist [+ release]
    std::unordered_set<std::string> m_loved, m_loved_mbid;                      // ListenBrainz: match keys, ids
    std::unordered_set<std::string> m_hated, m_hated_mbid;
    std::unordered_map<std::string, std::unordered_set<std::string>> m_feedback_ids; // match key -> marked ids
    size_t m_listens_total = 0;
    int64_t m_listens_latest = 0;
};

} // namespace upc
