//
//  TerminalView.h
//  Shellix
//
//  Created by Theodore Dubois on 11/3/17.
//

#import <UIKit/UIKit.h>
#import "Terminal.h"

enum OverrideAppearance {
    OverrideAppearanceNone,
    OverrideAppearanceLight,
    OverrideAppearanceDark,
};

@interface TerminalView : UIView <UITextInput, WKScriptMessageHandler, UIScrollViewDelegate>

@property IBInspectable (nonatomic) BOOL canBecomeFirstResponder;

@property (nonatomic) CGFloat overrideFontSize;
@property (readonly) CGFloat effectiveFontSize;
@property (nonatomic) enum OverrideAppearance overrideAppearance;

@property (nonatomic) UIKeyboardAppearance keyboardAppearance;

@property (weak) IBOutlet UIInputView *inputAccessoryView;
@property (weak) IBOutlet UIButton *controlKey;
@property (weak) IBOutlet UIButton *shiftKey;

// The Shift key in the bar applies to the next key, or to every key while it's held down. Returns whether it applies now, and
// turns it off afterwards unless it's held.
- (BOOL)takeShift;
// What a shifted arrow key sends (like xterm). direction is A, B, C or D.
+ (NSString *)shiftedArrow:(char)direction;

@property (nonatomic) Terminal *terminal;

@end
