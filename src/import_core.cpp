#include "import_core.h"
#include "maintenance.h"
#include "time_format.h"

#include <charconv>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <stdexcept>
#include <unordered_set>

#include "../third_party/sqlite/sqlite3.h"

namespace upc {

namespace {

uint32_t read_u32(const unsigned char* p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

// Playcount 2003's index GUID; the table without _data maps "<subsong>+<path>" to the record's hash.
constexpr char pc2003_map[] = "metadb_index_BE36C585_58CE_4465_9825_F2CA30CCEEED";

// foobar2000's metadb.sqlite, opened read-only: we never write to foobar2000's own database.
struct ro_metadb {
    sqlite3* db = nullptr;
    explicit ro_metadb(const std::string& path) {
        std::string uri = "file:";
        for (char c : path) {
            if (c == '\\') uri += '/';
            else if (c == '%' || c == '?' || c == '#') uri += c == '%' ? "%25" : c == '?' ? "%3f" : "%23";
            else uri += c;
        }
        uri += "?mode=ro";
        if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
            std::string err = db ? sqlite3_errmsg(db) : "out of memory";
            sqlite3_close(db);
            throw std::runtime_error("cannot open " + path + ": " + err);
        }
        sqlite3_busy_timeout(db, 5000);
    }
    ~ro_metadb() { sqlite3_close(db); }
    ro_metadb(const ro_metadb&) = delete;
    ro_metadb& operator=(const ro_metadb&) = delete;

    template <typename F> void query(const std::string& sql, const char* missing, F&& row) {
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string(missing) + sqlite3_errmsg(db));
        int rc;
        while ((rc = sqlite3_step(s)) == SQLITE_ROW) row(s);
        sqlite3_finalize(s);
        if (rc != SQLITE_DONE) throw std::runtime_error(std::string("reading failed: ") + sqlite3_errmsg(db));
    }
};

std::string xml_escape(const std::string& in) {
    std::string out;
    for (char c : in) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out += c;
        }
    }
    return out;
}

} // namespace

record merge(record existing, const record& imported) {
    existing.playcount = std::max(existing.playcount, imported.playcount);
    existing.first_played = earliest(existing.first_played, imported.first_played);
    existing.added = earliest(existing.added, imported.added);
    existing.last_played = std::max(existing.last_played, imported.last_played);
    if (!existing.rating) existing.rating = imported.rating;
    if (!existing.loved) existing.loved = imported.loved; // a mark already set (loved or hated) stays
    return existing;
}

record replace_stats(record existing, const record& imported) {
    existing.playcount = imported.playcount;
    existing.first_played = imported.first_played;
    existing.last_played = imported.last_played;
    if (imported.added) existing.added = imported.added;
    if (imported.rating) existing.rating = imported.rating;
    if (imported.loved) existing.loved = imported.loved;
    return existing;
}

bool same_stats(const record& a, const record& b) {
    return a.playcount == b.playcount && a.first_played == b.first_played && a.added == b.added &&
           a.last_played == b.last_played && a.rating == b.rating && a.loved == b.loved;
}

int64_t parse_local_datetime(const std::string& text) {
    std::tm tm{};
    char tail;
    if (sscanf_s(text.c_str(), "%4d-%2d-%2d %2d:%2d:%2d%c", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour,
                 &tm.tm_min, &tm.tm_sec, &tail, 1u) != 6)
        return 0;
    if (tm.tm_year < 1971 || tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 || tm.tm_mday > 31) return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = -1;
    const auto input = tm;
    const auto t = std::mktime(&tm);
    if (tm.tm_year != input.tm_year || tm.tm_mon != input.tm_mon || tm.tm_mday != input.tm_mday ||
        tm.tm_hour != input.tm_hour || tm.tm_min != input.tm_min || tm.tm_sec != input.tm_sec) return 0;
    return t > 0 ? static_cast<int64_t>(t) : 0;
}

