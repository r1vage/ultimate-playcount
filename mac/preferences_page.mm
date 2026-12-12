// foo_ultimate_playcount for macOS: the preferences pages (Preferences > Tools > Ultimate Playcount).
//
// Same settings, defaults and wording as the Windows dialogs in src/foo_ultimate_playcount.rc. The storage of the
// settings is src/config.cpp, shared with Windows. macOS preferences have no Apply button, so a change is stored at
// once; the page that holds settings that need a restart says so.
//
// Objective-C class names carry a unique prefix because Objective-C classes from all loaded components share one
// global namespace.

#import <Cocoa/Cocoa.h>

#include "../src/stdafx.h"
#include "../src/config.h"

using namespace upc_cfg;

namespace {

// The values in use since startup, so the restart hint stays after the setting was changed back and forth.
struct {
    pfc::string8 key, prefix;
    bool legacy_names = false, enhanced_names = false, lfm_names = false, ignore_case = true;
} g_startup;
FB2K_RUN_ON_INIT([] {
    g_startup.key = upc_cfg::key.get();
    g_startup.prefix = upc_cfg::prefix.get();
    g_startup.legacy_names = upc_cfg::legacy_names.get();
    g_startup.enhanced_names = upc_cfg::enhanced_names.get();
    g_startup.lfm_names = upc_cfg::lfm_names.get();
    g_startup.ignore_case = upc_cfg::ignore_case.get();
});

// One control and the setting behind it.
struct Binding {
    enum Kind { check, text, number, mode };
    Kind kind = check;
    cfg_bool* flag = nullptr;
    cfg_string* str = nullptr;
    cfg_int* num = nullptr;
    bool def_flag = false;
    const char* def_text = "";
    int64_t def_num = 0, min = 0, max = 0; // an empty or out-of-range box means the default / nearest limit
    int mode_index = 0;                    // upc::count_mode
};

enum Page { page_main, page_records, page_maintenance, page_lastfm, page_listenbrainz };

NSString* ns(const char* s) {
    NSString* r = s ? [NSString stringWithUTF8String:s] : nil;
    return r ?: @"";
}

} // namespace

@interface UPCPrefsController : NSViewController <NSTextFieldDelegate>
- (instancetype)initWithPage:(int)page;
@end

@implementation UPCPrefsController {
    int _page;
    std::vector<Binding> _binds;
    NSMutableArray<NSControl*>* _controls;  // same order as _binds; a control's tag is its index
    NSMutableArray<NSButton*>* _radios;     // the count modes, in upc::count_mode order
    NSStackView* _stack;
    NSTextField* _restartNote;
}

- (instancetype)initWithPage:(int)page {
    if ((self = [super initWithNibName:nil bundle:nil])) _page = page;
    return self;
}

// -- building blocks -----------------------------------------------------------------------------------------

static const CGFloat kTextWidth = 500;

- (void)bind:(const Binding&)b control:(NSControl*)c {
    c.tag = (NSInteger)_binds.size();
    _binds.push_back(b);
    [_controls addObject:c];
}

- (NSTextField*)label:(NSString*)s {
    return [NSTextField labelWithString:s];
}

- (NSTextField*)note:(NSString*)s {
    NSTextField* t = [NSTextField wrappingLabelWithString:s];
    t.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
    t.textColor = NSColor.secondaryLabelColor;
    t.preferredMaxLayoutWidth = kTextWidth;
    return t;
}

- (NSStackView*)row:(NSArray<NSView*>*)views {
    NSStackView* r = [NSStackView stackViewWithViews:views];
    r.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    r.alignment = NSLayoutAttributeCenterY;
    r.spacing = 6;
    return r;
}

- (NSView*)indented:(NSView*)v {
    NSStackView* r = [self row:@[ v ]];
    r.edgeInsets = NSEdgeInsetsMake(0, 20, 0, 0);
    return r;
}

- (void)add:(NSView*)v {
    [_stack addArrangedSubview:v];
}

- (void)addHeader:(NSString*)s {
    NSTextField* h = [NSTextField labelWithString:s];
    h.font = [NSFont boldSystemFontOfSize:NSFont.systemFontSize];
    NSView* last = _stack.arrangedSubviews.lastObject;
    if (last) [_stack setCustomSpacing:18 afterView:last];
    [_stack addArrangedSubview:h];
}

