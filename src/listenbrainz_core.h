#pragma once
// ListenBrainz: building requests and reading replies. No foobar2000 dependency.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "store.h"

namespace upc {

struct listens_page {
    std::vector<lastfm_row> items; // `album` holds the release name; `mbid` the recording id ListenBrainz mapped
    size_t raw_count = 0;          // listens in the reply, before unusable ones were left out: compare with the page size
    int error_code = 0;            // HTTP-style code from the reply, 0 = none
    std::string error;             // empty = fine
};

// Reads a GET /1/user/<name>/listens reply.
listens_page parse_listens(const std::string& json);

// GET /1/user/<name>/listen-count: how many listens ListenBrainz holds. -1 when the reply can't be read.
std::string listen_count_url(const std::string& user);
int64_t parse_listen_count(const std::string& json);

// Whether listens are missing here: ListenBrainz holds `remote`, `local` are stored. `known_gap` is the difference a
// full download could not close (the same listen twice, unusable ones); only a bigger one means something is missing.
// It follows the difference down.
bool listens_missing(int64_t remote, int64_t local, int64_t& known_gap);

// `max_ts`: only listens before it (0 = newest first from the top). `min_ts`: only listens after it. Not both.
std::string listens_url(const std::string& user, int count, int64_t max_ts, int64_t min_ts);

// After a full page whose listens run from `oldest` to `newest`: moves the cursor for the next page, walking forward
// from `min_ts` (sync since the last time) or back from `max_ts` (everything). Both limits leave their own second
// out, and a second can hold several listens, so pages overlap by one second (repeats are dropped when saving).
// False when the cursor can't move: no further page.
bool next_page(bool forward, int64_t oldest, int64_t newest, int64_t& max_ts, int64_t& min_ts);

// One page of GET /1/feedback/user/<name>/get-feedback?score=<1 or -1>&metadata=true: the loved or hated tracks.
struct feedback_page {
    std::vector<lastfm_row> items; // artist, track (empty when ListenBrainz doesn't know them), mbid
    size_t raw_count = 0;
    size_t total = 0;              // loved (or hated) tracks in all
    int64_t newest = 0;            // `created` of the first entry: ListenBrainz lists the newest first. 0 = none
    int error_code = 0;
    std::string error;             // empty = fine
};
feedback_page parse_feedback(const std::string& json);
std::string feedback_url(const std::string& user, int score, int count, size_t offset);

// Finding the recording id of a track without one (needs the user token).
std::string lookup_url(const std::string& artist, const std::string& title);
std::string token_owner(const std::string& json);
bool feedback_accepted(const std::string& json);
// The recording id, empty = ListenBrainz doesn't know the track. None: an error reply, ask again later.
std::optional<std::string> parse_lookup(const std::string& json);
// Body of POST /1/feedback/recording-feedback. `mbid` must be a plain recording id (see is_mbid).
// `score`: 1 = love, -1 = hate, 0 = neither.
std::string feedback_body(const std::string& mbid, int score);
bool is_mbid(const std::string& s);

// Busy or temporary: rate limit and server errors.
bool is_temporary_listenbrainz_error(int error_code);

} // namespace upc
