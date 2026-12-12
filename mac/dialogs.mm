// foo_ultimate_playcount for macOS: the two blocking dialogs the shared code asks for (declared in src/core.h).
//
// foobar2000 for Mac doesn't implement popup_message_v3::show_query_modal() or threaded_process::run_modal()
// (they throw pfc::exception_not_implemented), so they are done here with plain Cocoa.
//
// Objective-C class names carry a unique prefix because Objective-C classes from all loaded components share one
// global namespace.

#import <Cocoa/Cocoa.h>

#include "../src/stdafx.h"
#include "../src/core.h"

namespace {

NSString* ns(const char* s) {
    NSString* r = s ? [NSString stringWithUTF8String:s] : nil;
    return r ?: @"";
}

// Shows the item a task reports. The worker thread only stores the text; the window reads it.
class panel_status : public threaded_process_status {
public:
    void set_item(const char* item, t_size len = SIZE_MAX) override {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_item = len == SIZE_MAX ? std::string(item ? item : "") : std::string(item ? item : "", len);
    }
    void set_item_path(const char* item, t_size len = SIZE_MAX) override { set_item(item, len); }
    std::string item() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_item;
    }

private:
    std::mutex m_mutex;
    std::string m_item;
};

} // namespace

@interface UPCTaskCancel : NSObject
@property(nonatomic, copy) void (^handler)(void);
- (void)cancel:(id)sender;
@end

@implementation UPCTaskCancel
- (void)cancel:(id)sender {
    if (self.handler) self.handler();
}
@end

namespace upc_fb {

bool confirm_native(const char* message, const char* title) {
    __block bool yes = false;
    void (^ask)(void) = ^{
        @autoreleasepool {
            NSAlert* alert = [[NSAlert alloc] init];
            alert.messageText = ns(title);
            alert.informativeText = ns(message);
            alert.alertStyle = NSAlertStyleInformational;
            [alert addButtonWithTitle:@"Yes"];
            [alert addButtonWithTitle:@"No"];
            yes = [alert runModal] == NSAlertFirstButtonReturn;
        }
    };
    if ([NSThread isMainThread]) ask();
    else dispatch_sync(dispatch_get_main_queue(), ask);
    return yes;
}

// Runs the task on a worker thread and keeps a small window with an abort button open until it ends.
bool run_task_modal(service_ptr_t<threaded_process_callback> task, unsigned flags, const char* title) {
    @autoreleasepool {
        task->on_init(core_api::get_main_window());

        abort_callback_impl abort;
        panel_status status;
        std::atomic<bool> done{false};
        std::atomic<bool> aborted{false};
        std::exception_ptr error;

        std::thread worker([&] {
            try {
                task->run(status, abort);
            } catch (const exception_aborted&) {
                aborted = true;
            } catch (...) {
                error = std::current_exception();
            }
            done = true;
        });

        const bool silent = (flags & threaded_process::flag_silent) != 0;
        if (!silent) {
            const CGFloat W = 420, H = 130, pad = 20;
            NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, W, H)
                                                           styleMask:NSWindowStyleMaskTitled
                                                             backing:NSBackingStoreBuffered
                                                               defer:NO];
            window.title = ns(title);
            window.releasedWhenClosed = NO;
            NSView* content = window.contentView;

            NSTextField* item = [NSTextField labelWithString:@""];
            item.lineBreakMode = NSLineBreakByTruncatingMiddle;
            item.translatesAutoresizingMaskIntoConstraints = NO;
            NSProgressIndicator* bar = [[NSProgressIndicator alloc] initWithFrame:NSZeroRect];
            bar.style = NSProgressIndicatorStyleBar;
            bar.indeterminate = YES;
            bar.translatesAutoresizingMaskIntoConstraints = NO;
            [bar startAnimation:nil];
            [content addSubview:item];
            [content addSubview:bar];

            UPCTaskCancel* cancel = [[UPCTaskCancel alloc] init];
            NSButton* button = nil;
            if (flags & threaded_process::flag_show_abort) {
                button = [NSButton buttonWithTitle:@"Abort" target:cancel action:@selector(cancel:)];
                button.translatesAutoresizingMaskIntoConstraints = NO;
                button.keyEquivalent = @"\033";
                __weak NSButton* weakButton = button;
                abort_callback_impl* abort_ptr = &abort; // a block would copy the object itself
                cancel.handler = ^{
                    abort_ptr->set();
                    weakButton.enabled = NO;
                };
                [content addSubview:button];
            }

            NSMutableArray<NSLayoutConstraint*>* constraints = [NSMutableArray arrayWithArray:@[
                [item.topAnchor constraintEqualToAnchor:content.topAnchor constant:pad],
                [item.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:pad],
                [item.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad],
                [bar.topAnchor constraintEqualToAnchor:item.bottomAnchor constant:12],
                [bar.leadingAnchor constraintEqualToAnchor:content.leadingAnchor constant:pad],
                [bar.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad],
            ]];
            if (button) {
                [constraints addObject:[button.topAnchor constraintEqualToAnchor:bar.bottomAnchor constant:14]];
                [constraints addObject:[button.trailingAnchor constraintEqualToAnchor:content.trailingAnchor constant:-pad]];
            }
            [NSLayoutConstraint activateConstraints:constraints];

            [window center];
            NSModalSession session = [NSApp beginModalSessionForWindow:window];
            std::string shown;
            while (!done) {
                if ([NSApp runModalSession:session] != NSModalResponseContinue) break;
                const std::string now = status.item();
                if (now != shown) {
                    shown = now;
                    item.stringValue = ns(shown.c_str());
                }
                [[NSRunLoop currentRunLoop] runMode:NSDefaultRunLoopMode
                                         beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.03]];
            }
            abort.set(); // only matters if the session ended some other way than the task finishing
            [NSApp endModalSession:session];
            [window orderOut:nil];
        }

        worker.join();
        task->on_done(core_api::get_main_window(), aborted);
        if (error) std::rethrow_exception(error);
        return !aborted;
    }
}

} // namespace upc_fb
