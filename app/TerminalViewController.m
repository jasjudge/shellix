//
//  ViewController.m
//  Shellix
//
//  Created by Theodore Dubois on 10/17/17.
//

#import "TerminalViewController.h"
#import "AppDelegate.h"
#import "TerminalView.h"
#import "BarButton.h"
#import "ArrowBarButton.h"
#import "UserPreferences.h"
#import "AboutViewController.h"
#import "CurrentRoot.h"
#import "NSObject+SaneKVO.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "kernel/calls.h"
#include "fs/devices.h"

@interface BarView : UIInputView
@property (weak) IBOutlet TerminalViewController *terminalViewController;
@property (nonatomic) IBInspectable BOOL allowsSelfSizing;
// How far below this view to show its contents
@property (nonatomic) CGFloat contentOffset;
// Whether the contents have been moved into the fold of iPhone Duo
@property (nonatomic, readonly) BOOL isTouchBar;
@end

// Invisible view that fills the window, used to find the radius of the window's corners
@interface CornerProbeView : UIView
@property (nonatomic, copy) void (^onLayout)(void);
@end

@interface TerminalViewController () <UIGestureRecognizerDelegate>

@property UITapGestureRecognizer *tapRecognizer;
@property (weak, nonatomic) IBOutlet TerminalView *termView;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *bottomConstraint;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *topConstraint;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *leadingConstraint;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *trailingConstraint;
@property (nonatomic) CornerProbeView *cornerProbe;

@property (weak, nonatomic) IBOutlet UIButton *tabKey;
@property (weak, nonatomic) IBOutlet UIButton *controlKey;
@property (weak, nonatomic) IBOutlet UIButton *shiftKey;
@property (weak, nonatomic) IBOutlet UIButton *escapeKey;
@property (strong, nonatomic) IBOutletCollection(id) NSArray *barButtons;
@property (strong, nonatomic) IBOutletCollection(id) NSArray *barControls;

@property (weak, nonatomic) IBOutlet BarView *barView;
@property (weak, nonatomic) IBOutlet UIStackView *bar;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barTop;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barBottom;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barLeading;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barTrailing;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barButtonWidth;
@property (weak, nonatomic) IBOutlet NSLayoutConstraint *barHeight;
@property (weak, nonatomic) IBOutlet UIView *settingsBadge;

@property (weak, nonatomic) IBOutlet UIButton *infoButton;
@property (weak, nonatomic) IBOutlet UIButton *pasteButton;
@property (weak, nonatomic) IBOutlet UIButton *hideKeyboardButton;

@property int sessionPid;
@property (nonatomic) Terminal *sessionTerminal;

@property BOOL ignoreKeyboardMotion;
@property (nonatomic) BOOL hasExternalKeyboard;
// How much of the bottom of the view is covered by the keyboard and bar
@property (nonatomic) CGFloat keyboardPadding;

@end

@implementation TerminalViewController

