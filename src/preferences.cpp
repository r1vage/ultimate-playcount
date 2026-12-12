#include "stdafx.h"

#include <algorithm>

#include <helpers/DarkMode.h>
#include <helpers/atl-misc.h>

#include "config.h"
#include "resource.h"

namespace {

using namespace upc_cfg;

struct {
    pfc::string8 key, prefix;
    bool legacy_names = false, enhanced_names = false, lfm_names = false, ignore_case = true;
} g_startup;
FB2K_RUN_ON_INIT([] {
    g_startup.key = key.get();
    g_startup.prefix = prefix.get();
    g_startup.legacy_names = legacy_names.get();
    g_startup.enhanced_names = enhanced_names.get();
    g_startup.lfm_names = lfm_names.get();
    g_startup.ignore_case = ignore_case.get();
});

// Every setting on the page, once: control, stored value, default.
struct text_setting {
    int id;
    cfg_string& var;
    const char* def;
};
struct check_setting {
    int id;
    cfg_bool& var;
    bool def;
};
struct number_setting {
    int id;
    cfg_int& var;
    int def, min, max; // an empty or out-of-range box means the default / nearest limit
};
const text_setting texts[] = {{IDC_KEY, key, default_key},
                              {IDC_PREFIX, prefix, default_prefix},
                              {IDC_LB_USER, listenbrainz_user, ""},
                              {IDC_LB_TOKEN, listenbrainz_token, ""},
                              {IDC_LASTFM_USER, lastfm_user, ""},
                              {IDC_LASTFM_KEY, lastfm_key, ""}};
const check_setting checks[] = {{IDC_LB_AUTO, listenbrainz_auto, true},
                                {IDC_IGNORE_OUTSIDE, ignore_outside, false}, {IDC_COUNT_SKIPS, count_skips, false}, {IDC_DEBUG, debug, false},
                                {IDC_LOG_EVENTS, log_events, false},         {IDC_LEGACY_NAMES, legacy_names, false},
                                {IDC_ENHANCED_NAMES, enhanced_names, false},
                                {IDC_LFM_NAMES, lfm_names, false},
                                {IDC_LASTFM_FEEDS, lastfm_feeds, false},
                                {IDC_LASTFM_UPDATE, lastfm_update, true},
                                {IDC_LASTFM_ON_END, lastfm_on_end, true},
                                {IDC_LASTFM_BACKGROUND, lastfm_background, true},
                                {IDC_AUTO_CLEAN, auto_clean, false},         {IDC_AUTO_BACKUP, auto_backup, true},
                                {IDC_IGNORE_CASE, ignore_case, true},        {IDC_FOLLOW_EDITS, follow_edits, true}};
const number_setting numbers[] = {{IDC_PERCENT, count_percent, default_count_percent, 1, 100},
                                  {IDC_SECONDS, count_seconds, default_count_seconds, 1, 86400},
                                  {IDC_AUTO_CLEAN_DAYS, auto_clean_days, 365, 1, 100000},
                                  {IDC_AUTO_BACKUP_DAYS, auto_backup_days, 1, 1, 365},
                                  {IDC_BACKUP_KEEP, backup_keep, 10, 1, 1000},
                                  {IDC_LASTFM_SUMMARY, lastfm_summary_every, 50, 1, 100000}};
constexpr int mode_ids[] = {IDC_MODE_PERCENT, IDC_MODE_SECONDS, IDC_MODE_END}; // index = upc::count_mode

// One dialog class for all three pages: each page's dialog resource holds only its own controls, and every
// setting whose control isn't on the page is skipped.
template <int Dialog> class page_dialog : public CDialogImpl<page_dialog<Dialog>>, public preferences_page_instance {
public:
    enum { IDD = Dialog };

    page_dialog(preferences_page_callback::ptr callback) : m_callback(callback) {}

    t_uint32 get_state() override {
        t_uint32 state = preferences_state::resettable | preferences_state::dark_mode_supported;
        if (changed()) state |= preferences_state::changed;
        if (restart_changed()) state |= preferences_state::needs_restart;
        return state;
    }

    void apply() override {
        for (auto& s : texts)
            if (has(s.id)) s.var.set(text(s.id));
        // A blank key would give every track the same record.
        if (has(IDC_KEY) && text(IDC_KEY).is_empty()) {
            key.set(default_key);
            uSetDlgItemText(*this, IDC_KEY, default_key);
        }
        for (auto& s : checks)
            if (has(s.id)) s.var.set(checked(s.id));
        for (auto& s : numbers)
            if (has(s.id)) s.var.set(number(s));
        if (has(mode_ids[0])) count_mode.set(mode());
        m_callback->on_state_changed();
    }

    void reset() override {
        for (auto& s : texts)
            if (has(s.id)) uSetDlgItemText(*this, s.id, s.def);
        for (auto& s : checks)
            if (has(s.id)) this->CheckDlgButton(s.id, s.def);
        for (auto& s : numbers)
            if (has(s.id)) this->SetDlgItemInt(s.id, s.def, FALSE);
        if (has(mode_ids[0])) show_mode(default_count_mode);
        m_callback->on_state_changed();
    }

    BEGIN_MSG_MAP_EX(page_dialog)
        MSG_WM_INITDIALOG(on_init)
        COMMAND_CODE_HANDLER_EX(EN_CHANGE, on_change)
        COMMAND_CODE_HANDLER_EX(BN_CLICKED, on_change)
    END_MSG_MAP()

private:
    BOOL on_init(CWindow, LPARAM) {
        m_dark.AddDialogWithControls(*this);
        for (auto& s : texts)
            if (has(s.id)) uSetDlgItemText(*this, s.id, s.var.get());
        for (auto& s : checks)
            if (has(s.id)) this->CheckDlgButton(s.id, s.var.get());
        for (auto& s : numbers)
            if (has(s.id)) this->SetDlgItemInt(s.id, static_cast<UINT>(s.var.get()), FALSE);
        if (has(mode_ids[0])) show_mode(static_cast<int>(count_mode.get()));
        return FALSE;
    }

    void on_change(UINT, int id, CWindow) {
        // The mode radios sit between other controls, so Windows can't group them: tick the clicked one here.
        for (int i = 0; i < static_cast<int>(std::size(mode_ids)); ++i)
            if (id == mode_ids[i]) show_mode(i);
        m_callback->on_state_changed();
    }

    void show_mode(int mode) {
        for (int i = 0; i < static_cast<int>(std::size(mode_ids)); ++i) this->CheckDlgButton(mode_ids[i], i == mode);
    }
    int mode() {
        for (int i = 0; i < static_cast<int>(std::size(mode_ids)); ++i)
            if (checked(mode_ids[i])) return i;
        return default_count_mode;
    }

    bool has(int id) { return this->GetDlgItem(id) != NULL; }
    pfc::string8 text(int id) { return uGetDlgItemText(*this, id); }
    bool checked(int id) { return this->IsDlgButtonChecked(id) == BST_CHECKED; }
    int64_t number(const number_setting& s) {
        BOOL ok = FALSE;
        const UINT v = this->GetDlgItemInt(s.id, &ok, FALSE);
        if (!ok) return s.def;
        return std::clamp<int64_t>(v, s.min, s.max);
    }

    // Against the values in use since startup, so the restart hint stays after Apply.
    bool restart_changed() {
        return has(IDC_KEY) && (text(IDC_KEY) != g_startup.key || text(IDC_PREFIX) != g_startup.prefix ||
                                checked(IDC_LEGACY_NAMES) != g_startup.legacy_names ||
                                checked(IDC_ENHANCED_NAMES) != g_startup.enhanced_names ||
                                checked(IDC_LFM_NAMES) != g_startup.lfm_names ||
                                checked(IDC_IGNORE_CASE) != g_startup.ignore_case);
    }
    bool changed() {
        for (auto& s : texts)
            if (has(s.id) && text(s.id) != s.var.get()) return true;
        for (auto& s : checks)
            if (has(s.id) && checked(s.id) != s.var.get()) return true;
        for (auto& s : numbers)
            if (has(s.id) && number(s) != s.var.get()) return true;
        return has(mode_ids[0]) && mode() != count_mode.get();
    }

    const preferences_page_callback::ptr m_callback;
    fb2k::CDarkModeHooks m_dark;
};

constexpr GUID guid_page_main = {0xf3a1c2d4, 0x6b7e, 0x4c58, {0x9a, 0x0b, 0x1e, 0x2f, 0x3a, 0x4b, 0x5c, 0x6d}};

class page_main : public preferences_page_impl<page_dialog<IDD_PREFERENCES>> {
public:
    const char* get_name() override { return "Ultimate Playcount"; }
    GUID get_guid() override { return guid_page_main; }
    GUID get_parent_guid() override { return guid_tools; }
};
preferences_page_factory_t<page_main> g_page_main;

class page_records : public preferences_page_impl<page_dialog<IDD_PREFS_RECORDS>> {
public:
    const char* get_name() override { return "Records and fields"; }
    GUID get_guid() override { return {0x7ce0ea6a, 0x66bc, 0x4826, {0x97, 0x92, 0x04, 0x6c, 0x80, 0x9b, 0x91, 0xde}}; }
    GUID get_parent_guid() override { return guid_page_main; }
};
preferences_page_factory_t<page_records> g_page_records;

class page_maintenance : public preferences_page_impl<page_dialog<IDD_PREFS_MAINTENANCE>> {
public:
    const char* get_name() override { return "Cleanup and backups"; }
    GUID get_guid() override { return {0x92374f2c, 0xc22c, 0x4985, {0xb2, 0xca, 0xba, 0x0a, 0x35, 0x0f, 0xdd, 0xcc}}; }
    GUID get_parent_guid() override { return guid_page_main; }
};
preferences_page_factory_t<page_maintenance> g_page_maintenance;

class page_lastfm : public preferences_page_impl<page_dialog<IDD_PREFS_LASTFM>> {
public:
    const char* get_name() override { return "Last.fm"; }
    GUID get_guid() override { return {0x3d8f1b64, 0xe7a2, 0x4c09, {0x95, 0x1b, 0x6a, 0x72, 0xd0, 0x4e, 0x38, 0xc5}}; }
    GUID get_parent_guid() override { return guid_page_main; }
};
preferences_page_factory_t<page_lastfm> g_page_lastfm;

class page_listenbrainz : public preferences_page_impl<page_dialog<IDD_PREFS_LISTENBRAINZ>> {
public:
    const char* get_name() override { return "ListenBrainz"; }
    GUID get_guid() override { return {0xd5a07c38, 0x1f92, 0x4e6b, {0xa4, 0x17, 0x8b, 0x30, 0xe9, 0x6d, 0x52, 0xc1}}; }
    GUID get_parent_guid() override { return guid_page_main; }
};
preferences_page_factory_t<page_listenbrainz> g_page_listenbrainz;

} // namespace
