#pragma once
// Import helpers with no foobar2000 dependency: merging, Playcount 2003's stored format, date parsing.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "store.h"

namespace upc {

// Combines imported data into an existing record without double counting, so importing twice changes nothing:
// higher play count, earliest first played / added, latest last played, existing rating wins, loved if either.
record merge(record existing, const record& imported);

// Another plugin's local data replacing ours, the last import wins: play count and first / last played become the
// imported ones, nothing is added up or compared. Added date, rating and loved mark are taken when the import has
// one; an empty one leaves ours.
record replace_stats(record existing, const record& imported);

// Same statistics (labels not compared).
bool same_stats(const record& a, const record& b);

// "2026-10-16 13:05:09" in local time -> unix time; 0 if not a valid date.
int64_t parse_local_datetime(const std::string& text);

// Play times as Enhanced Playback Statistics' %played_times_js% gives them: a JSON array of Unix times in
// milliseconds, e.g. "[1760620000000,1760700000000]". Returns Unix seconds, sorted, without duplicates; items
// that aren't positive numbers are skipped, anything that isn't an array gives nothing.
std::vector<int64_t> parse_played_times_ms(const std::string& text);

struct pc2003_row {
    std::string path; // as foobar2000 stores it, e.g. "file://E:\..."
    uint32_t subsong = 0;
    record rec;
};

struct pc2003_data {
    std::vector<pc2003_row> rows; // one per known file
    size_t invalid = 0, unsupported_ratings = 0;
    size_t records = 0;           // stored records in total (several files can share one)
    size_t orphans = 0;           // records no file points to: can't be matched to a track
};

// Reads Playcount 2003's data from foobar2000's metadb.sqlite, read-only. Throws std::runtime_error.
pc2003_data read_playcount2003(const std::string& metadb_path);

// foo_playcount's index GUID: the Mapping its XML names, and its table in metadb.sqlite.
constexpr char foo_playcount_mapping[] = "C653739F-14B3-4EF2-819B-A3E2883230AE";

// The ID foo_playcount gave each track, by "<subsong>+<path>" (e.g. "0+file://E:\..."), as foobar2000 keeps them in
// metadb.sqlite, read-only. Empty if foo_playcount never ran. Throws std::runtime_error.
std::unordered_map<std::string, uint64_t> read_foo_playcount_ids(const std::string& metadb_path);

struct foo_playcount_entry {
    uint64_t id = 0;
    record rec;
    std::vector<std::pair<std::string, uint32_t>> paths; // native path and subsong of the tracks sharing the ID
};

// The XML foo_playcount's own export writes and its import reads (Library > Playback Statistics).
std::string foo_playcount_xml(const std::vector<foo_playcount_entry>& entries);

// ---- CSV: one row per record, its dated plays in one cell ----

struct csv_row {
    std::string key;
    record rec;                 // labels and numbers as in the file
    std::vector<int64_t> plays; // dated plays, Unix seconds, sorted
    size_t line = 0;            // where the row starts in the file (import only)
};

// UTF-8 with BOM and CRLF, for spreadsheets. Added / first / last played in local time, with `zone` (zone_name())
// in their column headers; the plays as "2026-10-16T11:05:09Z|..." in UTC.
std::string records_csv(const std::vector<csv_row>& rows, const std::string& zone);

struct csv_file {
    std::vector<csv_row> rows;
    std::vector<std::string> errors; // "line 12: ..." for each row left out
    bool has_plays = false;          // the file has a plays column
    std::string zone;                // from the date column headers; empty if they don't say
};

// Reads what records_csv writes, also after a spreadsheet saved it again: ';' as separator, columns moved, added
// or missing. Only "key" is required. A row with a value that can't be read is left out whole, with an error.
// Throws std::runtime_error if the first line has no key column.
csv_file parse_records_csv(const std::string& text);

// How a CSV row lands on the stored record `ours` (its dated plays `our_plays`, sorted). For a new record pass
// a record with the labels only and no plays.
struct csv_change {
    record rec;
    std::vector<int64_t> add_plays;
    bool clear_plays = false; // delete the stored history before adding add_plays
};

// Adding: dated plays missing here join the history and the play count. Plays without a date can't be told apart,
// so the larger number of them is kept, not the sum; importing the same file twice changes nothing. Dates, rating
// and loved mark as merge().
csv_change csv_add(const record& ours, const std::vector<int64_t>& our_plays, const csv_row& row);

// Overwriting: play count, dates, rating and loved mark become the file's, empty ones included; with
// `has_plays` the history too. The play count is never below the number of dated plays.
csv_change csv_overwrite(const record& ours, const std::vector<int64_t>& our_plays, const csv_row& row,
                         bool has_plays);

} // namespace upc