- (void)viewDidLoad {
    [super viewDidLoad];

    int bootError = [AppDelegate bootError];
    if (bootError < 0) {
        NSString *message = [NSString stringWithFormat:@"could not boot"];
        NSString *subtitle = [NSString stringWithFormat:@"error code %d", bootError];
        if (bootError == _EINVAL)
            subtitle = [subtitle stringByAppendingString:@"\n(try reinstalling the app, see release notes for details)"];
        [self showMessage:message subtitle:subtitle];
        NSLog(@"boot failed with code %d", bootError);
    }

    self.terminal = self.terminal;
    [self.termView becomeFirstResponder];

    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    [center addObserver:self
               selector:@selector(keyboardDidSomething:)
                   name:UIKeyboardWillChangeFrameNotification
                 object:nil];
    [center addObserver:self
               selector:@selector(keyboardDidSomething:)
                   name:UIKeyboardDidChangeFrameNotification
                 object:nil];
#ifdef __IPHONE_26_0
    if (@available(iOS 26, *)) {
        __weak typeof(self) weakSelf = self;
        self.cornerProbe = [[CornerProbeView alloc] initWithFrame:self.view.bounds];
        self.cornerProbe.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
        self.cornerProbe.userInteractionEnabled = NO;
        self.cornerProbe.cornerConfiguration = [UICornerConfiguration configurationWithRadius:[UICornerRadius containerConcentricRadius]];
        self.cornerProbe.onLayout = ^{
            [weakSelf updateTopPadding];
        };
        [self.view insertSubview:self.cornerProbe atIndex:0];
    }
#endif
#ifdef __IPHONE_27_1
    if (@available(iOS 27.1, *)) {
        __weak typeof(self) weakSelf = self;
        [self.view addInteraction:[[UIHingeInteraction alloc] initWithUpdateHandler:^(UIHingeInteraction *interaction, UIHingeInteractionUpdate *update) {
            [weakSelf updateBarForFold];
            [weakSelf scheduleKeyboardPaddingCorrection];
        }]];
    }
#endif
    [center addObserver:self
               selector:@selector(_updateBadge)
                   name:FsUpdatedNotification
                 object:nil];


    [self _updateStyleFromPreferences:NO];
    
    if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad) {
        [self.bar removeArrangedSubview:self.hideKeyboardButton];
        [self.hideKeyboardButton removeFromSuperview];
    }
    [self updateBarHeight];
    
    // SF Symbols is cool
    if (@available(iOS 13, *)) {
        [self.infoButton setImage:[UIImage systemImageNamed:@"gear"] forState:UIControlStateNormal];
        [self.pasteButton setImage:[UIImage systemImageNamed:@"doc.on.clipboard"] forState:UIControlStateNormal];
        [self.hideKeyboardButton setImage:[UIImage systemImageNamed:@"keyboard.chevron.compact.down"] forState:UIControlStateNormal];
        
        [self.tabKey setTitle:nil forState:UIControlStateNormal];
        [self.tabKey setImage:[UIImage systemImageNamed:@"arrow.right.to.line.alt"] forState:UIControlStateNormal];
        [self.controlKey setTitle:nil forState:UIControlStateNormal];
        [self.controlKey setImage:[UIImage systemImageNamed:@"control"] forState:UIControlStateNormal];
        [self.shiftKey setTitle:nil forState:UIControlStateNormal];
        [self.shiftKey setImage:[UIImage systemImageNamed:@"shift"] forState:UIControlStateNormal];
        [self.shiftKey setImage:[UIImage systemImageNamed:@"shift.fill"] forState:UIControlStateSelected];
        [self.escapeKey setTitle:nil forState:UIControlStateNormal];
        [self.escapeKey setImage:[UIImage systemImageNamed:@"escape"] forState:UIControlStateNormal];
    }
    
    [UserPreferences.shared observe:@[@"hideStatusBar"] options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self setNeedsStatusBarAppearanceUpdate];
        });
    }];
    [UserPreferences.shared observe:@[@"fullHeightInLaptopMode"] options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self updateTopPadding];
        });
    }];
    [UserPreferences.shared observe:@[@"useFullScreen"] options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self updateSidePadding];
            [self updateTopPadding];
        });
    }];
    [UserPreferences.shared observe:@[@"colorScheme", @"theme", @"hideExtraKeysWithExternalKeyboard"]
                            options:0 owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            [self _updateStyleFromPreferences:YES];
            [self setNeedsStatusBarAppearanceUpdate];
        });
    }];
    [self _updateBadge];
}

- (void)awakeFromNib {
    [super awakeFromNib];
    [NSNotificationCenter.defaultCenter addObserver:self
                                           selector:@selector(processExited:)
                                               name:ProcessExitedNotification
                                             object:nil];
}

- (void)startNewSession {
    // Starting the shell reads the filesystem (the terminal file, the shell
    // program), which can wait a long time while other programs write a lot,
    // like `git add` of thousands of files. On the main thread that froze the
    // window, and iOS ended Shellix when a new window took over 10 seconds to
    // appear. So it's done on another thread, and the window shows the
    // terminal as soon as it's there.
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("com.jasjudge.shellix.session-start", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    });
    self.sessionTerminal = nil;
    dispatch_async(queue, ^{
        Terminal *terminal = nil;
        int err = [self startSessionGettingTerminal:&terminal];
        dispatch_async(dispatch_get_main_queue(), ^{
            if (terminal != nil)
                self.sessionTerminal = terminal;
            if (err < 0) {
                [self showMessage:@"could not start session"
                         subtitle:[NSString stringWithFormat:@"error code %d", err]];
            }
        });
    });
}

- (void)reconnectSessionFromTerminalUUID:(NSUUID *)uuid {
    self.sessionTerminal = [Terminal terminalWithUUID:uuid];
    if (self.sessionTerminal == nil)
        [self startNewSession];
}

- (NSUUID *)sessionTerminalUUID {
    return self.terminal.uuid;
}

// Runs on the session-start queue. The process it makes is this thread's
// current only until task_start gives it a thread of its own.
- (int)startSessionGettingTerminal:(Terminal **)terminal_out {
    NSArray<NSString *> *command = UserPreferences.shared.launchCommand;
    int err = become_new_init_child();
    if (err < 0)
        return err;
    err = [self startSessionAsCurrent:command terminal:terminal_out];
    if (err == 0) {
        // before it runs, so its end can't come before this is known
        self.sessionPid = current->pid;
        task_start(current);
    }
    current = NULL;
    return err;
}

