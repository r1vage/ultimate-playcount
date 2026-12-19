#include "listenbrainz_core.h"

#include "sql_util.h"

namespace upc {

listens_page parse_listens(const std::string& json) {
    listens_page out;
    const char unreadable[] = "ListenBrainz sent a reply that can't be read";
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        sqlite3_close(db);
        out.error = unreadable;
        return out;
    }
    {
        // An error reply looks like {"code":404,"error":"Cannot find user: x"}.
        statement head(db, "SELECT json_valid(?1), json_extract(?1,'$.error'), json_extract(?1,'$.code'),"
                           "json_type(?1,'$.payload.listens')");
        if (!head.s) {
            out.error = unreadable;
        } else {
            sqlite3_bind_text(head.s, 1, json.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(head.s) != SQLITE_ROW || !sqlite3_column_int(head.s, 0)) {
                out.error = unreadable;
            } else if (sqlite3_column_type(head.s, 1) != SQLITE_NULL) {
                out.error = text(head.s, 1);
                out.error_code = sqlite3_column_int(head.s, 2);
                if (out.error.empty()) out.error = "ListenBrainz error " + std::to_string(out.error_code);
            } else if (text(head.s, 3) != "array") {
                out.error = unreadable;
            } else {
                statement rows(db, "SELECT json_extract(value,'$.track_metadata.artist_name'),"
                                   "json_extract(value,'$.track_metadata.track_name'),"
                                   "json_extract(value,'$.track_metadata.release_name'),"
                                   "COALESCE(json_extract(value,'$.track_metadata.mbid_mapping.recording_mbid'),"
                                   "json_extract(value,'$.track_metadata.additional_info.recording_mbid'),''),"
                                   "json_extract(value,'$.listened_at') FROM json_each(?1,'$.payload.listens')");
                if (!rows.s) {
                    out.error = unreadable;
                } else {
                    sqlite3_bind_text(rows.s, 1, json.c_str(), -1, SQLITE_TRANSIENT);
                    int rc;
                    while ((rc = sqlite3_step(rows.s)) == SQLITE_ROW) {
                        ++out.raw_count;
                        lastfm_row r;
                        r.at = sqlite3_column_int64(rows.s, 4);
                        if (r.at <= 0 || r.at >= INT64_MAX || sqlite3_column_type(rows.s, 4) != SQLITE_INTEGER) continue;
                        r.artist = text(rows.s, 0);
                        r.track = text(rows.s, 1);
                        r.album = text(rows.s, 2);
                        r.mbid = text(rows.s, 3);
                        if (r.artist.empty() || r.track.empty()) continue;
                        out.items.push_back(std::move(r));
                    }
                    // A listen without a date or a name is left out; only a broken reply fails the page.
                    if (rc != SQLITE_DONE) out.error = unreadable;
                }
            }
        }
    }
    sqlite3_close(db);
    return out;
}

feedback_page parse_feedback(const std::string& json) {
    feedback_page out;
    const char unreadable[] = "ListenBrainz sent a reply that can't be read";
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) != SQLITE_OK) {
        sqlite3_close(db);
        out.error = unreadable;
        return out;
    }
    {
        statement head(db, "SELECT json_valid(?1), json_extract(?1,'$.error'), json_extract(?1,'$.code'),"
                           "json_type(?1,'$.feedback'), json_extract(?1,'$.total_count'),"
                           "json_extract(?1,'$.feedback[0].created')");
        if (head.s) sqlite3_bind_text(head.s, 1, json.c_str(), -1, SQLITE_TRANSIENT);
        if (!head.s || sqlite3_step(head.s) != SQLITE_ROW || !sqlite3_column_int(head.s, 0)) {
            out.error = unreadable;
        } else if (sqlite3_column_type(head.s, 1) != SQLITE_NULL) {
            out.error = text(head.s, 1);
            out.error_code = sqlite3_column_int(head.s, 2);
            if (out.error.empty()) out.error = "ListenBrainz error " + std::to_string(out.error_code);
        } else if (text(head.s, 3) != "array" || sqlite3_column_type(head.s, 4) != SQLITE_INTEGER ||
                   sqlite3_column_int64(head.s, 4) < 0 || sqlite3_column_int64(head.s, 4) > INT32_MAX) {
            out.error = unreadable;
        } else {
            out.total = static_cast<size_t>(sqlite3_column_int64(head.s, 4));
            out.newest = sqlite3_column_int64(head.s, 5);
            statement rows(db, "SELECT json_extract(value,'$.track_metadata.artist_name'),"
                               "json_extract(value,'$.track_metadata.track_name'),"
                               "COALESCE(json_extract(value,'$.recording_mbid'),"
                               "json_extract(value,'$.track_metadata.mbid_mapping.recording_mbid'),'') "
                               "FROM json_each(?1,'$.feedback')");
            if (!rows.s) {
                out.error = unreadable;
            } else {
                sqlite3_bind_text(rows.s, 1, json.c_str(), -1, SQLITE_TRANSIENT);
                int rc;
                while ((rc = sqlite3_step(rows.s)) == SQLITE_ROW) {
                    ++out.raw_count;
                    lastfm_row r;
                    r.artist = text(rows.s, 0);
                    r.track = text(rows.s, 1);
                    r.mbid = text(rows.s, 2);
                    if (r.mbid.empty() && (r.artist.empty() || r.track.empty())) continue;
                    out.items.push_back(std::move(r));
                }
                if (rc != SQLITE_DONE || out.raw_count != out.items.size() || out.raw_count > out.total)
                    out.error = unreadable;
            }
        }
    }
    sqlite3_close(db);
    return out;
}