- (void)addNote:(NSString*)s {
    [self add:[self indented:[self note:s]]];
}

- (NSButton*)check:(NSString*)title var:(cfg_bool*)var def:(bool)def {
    NSButton* b = [NSButton checkboxWithTitle:title target:self action:@selector(changed:)];
    b.state = var->get() ? NSControlStateValueOn : NSControlStateValueOff;
    Binding bd;
    bd.kind = Binding::check;
    bd.flag = var;
    bd.def_flag = def;
    [self bind:bd control:b];
    return b;
}

- (NSTextField*)field:(cfg_string*)var def:(const char*)def width:(CGFloat)width secure:(BOOL)secure {
    NSTextField* f = secure ? [[NSSecureTextField alloc] initWithFrame:NSZeroRect]
                            : [[NSTextField alloc] initWithFrame:NSZeroRect];
    f.stringValue = ns(var->get().c_str());
    f.delegate = self;
    f.target = self;
    f.action = @selector(changed:);
    f.usesSingleLineMode = YES;
    [f.widthAnchor constraintEqualToConstant:width].active = YES;
    Binding bd;
    bd.kind = Binding::text;
    bd.str = var;
    bd.def_text = def;
    [self bind:bd control:f];
    return f;
}

- (NSTextField*)numberField:(cfg_int*)var def:(int64_t)def min:(int64_t)min max:(int64_t)max {
    NSTextField* f = [[NSTextField alloc] initWithFrame:NSZeroRect];
    f.stringValue = [NSString stringWithFormat:@"%lld", (long long)var->get()];
    f.delegate = self;
    f.target = self;
    f.action = @selector(changed:);
    f.usesSingleLineMode = YES;
    f.alignment = NSTextAlignmentRight;
    [f.widthAnchor constraintEqualToConstant:64].active = YES;
    Binding bd;
    bd.kind = Binding::number;
    bd.num = var;
    bd.def_num = def;
    bd.min = min;
    bd.max = max;
    [self bind:bd control:f];
    return f;
}

- (NSButton*)radio:(int)index {
    NSButton* b = [NSButton radioButtonWithTitle:@"" target:self action:@selector(changed:)];
    Binding bd;
    bd.kind = Binding::mode;
    bd.mode_index = index;
    [self bind:bd control:b];
    [_radios addObject:b];
    return b;
}

- (void)showMode:(int)mode {
    for (NSUInteger i = 0; i < _radios.count; ++i)
        _radios[i].state = ((int)i == mode) ? NSControlStateValueOn : NSControlStateValueOff;
}

// -- the pages -----------------------------------------------------------------------------------------------

- (void)buildMain {
    [self addHeader:@"Counting"];
    [self add:[self label:@"Count a play after:"]];
    [self add:[self indented:[self row:@[
        [self radio:0], [self numberField:&count_percent def:default_count_percent min:1 max:100],
        [self label:@"% of the track"] ]]]];
    [self add:[self indented:[self row:@[
        [self radio:1], [self numberField:&count_seconds def:default_count_seconds min:1 max:86400],
        [self label:@"seconds"] ]]]];
    [self add:[self indented:[self row:@[ [self radio:2], [self label:@"the track's end"] ]]]];
    [self showMode:(int)count_mode.get()];
    [self addNote:@"Seconds: or the whole track if it's shorter. Streams and tracks of unknown length: 60 seconds."];

    [self add:[self check:@"Ignore tracks outside of library (never count or rate them)" var:&ignore_outside def:false]];
    [self add:[self check:@"Log play counting details to the console" var:&debug def:false]];
    [self add:[self check:@"Log every playback event foobar2000 sends" var:&log_events def:false]];
    [self addNote:@"New track, stop, seek, edited, stream track info."];
    [self add:[self check:@"Count skips" var:&count_skips def:false]];
    [self addNote:@"A track you stop or change after at least a second, before it counts as played, adds a skip. "
                   @"Shown by %upc_skipcount%, %upc_last_skipped% and %upc_last_skipped_ts%. A track that plays to "
                   @"its end is no skip."];
}

