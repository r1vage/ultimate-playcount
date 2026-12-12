// foo_ultimate_playcount for macOS: the Clean database dialog (Library > Ultimate Playcount > Clean database).
// The Windows counterpart is the cleanup_dialog class in src/cleanup.cpp; everything else about the cleanup
// (finding the records, merging, removing, the backup) is shared and lives there.
//
// Objective-C class names carry a unique prefix because Objective-C classes from all loaded components share one
// global namespace.

#import <Cocoa/Cocoa.h>

#include "../src/stdafx.h"
#include "../src/core.h"
#include "../src/time_format.h"

using upc_fb::cleanup_candidate;

static NSString* UPCString(const std::string& s) {
    NSString* r = [NSString stringWithUTF8String:s.c_str()];
    return r ?: @"";
}

@interface UPCCleanupController : NSObject <NSTableViewDataSource, NSTableViewDelegate, NSWindowDelegate>
- (instancetype)initWithItems:(std::vector<cleanup_candidate>*)items summary:(const std::string&)summary;
- (BOOL)runModal;
@end

@implementation UPCCleanupController {
    std::vector<cleanup_candidate>* _items;  // owned by the caller, which outlives the dialog
    NSWindow* _window;
    NSTableView* _table;
}

- (instancetype)initWithItems:(std::vector<cleanup_candidate>*)items summary:(const std::string&)summary {
    if ((self = [super init])) {
        _items = items;
        [self buildWindowWithSummary:UPCString(summary)];
    }
    return self;
}

- (NSButton*)button:(NSString*)title action:(SEL)action {
    NSButton* b = [NSButton buttonWithTitle:title target:self action:action];
    b.translatesAutoresizingMaskIntoConstraints = NO;
    return b;
}

- (NSTextField*)wrapping:(NSString*)s width:(CGFloat)width {
    NSTextField* t = [NSTextField wrappingLabelWithString:s];
    t.preferredMaxLayoutWidth = width;
    t.translatesAutoresizingMaskIntoConstraints = NO;
    return t;
}

- (void)buildWindowWithSummary:(NSString*)summary {
    const CGFloat W = 940, H = 560, pad = 16;
    _window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                    NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered
                                              defer:NO];
    _window.title = @"Clean database - Ultimate Playcount";
    _window.releasedWhenClosed = NO;
    _window.delegate = self;
    _window.minSize = NSMakeSize(640, 360);
    NSView* content = _window.contentView;

    NSTextField* summaryLabel = [self wrapping:summary width:W - 2 * pad];
    NSTextField* note = [self wrapping:@"Ticked = keep as it is. Unticked \"tags changed\" records are merged into the "
                                       @"current track (plays added up); unticked \"no track\" records are removed. "
                                       @"A backup is made first."
                                 width:W - 2 * pad];
    note.textColor = NSColor.secondaryLabelColor;

    // Table: a tick box per record, then what the record is.
    _table = [[NSTableView alloc] initWithFrame:NSZeroRect];
    _table.usesAlternatingRowBackgroundColors = YES;
    _table.allowsMultipleSelection = YES;
    _table.dataSource = self;
    _table.delegate = self;

    NSTableColumn* keepColumn = [[NSTableColumn alloc] initWithIdentifier:@"keep"];
    keepColumn.title = @"Keep";
    keepColumn.width = 44;
    keepColumn.minWidth = 44;
    keepColumn.maxWidth = 44;
    NSButtonCell* tick = [[NSButtonCell alloc] init];
    tick.buttonType = NSButtonTypeSwitch;
    tick.title = @"";
    keepColumn.dataCell = tick;
    keepColumn.editable = YES;
    [_table addTableColumn:keepColumn];

    const struct {
        NSString* identifier;
        NSString* title;
        CGFloat width;
    } columns[] = {{@"what", @"What", 90},    {@"artist", @"Artist", 120}, {@"title", @"Title", 150},
                   {@"album", @"Album", 120}, {@"plays", @"Plays", 45},    {@"rating", @"Rating", 50},
                   {@"last", @"Last played", 125}, {@"file", @"File", 70}, {@"path", @"Path", 300}};
    for (const auto& c : columns) {
        NSTableColumn* col = [[NSTableColumn alloc] initWithIdentifier:c.identifier];
        col.title = c.title;
        col.width = c.width;
        col.editable = NO;
        [(NSTextFieldCell*)col.dataCell setLineBreakMode:NSLineBreakByTruncatingTail];
        [_table addTableColumn:col];
    }

    NSScrollView* scroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    scroll.documentView = _table;
    scroll.hasVerticalScroller = YES;
    scroll.hasHorizontalScroller = YES;
    scroll.borderType = NSBezelBorder;
    scroll.translatesAutoresizingMaskIntoConstraints = NO;

    NSButton* keepRated = [self button:@"Keep all with plays or ratings" action:@selector(keepRated:)];
    NSButton* keepAll = [self button:@"Keep all" action:@selector(keepAll:)];
    NSButton* keepNone = [self button:@"Keep none" action:@selector(keepNone:)];
    NSButton* cancel = [self button:@"Cancel" action:@selector(cancel:)];
    NSButton* apply = [self button:@"Apply" action:@selector(apply:)];
    cancel.keyEquivalent = @"\033";
    apply.keyEquivalent = @"\r";

    for (NSView* v in @[ summaryLabel, note, scroll, keepRated, keepAll, keepNone, cancel, apply ])
        [content addSubview:v];

    [NSLayoutConstraint activateConstraints:@[
        [summaryLabel.topAnchor constraintEqualToAnchor:content.topAnchor constant:pad],
        [summaryLabel.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:pad],
        [summaryLabel.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad],
        [note.topAnchor constraintEqualToAnchor:summaryLabel.bottomAnchor constant:8],
        [note.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:pad],
        [note.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad],
        [scroll.topAnchor constraintEqualToAnchor:note.bottomAnchor constant:10],
        [scroll.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:pad],
        [scroll.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad],
        [scroll.bottomAnchor constraintEqualToAnchor:keepRated.topAnchor constant:-12],
        [keepRated.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:pad],
        [keepRated.bottomAnchor constraintEqualToAnchor:content.bottomAnchor constant:-pad],
        [keepAll.leadingAnchor constraintEqualToAnchor:keepRated.trailingAnchor constant:8],
        [keepAll.centerYAnchor constraintEqualToAnchor:keepRated.centerYAnchor],
        [keepNone.leadingAnchor constraintEqualToAnchor:keepAll.trailingAnchor constant:8],
        [keepNone.centerYAnchor constraintEqualToAnchor:keepRated.centerYAnchor],
        [apply.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad],
        [apply.centerYAnchor constraintEqualToAnchor:keepRated.centerYAnchor],
        [cancel.trailingAnchor constraintEqualToAnchor:apply.leadingAnchor constant:-8],
        [cancel.centerYAnchor constraintEqualToAnchor:keepRated.centerYAnchor],
    ]];
    [_window center];
}