std::vector<int64_t> parse_played_times_ms(const std::string& text) {
    std::vector<int64_t> out;
    const auto open = text.find('[');
    if (open == std::string::npos || text.find_first_not_of(" \t\r\n") != open) return out;
    const char* p = text.c_str() + open + 1;
    while (*p && *p != ']') {
        char* end = nullptr;
        const long long ms = std::strtoll(p, &end, 10);
        if (end == p) { // not a number: skip to the next item
            while (*p && *p != ',' && *p != ']') ++p;
        } else {
            if (ms > 0) out.push_back(ms / 1000);
            p = end;
            while (*p && *p != ',' && *p != ']') ++p; // a fraction or trailing text
        }
        if (*p == ',') ++p;
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

pc2003_data read_playcount2003(const std::string& metadb_path) {
    ro_metadb db(metadb_path);
    auto query = [&](const std::string& sql, auto&& row) { db.query(sql, "Playcount 2003 data not found: ", row); };

    const std::string map = std::string("\"") + pc2003_map + "\"", data = std::string("\"") + pc2003_map + "_data\"";
    pc2003_data out;
    query("SELECT COUNT(*), SUM(NOT EXISTS (SELECT 1 FROM " + map + " m WHERE m.key = d.key)) FROM " + data + " d",
          [&](sqlite3_stmt* s) {
              out.records = static_cast<size_t>(sqlite3_column_int64(s, 0));
              out.orphans = static_cast<size_t>(sqlite3_column_int64(s, 1));
          });
    query("SELECT m.filename, d.value FROM " + map + " m JOIN " + data + " d ON d.key = m.key", [&](sqlite3_stmt* s) {
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
        const auto* blob = static_cast<const unsigned char*>(sqlite3_column_blob(s, 1));
        ++out.invalid;
        if (!name || !blob || sqlite3_column_bytes(s, 1) != 24) return;
        const char* plus = std::strchr(name, '+');
        if (!plus || !plus[1]) return;
        pc2003_row r;
        const auto parsed = std::from_chars(name, plus, r.subsong);
        if (parsed.ec != std::errc{} || parsed.ptr != plus) return;
        r.path = plus + 1;
        // 6 little-endian uint32: first_played, last_played, loved, playcount, rating, added
        r.rec.first_played = read_u32(blob);
        r.rec.last_played = read_u32(blob + 4);
        r.rec.loved = read_u32(blob + 8) != 0;
        r.rec.playcount = read_u32(blob + 12);
        const uint32_t rating = read_u32(blob + 16);
        if (read_u32(blob + 8) > 1) return;
        // The clock was wrong once: the plays still count.
        if (r.rec.last_played && r.rec.first_played > r.rec.last_played) std::swap(r.rec.first_played, r.rec.last_played);
        --out.invalid;
        if (rating > 5) ++out.unsupported_ratings;
        r.rec.rating = rating <= 5 ? rating : 0;
        r.rec.added = read_u32(blob + 20);
        out.rows.push_back(std::move(r));
    });
    return out;
}

std::unordered_map<std::string, uint64_t> read_foo_playcount_ids(const std::string& metadb_path) {
    std::string table = std::string("metadb_index_") + foo_playcount_mapping;
    std::replace(table.begin(), table.end(), '-', '_');
    ro_metadb db(metadb_path);
    std::unordered_map<std::string, uint64_t> out;
    bool exists = false;
    db.query("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = '" + table + "'", "",
             [&](sqlite3_stmt*) { exists = true; });
    if (!exists) return out;
    db.query("SELECT filename, key FROM \"" + table + "\"", "foo_playcount's track IDs not readable: ",
             [&](sqlite3_stmt* s) {
                 const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(s, 0));
                 if (name) out[name] = static_cast<uint64_t>(sqlite3_column_int64(s, 1));
             });
    return out;
}

std::string foo_playcount_xml(const std::vector<foo_playcount_entry>& entries) {
    // Byte for byte as foo_playcount writes it: no XML declaration, LF line ends, Windows FILETIME dates with the
    // same date in local time beside them, ratings on its 0-255 scale.
    static constexpr int rating_scale[] = {0, 63, 106, 149, 191, 234};
    auto date = [](std::string& out, const char* name, int64_t unix) {
        if (!unix) return;
        const int64_t filetime = (unix + 11644473600LL) * 10000000LL;
        out += std::string(" ") + name + "=\"" + std::to_string(filetime) + "\" " + name + "Friendly=\"" +
               format_date(unix) + "\"";
    };
    std::string out = std::string("<PlaybackStatistics Version=\"3.0\" Mapping=\"") + foo_playcount_mapping + "\">\n";
    for (const auto& e : entries) {
        char id[17];
        std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(e.id));
        out += std::string("  <Entry ID=\"") + id + "\" Count=\"" + std::to_string(e.rec.playcount) + "\"";
        date(out, "FirstPlayed", e.rec.first_played);
        date(out, "LastPlayed", e.rec.last_played);
        date(out, "Added", e.rec.added);
        if (e.rec.rating >= 1 && e.rec.rating <= 5)
            out += " Rating=\"" + std::to_string(rating_scale[e.rec.rating]) + "\" RatingFriendly=\"" +
                   std::to_string(e.rec.rating) + "\"";
        out += " >\n";
        // Subsong only when not 0, as foo_playcount writes it: tracks of one CUE sheet share its path.
        for (const auto& [p, subsong] : e.paths)
            out += "<Item Path=\"" + xml_escape(p) + "\"" +
                   (subsong ? " Subsong=\"" + std::to_string(subsong) + "\"" : std::string()) + "></Item>";
        out += "  </Entry>\n";
    }
    return out + "</PlaybackStatistics>";
}