- (void)buildRecords {
    [self addHeader:@"Records and fields (take effect after restart)"];
    [self add:[self label:@"Record key (tracks with the same key share one record):"]];
    [self add:[self field:&upc_cfg::key def:default_key width:kTextWidth secure:NO]];
    [self addNote:@"After a change, you're offered to move your data to the new keys at the next start."];
    [self add:[self check:@"Ignore upper/lower case in the key" var:&ignore_case def:true]];
    [self addNote:@"\"Of The\" and \"of the\" share one record."];
    [self add:[self row:@[ [self label:@"Field prefix:"],
                           [self field:&prefix def:default_prefix width:90 secure:NO],
                           [self note:@"e.g. upc_ gives %upc_playcount%, 2003_ gives %2003_playcount%"] ]]];

    [self add:[self check:@"Also provide foo_playcount fields" var:&legacy_names def:false]];
    [self addNote:@"%play_count% %first_played% %last_played% %added% %rating%\n"
                   @"Don't enable this while foo_playcount is installed."];
    [self add:[self check:@"Also provide Enhanced Playback Statistics fields" var:&enhanced_names def:false]];
    [self addNote:@"%played_times% %played_times_js% %first_played_enhanced% %last_played_enhanced% "
                   @"%added_enhanced%\nDon't enable this while Enhanced Playback Statistics is installed."];
    [self add:[self check:@"Also provide Last.fm Playcount Sync fields" var:&lfm_names def:false]];
    [self addNote:@"%lfm_playcount% %lfm_first_played% %lfm_last_played% %lfm_loved%, with _ts and _ago\n"
                   @"Don't enable this while Last.fm Playcount Sync is installed."];

    [self addHeader:@"When tags are edited"];
    [self add:[self check:@"Move the track's plays, dates and rating to its new tags" var:&follow_edits def:true]];
    [self addNote:@"Off: an edit that changes the key makes it a new song, the old record stays as it was."];

    _restartNote = [self note:@"Restart foobar2000 to apply the changes to the key, the prefix and the field names."];
    _restartNote.textColor = NSColor.systemOrangeColor;
    [self add:_restartNote];
    [self updateRestartNote];
}

- (void)buildMaintenance {
    [self addHeader:@"Cleanup (manual: Library > Ultimate Playcount > Clean database)"];
    [self add:[self row:@[
        [self check:@"Automatically remove records of deleted files after" var:&auto_clean def:false],
        [self numberField:&auto_clean_days def:365 min:1 max:100000], [self label:@"days"] ]]];
    [self addNote:@"Never rated or loved ones; skipped when the drive is offline. A backup is made first."];

    [self addHeader:@"Backups (folder ultimate_playcount_backups in the profile)"];
    [self add:[self row:@[
        [self check:@"Back up automatically at startup, every" var:&auto_backup def:true],
        [self numberField:&auto_backup_days def:1 min:1 max:365], [self label:@"days"] ]]];
    [self add:[self row:@[
        [self label:@"Keep at most"], [self numberField:&backup_keep def:10 min:1 max:1000],
        [self label:@"copies of each kind (automatic, before import, before cleanup...)"] ]]];
}

- (void)buildLastfm {
    [self addHeader:@"Last.fm numbers (asked for track by track)"];
    [self add:[self row:@[ [self label:@"User name:"], [self field:&lastfm_user def:"" width:200 secure:NO] ]]];
    [self add:[self row:@[ [self label:@"API key:"], [self field:&lastfm_key def:"" width:300 secure:NO] ]]];
    [self addNote:@"A free key: last.fm/api/account/create. Only public history can be read, no password is needed. "
                   @"Kept in foobar2000's settings."];
    [self add:[self check:@"Ask Last.fm about a track when it starts playing" var:&lastfm_update def:true]];
    [self add:[self check:@"Ask again half a minute after it ends, once the scrobble has arrived" var:&lastfm_on_end def:true]];
    [self add:[self check:@"Ask about all tracks slowly in the background (one every 10 seconds)" var:&lastfm_background def:true]];
    [self add:[self row:@[
        [self label:@"Console summary after every"],
        [self numberField:&lastfm_summary_every def:50 min:1 max:100000], [self label:@"tracks looked up"] ]]];

    [self addHeader:@"Fields"];
    [self add:[self check:@"Show the Last.fm or ListenBrainz play count when it is higher" var:&lastfm_feeds def:false]];
    [self addNote:@"On: the standard play count shows the Last.fm or ListenBrainz count when higher than the local "
                   @"one, and first / last played the earliest / latest of all. Only fields change, never your "
                   @"records. Off: local plays only. lastfm_ fields always show Last.fm."];
}