- (BOOL)runModal {
    const NSModalResponse response = [NSApp runModalForWindow:_window];
    [_window orderOut:nil];
    return response == NSModalResponseOK;
}

// -- buttons -----------------------------------------------------------------------------------------------------

- (void)keepRated:(id)sender {
    for (auto& c : *_items) c.keep = upc_fb::has_value(c.rec);
    [_table reloadData];
}

- (void)keepAll:(id)sender {
    for (auto& c : *_items) c.keep = true;
    [_table reloadData];
}

- (void)keepNone:(id)sender {
    for (auto& c : *_items) c.keep = false;
    [_table reloadData];
}

- (void)apply:(id)sender {
    [_window makeFirstResponder:nil];  // settles a tick box being clicked
    [NSApp stopModalWithCode:NSModalResponseOK];
}

- (void)cancel:(id)sender {
    [NSApp stopModalWithCode:NSModalResponseCancel];
}

// The close button counts as Cancel.
- (void)windowWillClose:(NSNotification*)notification {
    if ([NSApp modalWindow] == _window) [NSApp stopModalWithCode:NSModalResponseCancel];
}

// -- table -------------------------------------------------------------------------------------------------------

- (NSInteger)numberOfRowsInTableView:(NSTableView*)tableView {
    return (NSInteger)_items->size();
}

- (id)tableView:(NSTableView*)tableView objectValueForTableColumn:(NSTableColumn*)column row:(NSInteger)row {
    const cleanup_candidate& c = (*_items)[(size_t)row];
    NSString* identifier = column.identifier;
    if ([identifier isEqualToString:@"keep"]) return @(c.keep);
    if ([identifier isEqualToString:@"what"]) return c.target.empty() ? @"No track" : @"Tags changed";
    if ([identifier isEqualToString:@"artist"]) return UPCString(c.rec.artist);
    if ([identifier isEqualToString:@"title"]) return UPCString(c.rec.title);
    if ([identifier isEqualToString:@"album"]) return UPCString(c.rec.album);
    if ([identifier isEqualToString:@"plays"]) return [NSString stringWithFormat:@"%u", (unsigned)c.rec.playcount];
    if ([identifier isEqualToString:@"rating"])
        return c.rec.rating ? [NSString stringWithFormat:@"%u", (unsigned)c.rec.rating] : @"";
    if ([identifier isEqualToString:@"last"])
        return c.rec.last_played ? UPCString(upc::format_date(c.rec.last_played)) : @"";
    if ([identifier isEqualToString:@"file"]) return c.on_disk ? @"On disk" : @"Missing";
    if ([identifier isEqualToString:@"path"]) return UPCString(c.rec.path);
    return @"";
}

- (void)tableView:(NSTableView*)tableView setObjectValue:(id)object forTableColumn:(NSTableColumn*)column
              row:(NSInteger)row {
    if ([column.identifier isEqualToString:@"keep"]) (*_items)[(size_t)row].keep = [object boolValue];
}

@end

namespace upc_fb {

bool show_cleanup_dialog(std::vector<cleanup_candidate>& items, const std::string& summary) {
    @autoreleasepool {
        UPCCleanupController* dialog = [[UPCCleanupController alloc] initWithItems:&items summary:summary];
        return [dialog runModal] == YES;
    }
}

} // namespace upc_fb