namespace {

// ';' quoted too: a spreadsheet in a European locale splits on it.
std::string csv_field(const std::string& s) {
    if (s.find_first_of(",;\"\r\n") == std::string::npos) return s;
    std::string out = "\"";
    for (char c : s) out += c == '"' ? std::string("\"\"") : std::string(1, c);
    return out + '"';
}

std::string utc_text(int64_t t) {
    std::tm tm{};
    const std::time_t tt = static_cast<std::time_t>(t);
    gmtime_s(&tm, &tt);
    char buf[24];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// "2026-10-16T11:05:09Z" -> unix time; 0 if not exactly that form or not a real date.
int64_t parse_utc(const std::string& text) {
    std::tm tm{};
    if (text.size() != 20 || text[10] != 'T' || text[19] != 'Z' ||
        sscanf_s(text.c_str(), "%4d-%2d-%2dT%2d:%2d:%2dZ", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour,
                 &tm.tm_min, &tm.tm_sec) != 6)
        return 0;
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    const auto input = tm;
    const auto t = _mkgmtime(&tm);
    if (tm.tm_year != input.tm_year || tm.tm_mon != input.tm_mon || tm.tm_mday != input.tm_mday ||
        tm.tm_hour != input.tm_hour || tm.tm_min != input.tm_min || tm.tm_sec != input.tm_sec) return 0;
    return t > 0 ? static_cast<int64_t>(t) : 0;
}

// RFC 4180: fields split by `sep`, "" inside quotes is one quote, line ends CRLF or LF. Each record with the line it
// starts on.
std::vector<std::pair<size_t, std::vector<std::string>>> csv_records(const std::string& text, size_t from, char sep) {
    std::vector<std::pair<size_t, std::vector<std::string>>> out;
    std::vector<std::string> fields(1);
    size_t line = 1, start = 1;
    bool quoted = false;
    for (size_t i = from; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted) {
            if (c == '"' && i + 1 < text.size() && text[i + 1] == '"') fields.back() += text[i++];
            else if (c == '"') quoted = false;
            else {
                if (c == '\n') ++line;
                fields.back() += c;
            }
        } else if (c == '"') quoted = true;
        else if (c == sep) fields.emplace_back();
        else if (c == '\r' || c == '\n') {
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
            out.emplace_back(start, std::move(fields));
            fields.assign(1, {});
            start = ++line;
        } else fields.back() += c;
    }
    if (fields.size() > 1 || !fields[0].empty()) out.emplace_back(start, std::move(fields));
    return out;
}

enum csv_col { c_key, c_artist, c_title, c_album, c_path, c_subsong, c_playcount, c_rating, c_loved, c_added,
               c_first_played, c_last_played, c_plays, c_count };
constexpr const char* csv_names[c_count] = {"key", "artist", "title", "album", "path", "subsong", "playcount",
                                            "rating", "loved", "added", "first_played", "last_played", "plays"};

} // namespace

