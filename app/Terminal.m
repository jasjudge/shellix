//
//  Terminal.m
//  Shellix
//
//  Created by Theodore Dubois on 10/18/17.
//

#import "Terminal.h"
#import "DelayedUITask.h"
#import "UserPreferences.h"
#include "fs/devices.h"
#include "fs/tty.h"
#include "kernel/task.h"

extern struct tty_driver ios_pty_driver;

typedef struct tty *tty_t;

@interface Terminal () <WKScriptMessageHandler, WKNavigationDelegate> {
    lock_t _dataLock;
    cond_t _dataConsumed;
}

@property BOOL loaded;
@property (nonatomic) tty_t tty;
// lock with dataLock for !linux and @synchronized(self) for linux
@property (nonatomic) NSMutableData *pendingData;
// sending output is an asynchronous thing due to javascript, this is used to ensure it doesn't happen twice at once
@property (nonatomic) BOOL outputInProgress;
// The most recent output, to show it again if the web view's content process is stopped. Only used on the main thread.
@property (nonatomic) NSMutableData *history;
// The terminal modes (like the alternate screen) that were set or reset in output that's no longer in history, as @[mode, @"h" or @"l"],
// in order. Without them, a program that has been running for a long time would come back in the wrong mode.
@property (nonatomic) NSMutableArray<NSArray<NSString *> *> *earlierModes;
@property BOOL reloadingAfterTermination;

@property DelayedUITask *refreshTask;
@property DelayedUITask *scrollToBottomTask;

@property BOOL applicationCursor;
// The program wants to know what was pasted, so that it doesn't run every line of it, for example
@property BOOL bracketedPaste;

@property NSNumber *terminalsKey;
@property NSUUID *uuid;

@end

@interface CustomWebView : WKWebView
@end
@implementation CustomWebView
- (BOOL)becomeFirstResponder {
    if (@available(iOS 13.4, *)) {
        return [super becomeFirstResponder];
    }
    return NO;
}

- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
    if (action == @selector(copy:) || action == @selector(paste:)) {
        return NO;
    }
    return [super canPerformAction:action withSender:sender];
}
@end

@implementation Terminal
@synthesize webView = _webView;

static const int BUF_SIZE = 1<<14;
// How much output to keep for showing it again: when there's more than HISTORY_MAX, the oldest is dropped until
// there's about HISTORY_KEEP left
static const NSUInteger HISTORY_MAX = 1<<18;
static const NSUInteger HISTORY_KEEP = 3<<16;

static NSMapTable<NSNumber *, Terminal *> *terminals;
static NSMapTable<NSUUID *, Terminal *> *terminalsByUUID;

- (instancetype)initWithType:(int)type number:(int)num {
    @synchronized (Terminal.class) {
        self.terminalsKey = @(dev_make(type, num));
        Terminal *terminal = [terminals objectForKey:self.terminalsKey];
        if (terminal)
            return terminal;

        if (self = [super init]) {
            self.pendingData = [[NSMutableData alloc] initWithCapacity:BUF_SIZE];
            self.history = [NSMutableData new];
            self.earlierModes = [NSMutableArray new];
            self.refreshTask = [[DelayedUITask alloc] initWithTarget:self action:@selector(refresh)];
            self.scrollToBottomTask = [[DelayedUITask alloc] initWithTarget:self action:@selector(scrollToBottom)];
            lock_init(&_dataLock);
            cond_init(&_dataConsumed);

            [terminals setObject:self forKey:self.terminalsKey];
            self.uuid = [NSUUID UUID];
            [terminalsByUUID setObject:self forKey:self.uuid];
        }
        return self;
    }
}