- (int)startSessionAsCurrent:(NSArray<NSString *> *)command terminal:(Terminal **)terminal_out {
    struct tty *tty;
    Terminal *terminal = [Terminal createPseudoTerminal:&tty];
    if (terminal == nil) {
        NSAssert(IS_ERR(tty), @"tty should be error");
        return (int) PTR_ERR(tty);
    }
    *terminal_out = terminal;
    NSString *stdioFile = [NSString stringWithFormat:@"/dev/pts/%d", tty->num];
    int err = create_stdio(stdioFile.fileSystemRepresentation, TTY_PSEUDO_SLAVE_MAJOR, tty->num);
    tty_release(tty);
    if (err < 0)
        return err;

    char argv[4096];
    [Terminal convertCommand:command toArgs:argv limitSize:sizeof(argv)];
    const char *envp = "TERM=xterm-256color\0";
    return do_execve(command[0].UTF8String, command.count, argv, envp);
}

- (void)processExited:(NSNotification *)notif {
    int pid = [notif.userInfo[@"pid"] intValue];
    if (pid != self.sessionPid)
        return;

    [self.sessionTerminal destroy];
    // On iOS 13, there are multiple windows, so just close this one.
    if (@available(iOS 13, *)) {
        // On iPhone, destroying scenes will fail, but the error doesn't actually go to the error handler, which is really stupid. Apple doesn't fix bugs, so I'm forced to just add a check here.
        // This includes iPhone Duo, even though it supports multiple windows.
        if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad && self.sceneSession != nil) {
            [UIApplication.sharedApplication requestSceneSessionDestruction:self.sceneSession options:nil errorHandler:^(NSError *error) {
                NSLog(@"scene destruction error %@", error);
                self.sceneSession = nil;
                [self processExited:notif];
            }];
            return;
        }
    }
    [self startNewSession];
}


- (void)showMessage:(NSString *)message subtitle:(NSString *)subtitle {
    dispatch_async(dispatch_get_main_queue(), ^{
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:message message:subtitle preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"k"
                                                  style:UIAlertActionStyleDefault
                                                handler:nil]];
        [self presentViewController:alert animated:YES completion:nil];
    });
}

- (void)observeValueForKeyPath:(NSString *)keyPath ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    if (object == [UserPreferences shared]) {
        [self _updateStyleFromPreferences:YES];
    } else {
        [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
    }
}

- (void)_updateStyleFromPreferences:(BOOL)animated {
    NSAssert(NSThread.isMainThread, @"This method needs to be called on the main thread");
    NSTimeInterval duration = animated ? 0.1 : 0;
    [UIView animateWithDuration:duration animations:^{
        self.view.backgroundColor = [[UIColor alloc] shellix_initWithHexString:UserPreferences.shared.palette.backgroundColor];
        UIKeyboardAppearance keyAppearance = UserPreferences.shared.keyboardAppearance;
        self.termView.keyboardAppearance = keyAppearance;
        for (BarButton *button in self.barButtons) {
            button.keyAppearance = keyAppearance;
        }
        UIColor *tintColor = keyAppearance == UIKeyboardAppearanceLight ? UIColor.blackColor : UIColor.whiteColor;
        for (UIControl *control in self.barControls) {
            control.tintColor = tintColor;
        }
        // In the fold, make the plain buttons look like the rest of the keys (see BarButton)
        BOOL touchBar = self.barView.isTouchBar;
        UIColor *keyColor = keyAppearance == UIKeyboardAppearanceLight ? UIColor.whiteColor : [UIColor colorWithWhite:1 alpha:77/255.];
        for (UIButton *button in @[self.infoButton, self.pasteButton, self.hideKeyboardButton ?: self.infoButton]) {
            button.backgroundColor = touchBar ? keyColor : UIColor.clearColor;
            button.layer.cornerRadius = touchBar ? 5 : 0;
            button.layer.shadowOffset = CGSizeMake(0, 1);
            button.layer.shadowRadius = 0;
            button.layer.shadowOpacity = touchBar ? 0.4 : 0;
        }
    }];
    UIView *oldBarView = self.termView.inputAccessoryView;
    if (UserPreferences.shared.hideExtraKeysWithExternalKeyboard && self.hasExternalKeyboard) {
        self.termView.inputAccessoryView = nil;
    } else {
        self.termView.inputAccessoryView = self.barView;
    }
    if (self.termView.inputAccessoryView != oldBarView && self.termView.isFirstResponder) {
        dispatch_async(dispatch_get_main_queue(), ^{
            self.ignoreKeyboardMotion = YES; // avoid infinite recursion
            [self.termView reloadInputViews];
            self.ignoreKeyboardMotion = NO;
        });
    }
}
- (void)_updateStyleAnimated {
    [self _updateStyleFromPreferences:YES];
}