std::string feedback_url(const std::string& user, int score, int count, size_t offset) {
    return "https://api.listenbrainz.org/1/feedback/user/" + percent_encode(user) + "/get-feedback?score=" +
           std::to_string(score) + "&metadata=true&count=" + std::to_string(count) + "&offset=" + std::to_string(offset);
}

std::string lookup_url(const std::string& artist, const std::string& title) {
    return "https://api.listenbrainz.org/1/metadata/lookup/?artist_name=" + percent_encode(artist) +
           "&recording_name=" + percent_encode(title);
}

static std::string reply_value(const std::string& json, const char* sql) {
    std::string out;
    sqlite3* db = nullptr;
    if (sqlite3_open(":memory:", &db) == SQLITE_OK) {
        statement q(db, sql);
        if (q.s) {
            sqlite3_bind_text(q.s, 1, json.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(q.s) == SQLITE_ROW) out = text(q.s, 0);
        }
    }
    sqlite3_close(db);
    return out;
}

std::string token_owner(const std::string& json) {
    return reply_value(json, "SELECT json_extract(?1,'$.user_name') WHERE json_valid(?1) AND "
                             "json_type(?1,'$.valid')='true' AND json_type(?1,'$.error') IS NULL");
}

bool feedback_accepted(const std::string& json) {
    return reply_value(json, "SELECT json_extract(?1,'$.status') WHERE json_valid(?1) AND "
                             "json_type(?1,'$.error') IS NULL AND json_type(?1,'$.ok') IS NOT 'false'") == "ok";
}

std::string parse_lookup(const std::string& json) {
    auto out = reply_value(json, "SELECT json_extract(?1,'$.recording_mbid') WHERE json_valid(?1) "
                                 "AND json_type(?1,'$.error') IS NULL");
    return is_mbid(out) ? out : std::string();
}

bool is_mbid(const std::string& s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < s.size(); ++i) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
        if (dash ? s[i] != '-' : !isxdigit(static_cast<unsigned char>(s[i]))) return false;
    }
    return true;
}

std::string feedback_body(const std::string& mbid, int score) {
    return "{\"recording_mbid\":\"" + mbid + "\",\"score\":" + std::to_string(score) + "}";
}

std::string listen_count_url(const std::string& user) {
    return "https://api.listenbrainz.org/1/user/" + percent_encode(user) + "/listen-count";
}

int64_t parse_listen_count(const std::string& json) {
    sqlite3* db = nullptr;
    int64_t count = -1;
    if (sqlite3_open(":memory:", &db) == SQLITE_OK) {
        statement q(db, "SELECT json_extract(?1,'$.payload.count') WHERE json_valid(?1)");
        if (q.s) {
            sqlite3_bind_text(q.s, 1, json.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(q.s) == SQLITE_ROW && sqlite3_column_type(q.s, 0) == SQLITE_INTEGER)
                count = sqlite3_column_int64(q.s, 0);
        }
    }
    sqlite3_close(db);
    return count;
}

bool listens_missing(int64_t remote, int64_t local, int64_t& known_gap) {
    const int64_t gap = remote > local ? remote - local : 0;
    if (gap > known_gap) return true;
    known_gap = gap;
    return false;
}

std::string listens_url(const std::string& user, int count, int64_t max_ts, int64_t min_ts) {
    std::string url = "https://api.listenbrainz.org/1/user/" + percent_encode(user) + "/listens?count=" +
                      std::to_string(count);
    if (max_ts > 0) url += "&max_ts=" + std::to_string(max_ts);
    else if (min_ts > 0) url += "&min_ts=" + std::to_string(min_ts);
    return url;
}

bool next_page(bool forward, int64_t oldest, int64_t newest, int64_t& max_ts, int64_t& min_ts) {
    if (forward) {
        if (newest - 1 <= min_ts) return false;
        min_ts = newest - 1;
    } else {
        if (max_ts && oldest + 1 >= max_ts) return false;
        max_ts = oldest + 1;
    }
    return true;
}

bool is_temporary_listenbrainz_error(int error_code) {
    return error_code == 429 || error_code == 500 || error_code == 502 || error_code == 503 || error_code == 504;
}

} // namespace upc
