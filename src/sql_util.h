#pragma once
// Small SQLite helpers shared by the database and the Last.fm and ListenBrainz readers (which read JSON replies with
// SQLite's JSON functions).
#include <cctype>
#include <cstdio>
#include <stdexcept>
#include <string>

#include "../third_party/sqlite/sqlite3.h"

namespace upc {

// A prepared statement that owns its handle. Throws std::runtime_error when SQLite reports an error.
struct statement {
    sqlite3_stmt* s = nullptr;
    statement(sqlite3* db, const std::string& sql) {
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("SQLite prepare failed: ") + sqlite3_errmsg(db));
    }
    // A write: runs it and makes it ready for the next values.
    void run() {
        const int rc = sqlite3_step(s);
        sqlite3_reset(s);
        if (rc != SQLITE_DONE) throw std::runtime_error(std::string("SQLite write failed: ") + sqlite3_errmsg(sqlite3_db_handle(s)));
    }
    // A read: false after the last row.
    bool next() {
        const int rc = sqlite3_step(s);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE)
            throw std::runtime_error(std::string("SQLite read failed: ") + sqlite3_errmsg(sqlite3_db_handle(s)));
        return rc == SQLITE_ROW;
    }
    statement(const statement&) = delete;
    statement& operator=(const statement&) = delete;
    ~statement() { sqlite3_finalize(s); }
};

// An empty database for the JSON functions. If it can't be opened, the first statement throws.
struct memory_db {
    sqlite3* db = nullptr;
    memory_db() { sqlite3_open(":memory:", &db); }
    memory_db(const memory_db&) = delete;
    memory_db& operator=(const memory_db&) = delete;
    ~memory_db() { sqlite3_close(db); }
};

inline std::string text(sqlite3_stmt* s, int col) {
    const auto* p = sqlite3_column_text(s, col);
    return p ? reinterpret_cast<const char*>(p) : "";
}

inline std::string percent_encode(const std::string& in) {
    std::string out;
    for (unsigned char c : in) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

} // namespace upc