- (void)_updateBadge {
    self.settingsBadge.hidden = !FsNeedsRepositoryUpdate();
}

- (UIStatusBarStyle)preferredStatusBarStyle {
    return UserPreferences.shared.statusBarStyle;
}

- (BOOL)prefersStatusBarHidden {
    return UserPreferences.shared.hideStatusBar;
}

- (void)setKeyboardPadding:(CGFloat)keyboardPadding {
    _keyboardPadding = keyboardPadding;
    [self updateBottomPadding];
}

- (void)viewSafeAreaInsetsDidChange {
    [super viewSafeAreaInsetsDidChange];
    [self updateSidePadding];
    [self updateTopPadding];
    [self updateBottomPadding];
}

// What's left of the safe area on the sides
- (UIEdgeInsets)sideInsets {
    if (UserPreferences.shared.useFullScreen)
        return UIEdgeInsetsZero;
    return self.view.safeAreaInsets;
}

// On iPhone Duo, the safe area can leave out a whole column of the screen for the status bar in the corner
- (void)updateSidePadding {
    UIEdgeInsets safeArea = self.view.safeAreaInsets;
    UIEdgeInsets insets = self.sideInsets;
    BOOL rightToLeft = self.view.effectiveUserInterfaceLayoutDirection == UIUserInterfaceLayoutDirectionRightToLeft;
    CGFloat left = safeArea.left - insets.left, right = safeArea.right - insets.right;
    self.leadingConstraint.constant = -(rightToLeft ? right : left);
    self.trailingConstraint.constant = rightToLeft ? left : right;
}

// The safe area doesn't necessarily include the rounded corners at the top of the screen, e.g. on the inner display of iPhone Duo in landscape. Move down just enough that the corners don't cut off the first line.
// When iPhone Duo is folded like a laptop, there isn't much height to spare, and the top safe area is only there for the status bar and camera in one corner. Go past it, up to where the rounded corners start to matter. The end of a long line at the top can be covered, but it's worth it for the extra lines.
- (void)updateTopPadding {
    CGFloat padding = 0;
#ifdef __IPHONE_26_0
    if (@available(iOS 26, *)) {
        static const CGFloat textPadding = 4; // screen-padding-size in term.js
        UIEdgeInsets safeArea = self.view.safeAreaInsets;
        if (UserPreferences.shared.fullHeightInLaptopMode && !CGRectIsNull(self.horizontalFold))
            padding = -safeArea.top;
        CGFloat radii[] = {
            [self.cornerProbe effectiveRadiusForCorner:UIRectCornerTopLeft],
            [self.cornerProbe effectiveRadiusForCorner:UIRectCornerTopRight],
        };
        // With the full screen setting, the ends of the first few lines are covered anyway
        CGFloat insets[] = {self.sideInsets.left + textPadding, safeArea.right + textPadding};
        for (int i = 0; i < 2; i++) {
            CGFloat radius = radii[i];
            CGFloat dx = radius - insets[i];
            if (dx <= 0)
                continue;
            CGFloat cutoff = radius - sqrt(radius * radius - dx * dx);
            padding = MAX(padding, ceil(cutoff - textPadding - safeArea.top));
        }
    }
#endif
    if (self.topConstraint.constant != padding)
        self.topConstraint.constant = padding;
}

// When the keyboard is hidden, stay in the safe area so the last line isn't cut off by the rounded corners of the screen
- (void)updateBottomPadding {
    self.bottomConstraint.constant = MAX(self.keyboardPadding, self.view.safeAreaInsets.bottom);
}

- (void)keyboardDidSomething:(NSNotification *)notification {
    if (self.ignoreKeyboardMotion)
        return;
    // Laying out the terminal can make the keyboard send another notification right away. Don't start over inside it.
    static BOOL busy = NO;
    if (busy)
        return;
    busy = YES;
    [self keyboardChanged:notification];
    busy = NO;
}