std::string records_csv(const std::vector<csv_row>& rows, const std::string& zone) {
    const std::string local = " (local, " + zone + ")";
    std::string out = "\xEF\xBB\xBF";
    for (int c = 0; c < c_count; ++c)
        out += csv_field(csv_names[c] + (c >= c_added && c <= c_last_played ? local : "")) +
               (c == c_plays ? " (UTC)\r\n" : ",");
    auto date = [](int64_t t) { return t ? format_date(t) : std::string(); };
    for (const auto& row : rows) {
        const auto& r = row.rec;
        std::string history;
        for (const auto at : row.plays) history += (history.empty() ? "" : "|") + utc_text(at);
        for (const std::string& f : {row.key, r.artist, r.title, r.album, r.path, std::to_string(r.subsong),
                                     std::to_string(r.playcount), r.rating ? std::to_string(r.rating) : std::string(),
                                     r.loved ? std::to_string(r.loved) : std::string(), date(r.added),
                                     date(r.first_played), date(r.last_played)})
            out += csv_field(f) + ',';
        out += csv_field(history) + "\r\n";
    }
    return out;
}

csv_file parse_records_csv(const std::string& text) {
    const size_t from = text.rfind("\xEF\xBB\xBF", 0) == 0 ? 3 : 0;
    const auto header = text.substr(from, text.find_first_of("\r\n", from) - from);
    const char sep = std::count(header.begin(), header.end(), ';') > std::count(header.begin(), header.end(), ',')
                         ? ';' : ',';
    const auto records = csv_records(text, from, sep);
    if (records.empty()) throw std::runtime_error("the file is empty");

    csv_file out;
    int at[c_count];
    std::fill(std::begin(at), std::end(at), -1);
    const auto& head = records[0].second;
    for (size_t i = 0; i < head.size(); ++i) {
        const auto name = head[i].substr(0, head[i].find(" ("));
        for (int c = 0; c < c_count; ++c)
            if (name == csv_names[c] && at[c] < 0) at[c] = static_cast<int>(i);
        const auto local = head[i].find("(local, ");
        if (local != std::string::npos && out.zone.empty())
            out.zone = head[i].substr(local + 8, head[i].find(')', local) - local - 8);
    }
    if (at[c_key] < 0) throw std::runtime_error("the first line has no \"key\" column");
    out.has_plays = at[c_plays] >= 0;

    std::unordered_set<std::string> seen;
    for (size_t r = 1; r < records.size(); ++r) {
        const auto& [line, f] = records[r];
        if (f.size() == 1 && f[0].empty()) continue; // blank line
        static const std::string none;
        auto get = [&](int c) -> const std::string& {
            return at[c] >= 0 && static_cast<size_t>(at[c]) < f.size() ? f[at[c]] : none;
        };
        std::string error;
        auto fail = [&](const std::string& what) { if (error.empty()) error = what; };
        auto number = [&](int c, int64_t lo, int64_t hi) -> int64_t {
            const auto& s = get(c);
            int64_t v = 0;
            if (s.empty()) return 0;
            const auto res = std::from_chars(s.data(), s.data() + s.size(), v);
            if (res.ec != std::errc{} || res.ptr != s.data() + s.size() || v < lo || v > hi)
                fail(std::string("bad ") + csv_names[c] + " \"" + s + "\"");
            return v < lo || v > hi ? 0 : v;
        };
        auto date = [&](int c) -> int64_t {
            const auto& s = get(c);
            const auto t = s.empty() ? 0 : parse_local_datetime(s);
            if (!s.empty() && !t) fail(std::string("bad ") + csv_names[c] + " \"" + s + "\" (expected 2026-10-16 13:05:09)");
            return t;
        };
        csv_row row;
        row.line = line;
        row.key = get(c_key);
        row.rec.artist = get(c_artist);
        row.rec.title = get(c_title);
        row.rec.album = get(c_album);
        row.rec.path = get(c_path);
        row.rec.subsong = static_cast<uint32_t>(number(c_subsong, 0, UINT32_MAX));
        row.rec.playcount = static_cast<uint32_t>(number(c_playcount, 0, UINT32_MAX));
        row.rec.rating = static_cast<uint32_t>(number(c_rating, 0, 5));
        row.rec.loved = static_cast<int>(number(c_loved, -1, 1));
        row.rec.added = date(c_added);
        row.rec.first_played = date(c_first_played);
        row.rec.last_played = date(c_last_played);
        const auto& history = get(c_plays);
        // A spreadsheet keeps at most 32,767 characters of a cell: the rest of a longer history is gone. A whole
        // history is never exactly that long (20 characters a play and a separator); a longer one wasn't cut.
        if (history.size() == 32767) fail("plays cut off at a spreadsheet's 32,767-character cell limit");
        for (size_t p = 0; p < history.size() && error.empty();) {
            const auto end = std::min(history.find('|', p), history.size());
            const auto item = history.substr(p, end - p);
            if (const auto t = parse_utc(item)) row.plays.push_back(t);
            else fail("bad play time \"" + item + "\" (expected 2026-10-16T11:05:09Z)");
            p = end + 1;
        }
        std::sort(row.plays.begin(), row.plays.end());
        row.plays.erase(std::unique(row.plays.begin(), row.plays.end()), row.plays.end());
        if (row.key.find_first_not_of(" \t") == std::string::npos) fail("no key");
        else if (error.empty() && !seen.insert(row.key).second) fail("same key as an earlier line");
        if (error.empty()) out.rows.push_back(std::move(row));
        else out.errors.push_back("line " + std::to_string(line) + ": " + error);
    }
    return out;
}