- (WKWebView *)webView {
    if (_webView == nil) {
        WKWebViewConfiguration *config = [WKWebViewConfiguration new];
        [config.userContentController addScriptMessageHandler:self name:@"load"];
        [config.userContentController addScriptMessageHandler:self name:@"log"];
        [config.userContentController addScriptMessageHandler:self name:@"sendInput"];
        [config.userContentController addScriptMessageHandler:self name:@"resize"];
        [config.userContentController addScriptMessageHandler:self name:@"propUpdate"];
        // Make the web view really wide so that if a program tries to write to the terminal before it's displayed, the text probably won't wrap too badly.
        // Don't make it really tall as well, or WebKit sometimes renders the text at low resolution and leaves it blurry after the view is resized.
        CGRect webviewSize = CGRectMake(0, 0, 10000, 1000);
        _webView = [[CustomWebView alloc] initWithFrame:webviewSize configuration:config];
        if (@available(macOS 13.3, iOS 16.4, tvOS 16.4, *))
            _webView.inspectable = YES;
        _webView.scrollView.scrollEnabled = NO;
        _webView.navigationDelegate = self;
        NSURL *xtermHtmlFile = [NSBundle.mainBundle URLForResource:@"term" withExtension:@"html"];
        [_webView loadFileURL:xtermHtmlFile allowingReadAccessToURL:xtermHtmlFile];
    }
    return _webView;
}

+ (Terminal *)createPseudoTerminal:(struct tty **)tty {
    *tty = pty_open_fake(&ios_pty_driver);
    if (IS_ERR(*tty))
        return nil;
    return (__bridge Terminal *) (*tty)->data;
}

- (void)setTty:(tty_t)tty {
    @synchronized (self) {
        _tty = tty;
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        [self syncWindowSize];
    });
}

- (void)userContentController:(WKUserContentController *)userContentController didReceiveScriptMessage:(WKScriptMessage *)message {
    if ([message.name isEqualToString:@"load"]) {
        if (self.reloadingAfterTermination) {
            // Show the most recent output again, before anything new
            self.reloadingAfterTermination = NO;
            NSString *js = [NSString stringWithFormat:@"exports.replay(\"%@\")", [Terminal javaScriptString:[self outputToReplay]]];
            [self.webView evaluateJavaScript:js completionHandler:^(id result, NSError *error) {
                if (error != nil)
                    NSLog(@"error showing earlier output again: %@", error);
                [self finishLoading];
            }];
            return;
        }
        [self finishLoading];
    } else if ([message.name isEqualToString:@"log"]) {
        NSLog(@"%@", message.body);
    } else if ([message.name isEqualToString:@"sendInput"]) {
        NSData *data = [message.body dataUsingEncoding:NSUTF8StringEncoding];
        [self sendInput:data];
    } else if ([message.name isEqualToString:@"resize"]) {
        [self syncWindowSize];
    } else if ([message.name isEqualToString:@"propUpdate"]) {
        [self setValue:message.body[1] forKey:message.body[0]];
    }
}

// iOS can stop the web view's content process, for example to free memory while the app is in the background. The
// page is gone then, and the web view stays empty. Load it again, and show the most recent output again, so that the
// screen looks like before. The programs themselves never noticed.
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    NSLog(@"terminal content process stopped, reloading");
    self.loaded = NO;
    self.reloadingAfterTermination = YES;
    lock(&_dataLock);
    _outputInProgress = NO;
    unlock(&_dataLock);
    NSURL *xtermHtmlFile = [NSBundle.mainBundle URLForResource:@"term" withExtension:@"html"];
    [webView loadFileURL:xtermHtmlFile allowingReadAccessToURL:xtermHtmlFile];
}

- (void)addToHistory:(NSData *)data {
    [self.history appendData:data];
    if (self.history.length <= HISTORY_MAX)
        return;
    // Start after a line break, so that it doesn't start in the middle of an escape sequence
    NSUInteger start = self.history.length - HISTORY_KEEP;
    const char *bytes = self.history.bytes;
    while (start < self.history.length && bytes[start - 1] != '\n')
        start++;
    [self rememberModesIn:[self.history subdataWithRange:NSMakeRange(0, start)]];
    [self.history replaceBytesInRange:NSMakeRange(0, start) withBytes:NULL length:0];
}

// Looks for ESC [ ? mode ; mode ... h (set) or l (reset)
- (void)rememberModesIn:(NSData *)data {
    static NSRegularExpression *regex;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        regex = [NSRegularExpression regularExpressionWithPattern:@"\\x1b\\[\\?([0-9;]+)([hl])" options:0 error:nil];
    });
    NSString *string = [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
    [regex enumerateMatchesInString:string options:0 range:NSMakeRange(0, string.length) usingBlock:^(NSTextCheckingResult *match, NSMatchingFlags flags, BOOL *stop) {
        NSString *action = [string substringWithRange:[match rangeAtIndex:2]];
        for (NSString *mode in [[string substringWithRange:[match rangeAtIndex:1]] componentsSeparatedByString:@";"]) {
            NSIndexSet *old = [self.earlierModes indexesOfObjectsPassingTest:^BOOL(NSArray<NSString *> *entry, NSUInteger i, BOOL *stop) {
                return [entry[0] isEqualToString:mode];
            }];
            [self.earlierModes removeObjectsAtIndexes:old];
            [self.earlierModes addObject:@[mode, action]];
        }
    }];
}