- (void)keyboardChanged:(NSNotification *)notification {

    CGRect screenKeyboardFrame = [notification.userInfo[UIKeyboardFrameEndUserInfoKey] CGRectValue];
    // notification.object is nil before iOS 16.1 and the correct UIScreen after iOS 16.1
    // Avoid UIScreen.mainScreen when possible, it's ambiguous on devices with two displays
    UIScreen *screen = notification.object ?: self.view.window.windowScene.screen ?: UIScreen.mainScreen;
    CGRect keyboardFrame = [self.view convertRect:screenKeyboardFrame fromCoordinateSpace:screen.coordinateSpace];
    if (CGRectEqualToRect(keyboardFrame, CGRectZero))
        return;
    CGRect intersection = CGRectIntersection(keyboardFrame, self.view.bounds);
    keyboardFrame = intersection;
    NSLog(@"%@ %@", notification.name, @(keyboardFrame));
    self.hasExternalKeyboard = keyboardFrame.size.height < 100;
    CGFloat pad = CGRectGetMaxY(self.view.bounds) - CGRectGetMinY(keyboardFrame);
    // The keyboard appears to be undocked. This means it can either be split or
    // truly floating. In the former case we want to keep the pad, but in the
    // latter we should fall back to the input accessory view instead of the
    // keyboard. Compare the whole keyboard to the screen, not just the part that
    // overlaps this window, since the window may not be as wide as the screen.
    BOOL floating = pad != keyboardFrame.size.height && screenKeyboardFrame.size.width != screen.bounds.size.width;
    if (CGRectIsNull(intersection) || floating) {
        pad = MAX(self.view.safeAreaInsets.bottom, self.termView.inputAccessoryView.frame.size.height);
    }
    [self updateBarForFold];
    if (self.barView.contentOffset != 0)
        pad = self.foldPadding;
    // NSLog(@"pad %f", pad);
    BOOL padChanged = pad != self.keyboardPadding;
    self.keyboardPadding = pad;
    [self scheduleKeyboardPaddingCorrection];

    BOOL initialLayout = self.termView.needsUpdateConstraints;
    [self.view setNeedsUpdateConstraints];
    // Only animate when the keyboard really moved while Shellix is on screen. When Shellix comes back from the background,
    // iOS sends keyboard notifications while it resizes the window, and laying out the terminal right then could keep the
    // app busy until iOS ended it. The normal layout that follows takes care of it then.
    BOOL active = UIApplication.sharedApplication.applicationState == UIApplicationStateActive;
    if (!initialLayout && padChanged && active) {
        // if initial layout hasn't happened yet, the terminal view is going to be at a really weird place, so animating it is going to look really bad
        NSNumber *interval = notification.userInfo[UIKeyboardAnimationDurationUserInfoKey];
        NSNumber *curve = notification.userInfo[UIKeyboardAnimationCurveUserInfoKey];
        [UIView animateWithDuration:interval.doubleValue
                              delay:0
                            options:curve.integerValue << 16
                         animations:^{
                             [self.view layoutIfNeeded];
                         }
                         completion:nil];
    }
}

// The area around the fold when iPhone Duo is partially folded like a laptop, or CGRectNull.
- (CGRect)horizontalFold {
#ifdef __IPHONE_27_1
    if (@available(iOS 27.1, *)) {
        for (UIViewReservedRegion *region in [self.view reservedRegionsOfKind:UIViewReservedRegionKind.divisionRegionKind]) {
            if (region.active && region.frame.size.width > region.frame.size.height)
                return region.frame;
        }
    }
#endif
    return CGRectNull;
}

// When iPhone Duo is folded like a laptop, the system puts the keyboard below the fold and the bar above it. Put the bar in the fold instead, like a Touch Bar.
- (void)updateBarForFold {
    CGFloat offset = 0;
    CGRect fold = self.horizontalFold;
    BarView *bar = self.barView;
    if (!CGRectIsNull(fold) && bar.window != nil && self.view.window != nil) {
        CGRect barFrame = [bar convertRect:bar.bounds toCoordinateSpace:self.view];
        // If the bar isn't sitting right on top of the fold, the keyboard isn't below it (e.g. with a hardware keyboard the bar is at the bottom of the screen)
        if (fabs(CGRectGetMaxY(barFrame) - CGRectGetMinY(fold)) < 2) {
            offset = CGRectGetMidY(fold) - CGRectGetMidY(barFrame);
            // The keyboard's view can start at the top of the fold, but that part of it is empty, so make sure the bar gets touches there
            if (bar.superview.subviews.lastObject != bar)
                [bar.superview bringSubviewToFront:bar];
        }
    }
    if (fabs(bar.contentOffset - offset) >= 1) {
        BOOL wasTouchBar = bar.isTouchBar;
        bar.contentOffset = offset;
        if (bar.isTouchBar != wasTouchBar) {
            [self _updateStyleFromPreferences:NO];
            [self resizeBar];
        }
    }
    [self updateTopPadding];
}

// How much of the view is below the terminal when the bar has been moved by updateBarForFold
- (CGFloat)foldPadding {
    BarView *bar = self.barView;
    CGRect barFrame = CGRectOffset([bar convertRect:bar.bounds toCoordinateSpace:self.view], 0, bar.contentOffset);
    CGFloat terminalBottom = MIN(CGRectGetMinY(self.horizontalFold), CGRectGetMinY(barFrame) + 4);
    return CGRectGetMaxY(self.view.bounds) - terminalBottom;
}

// Wait for things to settle, then make sure the notifications were telling the truth
- (void)scheduleKeyboardPaddingCorrection {
    [NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(correctKeyboardPadding) object:nil];
    [self performSelector:@selector(correctKeyboardPadding) withObject:nil afterDelay:0.5];
}