csv_change csv_add(const record& ours, const std::vector<int64_t>& our_plays, const csv_row& row) {
    csv_change out{merge(ours, row.rec)};
    std::set_difference(row.plays.begin(), row.plays.end(), our_plays.begin(), our_plays.end(),
                        std::back_inserter(out.add_plays));
    auto undated = [](const record& r, size_t dated) { return r.playcount > dated ? r.playcount - dated : 0; };
    out.rec.playcount = static_cast<uint32_t>(our_plays.size() + out.add_plays.size() +
                                              std::max(undated(ours, our_plays.size()), undated(row.rec, row.plays.size())));
    if (!out.add_plays.empty()) {
        out.rec.first_played = earliest(out.rec.first_played, out.add_plays.front());
        out.rec.last_played = std::max(out.rec.last_played, out.add_plays.back());
    }
    return out;
}

csv_change csv_overwrite(const record& ours, const std::vector<int64_t>& our_plays, const csv_row& row,
                         bool has_plays) {
    csv_change out{ours};
    auto& r = out.rec;
    r.playcount = row.rec.playcount;
    r.rating = row.rec.rating;
    r.loved = row.rec.loved;
    r.added = row.rec.added;
    r.first_played = row.rec.first_played;
    r.last_played = row.rec.last_played;
    if (has_plays && row.plays != our_plays) {
        out.clear_plays = true;
        out.add_plays = row.plays;
    }
    r.playcount = std::max<uint32_t>(r.playcount, static_cast<uint32_t>((has_plays ? row.plays : our_plays).size()));
    return out;
}

} // namespace upc