- (NSData *)outputToReplay {
    NSMutableData *data = [NSMutableData new];
    for (NSArray<NSString *> *entry in self.earlierModes)
        [data appendData:[[NSString stringWithFormat:@"\x1b[?%@%@", entry[0], entry[1]] dataUsingEncoding:NSASCIIStringEncoding]];
    [data appendData:self.history];
    return data;
}

- (void)finishLoading {
    self.loaded = YES;
    [self.refreshTask schedule];
    // make sure this setting works if it's set before loading
    self.enableVoiceOverAnnounce = self.enableVoiceOverAnnounce;
}

// Bytes as the inside of a JavaScript string. Only the first 256 code points need escaping, because of the latin-1
// encoding.
+ (NSString *)javaScriptString:(NSData *)data {
    NSString *dataString = [[NSString alloc] initWithBytes:data.bytes length:data.length encoding:NSISOLatin1StringEncoding];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\\" withString:@"\\\\"];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\r" withString:@"\\r"];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\n" withString:@"\\n"];
    dataString = [dataString stringByReplacingOccurrencesOfString:@"\"" withString:@"\\\""];
    return dataString;
}

- (void)syncWindowSize {
    [self.webView evaluateJavaScript:@"exports.getSize()" completionHandler:^(NSArray<NSNumber *> *dimensions, NSError *error) {
        int cols = dimensions[0].intValue;
        int rows = dimensions[1].intValue;
        if (self.tty == NULL)
            return;
        lock(&self.tty->lock);
        tty_set_winsize(self.tty, (struct winsize_) {.col = cols, .row = rows});
        unlock(&self.tty->lock);
    }];
}

- (void)setEnableVoiceOverAnnounce:(BOOL)enableVoiceOverAnnounce {
    _enableVoiceOverAnnounce = enableVoiceOverAnnounce;
    [self.webView evaluateJavaScript:[NSString stringWithFormat:@"term.setAccessibilityEnabled(%@)",
                                      enableVoiceOverAnnounce ? @"true" : @"false"]
                   completionHandler:nil];
}

- (int)sendOutput:(const void *)buf length:(int)len {
    lock(&_dataLock);
    if (!NSThread.isMainThread) {
        // The main thread is the only one that can unblock this, so sleeping here would be a deadlock.
        // The only reason for this to be called on the main thread is if input is echoed.
        while (_pendingData.length > BUF_SIZE)
            wait_for_ignore_signals(&_dataConsumed, &_dataLock, NULL);
    }
    [_pendingData appendData:[NSData dataWithBytes:buf length:len]];
    [self.refreshTask schedule];
    unlock(&_dataLock);
    return len;
}


- (void)sendInput:(NSData *)input {
    if (self.tty == NULL)
        return;
    tty_input(self.tty, input.bytes, input.length, 0);
    [self.webView evaluateJavaScript:@"exports.setUserGesture()" completionHandler:nil];
    [self.scrollToBottomTask schedule];
}

- (uid_t_)foregroundUser {
    uid_t_ user = 0;
    struct tty *tty = self.tty;
    if (tty == NULL)
        return user;
    lock(&tty->lock);
    pid_t_ group = tty->fg_group;
    unlock(&tty->lock);
    lock(&pids_lock);
    struct pid *pid = pid_get(group);
    struct tgroup *tgroup;
    if (pid != NULL) {
        list_for_each_entry(&pid->pgroup, tgroup, pgroup) {
            user = tgroup->leader->euid;
            break;
        }
    }
    unlock(&pids_lock);
    return user;
}