// When folding or unfolding iPhone Duo, the last keyboard notification can have a frame that only includes the bar and not the keyboard below it, which would leave the bottom of the terminal covered. The bar is always on top of the keyboard, so check where it actually ended up.
// On iPad with a hardware keyboard, the frame can be empty when the app starts, even though the bar is at the bottom of the screen.
- (void)correctKeyboardPadding {
    [self updateBarForFold];
    UIView *bar = self.termView.inputAccessoryView;
    if (bar.window == nil || self.view.window == nil || !self.termView.isFirstResponder)
        return;
    CGRect barFrame = [bar convertRect:bar.bounds toCoordinateSpace:self.view];
    // The keyboard on iPad can also be floating or split, and then the bar doesn't say anything about the bottom of the terminal
    if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad && CGRectGetMaxY(barFrame) < CGRectGetMaxY(self.view.bounds) - 1)
        return;
    CGFloat pad = CGRectGetMaxY(self.view.bounds) - CGRectGetMinY(barFrame);
    if (self.barView.contentOffset != 0)
        pad = self.foldPadding;
    if (pad <= 0 || fabs(pad - self.keyboardPadding) < 1)
        return;
    NSLog(@"correcting keyboard padding from %f to %f", self.keyboardPadding, pad);
    self.keyboardPadding = pad;
    self.hasExternalKeyboard = pad < 100;
    [UIView animateWithDuration:0.2 animations:^{
        [self.view layoutIfNeeded];
    }];
}

- (void)setHasExternalKeyboard:(BOOL)hasExternalKeyboard {
    _hasExternalKeyboard = hasExternalKeyboard;
    [self _updateStyleFromPreferences:YES];
}

- (void)prepareForSegue:(UIStoryboardSegue *)segue sender:(id)sender {
    if ([segue.identifier isEqualToString:@"embed"]) {
        // You might want to check if this is your embed segue here
        // in case there are other segues triggered from this view controller.
        segue.destinationViewController.view.translatesAutoresizingMaskIntoConstraints = NO;
    }
}

- (void)traitCollectionDidChange:(UITraitCollection *)previousTraitCollection {
    // Hack to resolve a layering mismatch between the UI and preferences.
    if (@available(iOS 12.0, *)) {
        if (previousTraitCollection.userInterfaceStyle != self.traitCollection.userInterfaceStyle) {
            // Ensure that the relevant things listening for this will update.
            UserPreferences.shared.colorScheme = UserPreferences.shared.colorScheme;
        }
    }
    // The size class can change at any time, e.g. when folding or unfolding iPhone Duo.
    CGFloat oldBarHeight = self.barHeight.constant;
    [self updateBarHeight];
    if (self.barHeight.constant != oldBarHeight) {
        [self.barView setNeedsLayout];
        // The bar is in the keyboard's window, which won't notice the new height until something else causes a layout.
        if (self.termView.isFirstResponder) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [self.termView reloadInputViews];
            });
        }
    }
}

#pragma mark Bar

- (IBAction)showAbout:(id)sender {
    UINavigationController *navigationController = [[UIStoryboard storyboardWithName:@"About" bundle:nil] instantiateInitialViewController];
    if ([sender isKindOfClass:[UIGestureRecognizer class]]) {
        UIGestureRecognizer *recognizer = sender;
        if (recognizer.state == UIGestureRecognizerStateBegan) {
            AboutViewController *aboutViewController = (AboutViewController *) navigationController.topViewController;
            aboutViewController.includeDebugPanel = YES;
        } else {
            return;
        }
    }
    [self presentViewController:navigationController animated:YES completion:nil];
    [self.termView resignFirstResponder];
}

// Whether there's room for iPad-sized keys. This is always true on iPad, and true on the inner display of iPhone Duo. Large iPhones in landscape are only regular horizontally, so they don't count.
- (BOOL)usesLargeBar {
    if (UIDevice.currentDevice.userInterfaceIdiom == UIUserInterfaceIdiomPad)
        return YES;
    return self.traitCollection.horizontalSizeClass == UIUserInterfaceSizeClassRegular &&
        self.traitCollection.verticalSizeClass == UIUserInterfaceSizeClassRegular;
}

- (void)updateBarHeight {
    self.barHeight.constant = self.usesLargeBar ? 43 : 36;
}

