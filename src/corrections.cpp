#include "stdafx.h"

#include <set>

#include <helpers/DarkMode.h>
#include <helpers/atl-misc.h>

#include "core.h"
#include "maintenance.h"
#include "resource.h"
#include "time_format.h"

namespace upc_fb {

namespace {

struct correction {
    std::vector<std::pair<std::string, upc::record>> recs;
    std::vector<std::string> clear; // keys whose dated plays are replaced by `plays`
    std::vector<std::pair<std::string, int64_t>> plays;
    metadb_handle_list tracks;
    uint64_t revision = g_store.revision();
};

// `change` edits the record and its dated plays, and says whether it changed anything.
template <typename F> correction plan(metadb_handle_list_cref tracks, F change) {
    correction out;
    std::set<std::string> seen;
    for (const auto& track : tracks) {
        std::string key;
        if (is_ignored(track) || !key_of(track, key)) continue;
        out.tracks.add_item(track);
        if (!seen.insert(key).second) continue;
        auto rec = g_store.get(key).value_or(upc::record{});
        const auto before = g_store.play_times(key);
        auto times = before;
        if (!change(rec, times)) continue;
        if (!rec.added) rec.added = unix_now();
        set_label(rec, track);
        if (times != before) {
            out.clear.push_back(key);
            for (const auto at : times) out.plays.emplace_back(key, at);
        }
        out.recs.emplace_back(std::move(key), std::move(rec));
    }
    return out;
}

void apply(const correction& c) {
    try {
        const auto backup = make_backup("correction");
        g_store.put_many(c.recs, {}, {}, c.plays, {}, c.revision, {}, {}, nullptr, c.clear);
        FB2K_console_formatter() << log_prefix << "Play count corrected for " << c.recs.size()
                                 << " tracks. Backup: " << backup;
    } catch (const std::exception& e) {
        popup_message::g_complain("Ultimate Playcount: could not correct the play count, nothing was changed", e);
        return;
    }
    metadb_io::get()->dispatch_refresh(c.tracks);
}

class play_count_dialog : public CDialogImpl<play_count_dialog> {
public:
    enum { IDD = IDD_PLAY_COUNT };
    uint32_t value = 0;

    BEGIN_MSG_MAP_EX(play_count_dialog)
        MSG_WM_INITDIALOG(on_init)
        COMMAND_ID_HANDLER_EX(IDOK, on_close)
        COMMAND_ID_HANDLER_EX(IDCANCEL, on_close)
    END_MSG_MAP()

private:
    BOOL on_init(CWindow, LPARAM) {
        m_dark.AddDialogWithControls(*this);
        CEdit edit(GetDlgItem(IDC_PLAY_COUNT));
        edit.SetLimitText(9); // always fits the record
        SetDlgItemInt(IDC_PLAY_COUNT, value, FALSE);
        CenterWindow(GetParent());
        edit.SetSelAll();
        edit.SetFocus();
        return FALSE; // the focus is set
    }
    void on_close(UINT, int id, CWindow) {
        if (id == IDOK) {
            BOOL ok = FALSE;
            value = GetDlgItemInt(IDC_PLAY_COUNT, &ok, FALSE);
            if (!ok) { // empty field
                MessageBeep(MB_ICONWARNING);
                return;
            }
        }
        EndDialog(id);
    }
    fb2k::CDarkModeHooks m_dark;
};

} // namespace

void remove_last_play(metadb_handle_list_cref tracks) {
    if (!g_store.is_open()) return;
    constexpr char title[] = "Remove last play";
    const auto c = plan(tracks, upc::remove_last_play);
    if (c.recs.empty()) {
        popup_message::g_show("Ultimate Playcount has no plays of the selected tracks.", title);
        return;
    }
    pfc::string_formatter msg;
    if (c.recs.size() == 1) {
        const auto& [key, after] = c.recs.front();
        const auto before = g_store.get(key).value_or(upc::record{});
        auto date = [](int64_t at) { return at ? upc::format_date(at) : std::string("never"); };
        msg << "Remove the last play of \"" << after.artist.c_str() << " - " << after.title.c_str()
            << "\"?\n\nPlay count: " << before.playcount << ", will be " << after.playcount
            << "\nLast played: " << date(before.last_played).c_str() << ", will be " << date(after.last_played).c_str();
    } else {
        msg << "Remove the last play of each of these " << c.recs.size() << " tracks?";
    }
    msg << "\n\nLast.fm and ListenBrainz are not changed. A backup is made first.";
    if (uMessageBox(core_api::get_main_window(), msg, title, MB_YESNO | MB_ICONQUESTION) == IDYES) apply(c);
}

void set_play_count(metadb_handle_list_cref tracks) {
    if (!g_store.is_open()) return;
    play_count_dialog dialog;
    std::string key;
    if (tracks.get_count() == 1 && key_of(tracks[0], key))
        dialog.value = g_store.get_stats(key).value_or(upc::record{}).playcount;
    if (dialog.DoModal(core_api::get_main_window()) != IDOK) return;
    const auto c = plan(tracks, [n = dialog.value](upc::record& r, std::vector<int64_t>& times) {
        const bool clear = !n && (r.first_played || r.last_played || !times.empty());
        if (r.playcount == n && !clear) return false;
        r.playcount = n;
        if (!n) { // as if never played
            r.first_played = r.last_played = 0;
            times.clear();
        }
        return true;
    });
    if (!c.recs.empty()) apply(c);
}

} // namespace upc_fb