- (void)paste:(NSString *)text {
    text = [text stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\r"];
    text = [text stringByReplacingOccurrencesOfString:@"\n" withString:@"\r"];
    if (self.bracketedPaste) {
        // The text must not be able to end the paste by itself
        text = [text stringByReplacingOccurrencesOfString:@"\x1b" withString:@""];
        text = [NSString stringWithFormat:@"\x1b[200~%@\x1b[201~", text];
    }
    [self sendInput:[text dataUsingEncoding:NSUTF8StringEncoding]];
}

- (void)scrollToBottom {
    [self.webView evaluateJavaScript:@"exports.scrollToBottom()" completionHandler:nil];
}

- (NSString *)arrow:(char)direction {
    return [NSString stringWithFormat:@"\x1b%c%c", self.applicationCursor ? 'O' : '[', direction];
}

- (void)refresh {
    if (!self.loaded)
        return;

    lock(&_dataLock);
    if (_outputInProgress) {
        [self.refreshTask schedule];
        unlock(&_dataLock);
        return;
    }
    NSData *data = _pendingData;
    _pendingData = [[NSMutableData alloc] initWithCapacity:BUF_SIZE];
    _outputInProgress = YES;
    notify(&self->_dataConsumed);
    unlock(&_dataLock);

    [self addToHistory:data];
    NSString *jsToEvaluate = [NSString stringWithFormat:@"exports.write(\"%@\")", [Terminal javaScriptString:data]];
    [self.webView evaluateJavaScript:jsToEvaluate completionHandler:^(id result, NSError *error) {
        lock(&self->_dataLock);
        self->_outputInProgress = NO;
        unlock(&self->_dataLock);
        if (error != nil) {
            NSLog(@"error sending bytes to the terminal: %@", error);
            return;
        }
    }];
}

+ (void)convertCommand:(NSArray<NSString *> *)command toArgs:(char *)argv limitSize:(size_t)maxSize {
    char *p = argv;
    for (NSString *cmd in command) {
        const char *c = cmd.UTF8String;
        // Save space for the final NUL byte in argv
        while (p < argv + maxSize - 1 && (*p++ = *c++));
        // If we reach the end of the buffer, the last string still needs to be
        // NUL terminated
        *p = '\0';
    }
    // Add the final NUL byte to argv
    *++p = '\0';
}

+ (Terminal *)terminalWithType:(int)type number:(int)number {
    return [[Terminal alloc] initWithType:type number:number];
}

+ (Terminal *)terminalWithUUID:(NSUUID *)uuid {
    @synchronized (Terminal.class) {
        return [terminalsByUUID objectForKey:uuid];
    }
}

- (void)destroy {
    tty_t tty = self.tty;
    if (tty != NULL) {
        if (tty != NULL) {
            lock(&tty->lock);
            tty_hangup(tty);
            unlock(&tty->lock);
        }
    }
    @synchronized (Terminal.class) {
        [terminals removeObjectForKey:self.terminalsKey];
    }
}

+ (void)initialize {
    if (self == Terminal.class) {
        terminals = [NSMapTable strongToWeakObjectsMapTable];
        terminalsByUUID = [NSMapTable strongToWeakObjectsMapTable];
    }
}

@end


static int ios_tty_init(struct tty *tty) {
    // This is called with ttys_lock but that results in deadlock since the main thread can also acquire ttys_lock. So release it.
    unlock(&ttys_lock);
    void (^init_block)(void) = ^{
        Terminal *terminal = [Terminal terminalWithType:tty->type number:tty->num];
        tty->data = (void *) CFBridgingRetain(terminal);
        terminal.tty = tty;
    };
    if ([NSThread isMainThread])
        init_block();
    else
        dispatch_sync(dispatch_get_main_queue(), init_block);

    lock(&ttys_lock);
    return 0;
}

static int ios_tty_write(struct tty *tty, const void *buf, size_t len, bool blocking) {
    Terminal *terminal = (__bridge Terminal *) tty->data;
    return [terminal sendOutput:buf length:(int) len];
}

static void ios_tty_cleanup(struct tty *tty) {
    Terminal *terminal = CFBridgingRelease(tty->data);
    tty->data = NULL;
    terminal.tty = NULL;
}

struct tty_driver_ops ios_tty_ops = {
    .init = ios_tty_init,
    .write = ios_tty_write,
    .cleanup = ios_tty_cleanup,
};
DEFINE_TTY_DRIVER(ios_console_driver, &ios_tty_ops, TTY_CONSOLE_MAJOR, 64);
struct tty_driver ios_pty_driver = {.ops = &ios_tty_ops};