- (void)resizeBar {
    CGSize bar = self.barView.bounds.size;
    // set sizing parameters on bar
    // numbers stolen from iVim and modified somewhat
    if (self.barView.isTouchBar) {
        // fill the whole width with keys, leaving nothing for the flexible space in the middle
        NSInteger count = self.bar.arrangedSubviews.count;
        UIEdgeInsets safeArea = self.barView.safeAreaInsets;
        CGFloat width = bar.width - safeArea.left - safeArea.right - 2 * 15 - self.bar.spacing * (count - 1);
        [self setBarHorizontalPadding:15 verticalPadding:8 buttonWidth:floor(width / (count - 1))];
    } else if (!self.usesLargeBar) {
        // phone
        [self setBarHorizontalPadding:6 verticalPadding:6 buttonWidth:32];
    } else if (bar.width >= 450) {
        // wide ipad, unfolded iPhone Duo
        [self setBarHorizontalPadding:15 verticalPadding:8 buttonWidth:43];
    } else {
        // narrow ipad (slide over)
        [self setBarHorizontalPadding:10 verticalPadding:8 buttonWidth:36];
    }
    [UIView performWithoutAnimation:^{
        [self.barView layoutIfNeeded];
    }];
}

- (void)setBarHorizontalPadding:(CGFloat)horizontal verticalPadding:(CGFloat)vertical buttonWidth:(CGFloat)buttonWidth {
    self.barLeading.constant = self.barTrailing.constant = horizontal;
    self.barTop.constant = self.barBottom.constant = vertical;
    self.barButtonWidth.constant = buttonWidth;
}

- (IBAction)pressEscape:(id)sender {
    [self pressKey:@"\x1b"];
}
- (IBAction)pressTab:(id)sender {
    [self pressKey:[self.termView takeShift] ? @"\x1b[Z" : @"\t"];
}
- (void)pressKey:(NSString *)key {
    [self.termView insertText:key];
}

- (IBAction)pressControl:(id)sender {
    self.controlKey.selected = !self.controlKey.selected;
}
- (IBAction)pressShift:(id)sender {
    self.shiftKey.selected = !self.shiftKey.selected;
}
    
- (IBAction)pressArrow:(ArrowBarButton *)sender {
    if (sender.direction != ArrowNone && [self.termView takeShift]) {
        char directions[] = {[ArrowUp] = 'A', [ArrowDown] = 'B', [ArrowLeft] = 'D', [ArrowRight] = 'C'};
        [self pressKey:[TerminalView shiftedArrow:directions[sender.direction]]];
        return;
    }
    switch (sender.direction) {
        case ArrowUp: [self pressKey:[self.terminal arrow:'A']]; break;
        case ArrowDown: [self pressKey:[self.terminal arrow:'B']]; break;
        case ArrowLeft: [self pressKey:[self.terminal arrow:'D']]; break;
        case ArrowRight: [self pressKey:[self.terminal arrow:'C']]; break;
        case ArrowNone: break;
    }
}

- (void)switchTerminal:(UIKeyCommand *)sender {
    unsigned i = (unsigned) sender.input.integerValue;
    if (i == 7)
        self.terminal = self.sessionTerminal;
    else
        self.terminal = [Terminal terminalWithType:TTY_CONSOLE_MAJOR number:i];
}

- (void)increaseFontSize:(UIKeyCommand *)command {
    self.termView.overrideFontSize = self.termView.effectiveFontSize + 1;
}
- (void)decreaseFontSize:(UIKeyCommand *)command {
    self.termView.overrideFontSize = self.termView.effectiveFontSize - 1;
}
- (void)resetFontSize:(UIKeyCommand *)command {
    self.termView.overrideFontSize = 0;
}

- (NSArray<UIKeyCommand *> *)keyCommands {
    static NSMutableArray<UIKeyCommand *> *commands = nil;
    if (commands == nil) {
        commands = [NSMutableArray new];
        for (unsigned i = 1; i <= 7; i++) {
            [commands addObject:
             [UIKeyCommand keyCommandWithInput:[NSString stringWithFormat:@"%d", i]
                                 modifierFlags:UIKeyModifierCommand|UIKeyModifierAlternate|UIKeyModifierShift
                                        action:@selector(switchTerminal:)]];
        }
        [commands addObject:
         [UIKeyCommand keyCommandWithInput:@"+"
                             modifierFlags:UIKeyModifierCommand
                                    action:@selector(increaseFontSize:)
                      discoverabilityTitle:@"Increase Font Size"]];
        [commands addObject:
         [UIKeyCommand keyCommandWithInput:@"="
                             modifierFlags:UIKeyModifierCommand
                                    action:@selector(increaseFontSize:)]];
        [commands addObject:
         [UIKeyCommand keyCommandWithInput:@"-"
                             modifierFlags:UIKeyModifierCommand
                                    action:@selector(decreaseFontSize:)
                      discoverabilityTitle:@"Decrease Font Size"]];
        [commands addObject:
         [UIKeyCommand keyCommandWithInput:@"0"
                             modifierFlags:UIKeyModifierCommand
                                    action:@selector(resetFontSize:)
                      discoverabilityTitle:@"Reset Font Size"]];
        [commands addObject:
         [UIKeyCommand keyCommandWithInput:@","
                             modifierFlags:UIKeyModifierCommand
                                    action:@selector(showAbout:)
                      discoverabilityTitle:@"Settings"]];
    }
    return commands;
}