- (void)buildListenbrainz {
    [self addHeader:@"ListenBrainz listens and loved tracks"];
    [self add:[self row:@[ [self label:@"User name:"], [self field:&listenbrainz_user def:"" width:200 secure:NO] ]]];
    [self add:[self row:@[ [self label:@"User token:"], [self field:&listenbrainz_token def:"" width:300 secure:YES] ]]];
    [self addNote:@"Only needed to send Love / Unlove (listenbrainz.org/settings). Kept in foobar2000's settings. "
                   @"Reading needs the user name only."];
    [self add:[self check:@"Fetch new listens and loved tracks by itself" var:&listenbrainz_auto def:true]];
    [self addNote:@"After each track and every 10 minutes."];
    [self addNote:@"ListenBrainz has no per-track number to ask for, so the whole history is downloaded once and "
                   @"counted per track here. Library > Ultimate Playcount has the manual commands."];
}

- (void)loadView {
    _controls = [NSMutableArray new];
    _radios = [NSMutableArray new];
    _stack = [NSStackView stackViewWithViews:@[]];
    _stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    _stack.alignment = NSLayoutAttributeLeading;
    _stack.spacing = 8;
    _stack.translatesAutoresizingMaskIntoConstraints = NO;

    switch (_page) {
        case page_main: [self buildMain]; break;
        case page_records: [self buildRecords]; break;
        case page_maintenance: [self buildMaintenance]; break;
        case page_lastfm: [self buildLastfm]; break;
        case page_listenbrainz: [self buildListenbrainz]; break;
    }

    NSButton* reset = [NSButton buttonWithTitle:@"Reset page to defaults" target:self action:@selector(resetDefaults:)];
    NSView* last = _stack.arrangedSubviews.lastObject;
    if (last) [_stack setCustomSpacing:18 afterView:last];
    [_stack addArrangedSubview:reset];

    NSView* v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 580, 460)];
    [v addSubview:_stack];
    [NSLayoutConstraint activateConstraints:@[
        [_stack.topAnchor constraintEqualToAnchor:v.topAnchor constant:20],
        [_stack.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:20],
        [_stack.trailingAnchor constraintLessThanOrEqualToAnchor:v.trailingAnchor constant:-20],
    ]];
    self.view = v;
}

// -- changes ---------------------------------------------------------------------------------------------------