- (void)setTerminal:(Terminal *)terminal {
    _terminal = terminal;
    self.termView.terminal = self.terminal;
}

- (void)setSessionTerminal:(Terminal *)sessionTerminal {
    if (_terminal == _sessionTerminal)
        self.terminal = sessionTerminal;
    _sessionTerminal = sessionTerminal;
}


#pragma mark Links

// Links like shellix://type?command=apk%20update type a command, for example from a web page. They never run it:
// Shellix asks first, and then the user still has to press Return, so a web page can't run anything by itself.
static const NSUInteger kMaxLinkCommandLength = 2000;

+ (NSString *)commandFromLink:(NSURL *)url {
    NSURLComponents *components = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
    if (![components.scheme.lowercaseString isEqualToString:@"shellix"] || ![components.host.lowercaseString isEqualToString:@"type"])
        return nil;
    NSString *command = nil;
    for (NSURLQueryItem *item in components.queryItems) {
        if ([item.name isEqualToString:@"command"])
            command = item.value;
    }
    // Leave out newlines and other control characters, which could press Return or do other things in the terminal
    NSMutableString *clean = [NSMutableString new];
    [command enumerateSubstringsInRange:NSMakeRange(0, command.length) options:NSStringEnumerationByComposedCharacterSequences usingBlock:^(NSString *character, NSRange range, NSRange enclosing, BOOL *stop) {
        unichar first = [character characterAtIndex:0];
        if (first < 0x20 || first == 0x7f || (first >= 0x80 && first < 0xa0))
            return;
        [clean appendString:character];
    }];
    NSString *trimmed = [clean stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (trimmed.length == 0 || trimmed.length > kMaxLinkCommandLength)
        return nil;
    return trimmed;
}

- (void)handleLink:(NSURL *)url {
    [self handleLink:url attempts:0];
}

- (void)handleLink:(NSURL *)url attempts:(int)attempts {
    // When the link opened the app, the terminal might not be ready yet
    if ((self.sessionTerminal == nil || self.view.window == nil) && attempts < 40) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
            [self handleLink:url attempts:attempts + 1];
        });
        return;
    }
    UIViewController *top = self;
    while (top.presentedViewController != nil)
        top = top.presentedViewController;
    NSString *command = [self.class commandFromLink:url];
    UIAlertController *alert;
    if (command == nil || self.sessionTerminal == nil) {
        alert = [UIAlertController alertControllerWithTitle:@"Can't use this link"
                                                    message:@"Shellix doesn't understand this link, or it has no command to type."
                                             preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleCancel handler:nil]];
    } else {
        alert = [UIAlertController alertControllerWithTitle:@"Type this command?"
                                                    message:[NSString stringWithFormat:@"A link wants to type this in Shellix. It won't run until you check it and press Return.\n\n%@", command]
                                             preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
        [alert addAction:[UIAlertAction actionWithTitle:@"Type It" style:UIAlertActionStyleDefault handler:^(UIAlertAction *action) {
            [self.sessionTerminal sendInput:[command dataUsingEncoding:NSUTF8StringEncoding]];
            [self.termView becomeFirstResponder];
        }]];
    }
    [top presentViewController:alert animated:YES completion:nil];
}
@end

@implementation CornerProbeView

- (void)layoutSubviews {
    [super layoutSubviews];
    if (self.onLayout)
        self.onLayout();
}

@end

@implementation BarView
@dynamic allowsSelfSizing;

- (void)setContentOffset:(CGFloat)contentOffset {
    _contentOffset = contentOffset;
    self.terminalViewController.bar.transform = CGAffineTransformMakeTranslation(0, contentOffset);
}

- (BOOL)isTouchBar {
    return self.contentOffset != 0;
}

- (BOOL)pointInside:(CGPoint)point withEvent:(UIEvent *)event {
    if (self.contentOffset != 0)
        return CGRectContainsPoint(CGRectOffset(self.bounds, 0, self.contentOffset), point);
    return [super pointInside:point withEvent:event];
}

- (void)layoutSubviews {
    [self.terminalViewController resizeBar];
    // The bar can show up or change size after the last keyboard notification
    [self.terminalViewController scheduleKeyboardPaddingCorrection];
}

- (void)didMoveToWindow {
    [super didMoveToWindow];
    if (self.window != nil)
        [self.terminalViewController scheduleKeyboardPaddingCorrection];
}

@end