// The number a box stands for: empty or not a number = the default, otherwise within the limits.
- (int64_t)valueOf:(const Binding&)b control:(NSControl*)c {
    NSString* s = [c.stringValue stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (s.length == 0) return b.def_num;
    if ([s rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet.invertedSet].location != NSNotFound)
        return b.def_num;
    return std::clamp<int64_t>((int64_t)s.longLongValue, b.min, b.max);
}

- (void)updateRestartNote {
    if (!_restartNote) return;
    const bool differs = upc_cfg::key.get() != g_startup.key || prefix.get() != g_startup.prefix ||
                         legacy_names.get() != g_startup.legacy_names ||
                         enhanced_names.get() != g_startup.enhanced_names || lfm_names.get() != g_startup.lfm_names ||
                         ignore_case.get() != g_startup.ignore_case;
    _restartNote.hidden = !differs;
}

- (void)changed:(id)sender {
    NSControl* c = (NSControl*)sender;
    if (c.tag < 0 || c.tag >= (NSInteger)_binds.size() || _controls[(NSUInteger)c.tag] != c) return;
    const Binding& b = _binds[(size_t)c.tag];
    switch (b.kind) {
        case Binding::check:
            b.flag->set(((NSButton*)c).state == NSControlStateValueOn);
            break;
        case Binding::text: {
            pfc::string8 t = c.stringValue.UTF8String ?: "";
            // A blank key would give every track the same record.
            if (b.str == &upc_cfg::key && t.is_empty()) t = default_key;
            b.str->set(t.c_str());
            break;
        }
        case Binding::number:
            b.num->set([self valueOf:b control:c]);
            break;
        case Binding::mode:
            count_mode.set(b.mode_index);
            [self showMode:b.mode_index];
            break;
    }
    [self updateRestartNote];
}

- (void)controlTextDidChange:(NSNotification*)n {
    [self changed:n.object];
}

// Leaving a box: show the value that was stored (clamped, or the default for an empty one).
- (void)controlTextDidEndEditing:(NSNotification*)n {
    NSControl* c = (NSControl*)n.object;
    if (c.tag < 0 || c.tag >= (NSInteger)_binds.size() || _controls[(NSUInteger)c.tag] != c) return;
    const Binding& b = _binds[(size_t)c.tag];
    if (b.kind == Binding::number) {
        c.stringValue = [NSString stringWithFormat:@"%lld", (long long)b.num->get()];
    } else if (b.kind == Binding::text && b.str == &upc_cfg::key) {
        c.stringValue = ns(b.str->get().c_str());
    }
}

- (void)resetDefaults:(id)sender {
    for (NSUInteger i = 0; i < _controls.count; ++i) {
        const Binding& b = _binds[i];
        NSControl* c = _controls[i];
        switch (b.kind) {
            case Binding::check:
                b.flag->set(b.def_flag);
                ((NSButton*)c).state = b.def_flag ? NSControlStateValueOn : NSControlStateValueOff;
                break;
            case Binding::text:
                b.str->set(b.def_text);
                c.stringValue = ns(b.def_text);
                break;
            case Binding::number:
                b.num->set(b.def_num);
                c.stringValue = [NSString stringWithFormat:@"%lld", (long long)b.def_num];
                break;
            case Binding::mode:
                break;
        }
    }
    if (_radios.count) {
        count_mode.set(default_count_mode);
        [self showMode:default_count_mode];
    }
    [self updateRestartNote];
}

@end

// ---------------------------------------------------------------------------------------------------------------
// Registration. The GUIDs and names are those of the Windows pages, so settings pages line up on both platforms.
// ---------------------------------------------------------------------------------------------------------------

namespace {

constexpr GUID guid_page_main = {0xf3a1c2d4, 0x6b7e, 0x4c58, {0x9a, 0x0b, 0x1e, 0x2f, 0x3a, 0x4b, 0x5c, 0x6d}};

struct PageInfo {
    const char* name;
    GUID guid;
    bool top; // the main page sits under Tools, the others under the main page
};

const PageInfo& page_info(int page) {
    static const PageInfo infos[] = {
        {"Ultimate Playcount", guid_page_main, true},
        {"Records and fields", {0x7ce0ea6a, 0x66bc, 0x4826, {0x97, 0x92, 0x04, 0x6c, 0x80, 0x9b, 0x91, 0xde}}, false},
        {"Cleanup and backups", {0x92374f2c, 0xc22c, 0x4985, {0xb2, 0xca, 0xba, 0x0a, 0x35, 0x0f, 0xdd, 0xcc}}, false},
        {"Last.fm", {0x3d8f1b64, 0xe7a2, 0x4c09, {0x95, 0x1b, 0x6a, 0x72, 0xd0, 0x4e, 0x38, 0xc5}}, false},
        {"ListenBrainz", {0xd5a07c38, 0x1f92, 0x4e6b, {0xa4, 0x17, 0x8b, 0x30, 0xe9, 0x6d, 0x52, 0xc1}}, false},
    };
    return infos[page];
}

template <int Page> class upc_preferences_page : public preferences_page {
public:
    service_ptr instantiate() override { return fb2k::wrapNSObject([[UPCPrefsController alloc] initWithPage:Page]); }
    const char* get_name() override { return page_info(Page).name; }
    GUID get_guid() override { return page_info(Page).guid; }
    GUID get_parent_guid() override { return page_info(Page).top ? preferences_page::guid_tools : guid_page_main; }
};

service_factory_single_t<upc_preferences_page<page_main>> g_page_main;
service_factory_single_t<upc_preferences_page<page_records>> g_page_records;
service_factory_single_t<upc_preferences_page<page_maintenance>> g_page_maintenance;
service_factory_single_t<upc_preferences_page<page_lastfm>> g_page_lastfm;
service_factory_single_t<upc_preferences_page<page_listenbrainz>> g_page_listenbrainz;

} // namespace
