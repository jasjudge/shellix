//
//  DebugReport.h
//  Shellix
//

#import <UIKit/UIKit.h>

NS_ASSUME_NONNULL_BEGIN

// Test reports from shellix-test, for Settings → Debug Report. shellix-test reads the file name from
// /proc/shellix/report and writes its results there; the app keeps the latest one. Nothing is sent anywhere
// unless the user sends the email.
extern NSNotificationName const DebugReportUpdatedNotification;

// Sets the function pointers in fs/proc/shellix.h
void DebugReportInstall(void);
// Whether Settings shows Debug Report: everywhere except copies from the App Store
BOOL DebugReportIsShown(void);
// The latest report, or nil
NSURL *_Nullable DebugReportFile(void);
NSDate *_Nullable DebugReportDate(void);
// The model code, like iPhone19,4
NSString *DebugReportDeviceModel(void);
// Opens an email to shellix@jasjudge.com with the report attached, or the share sheet if Mail isn't set up
void DebugReportSend(UIViewController *presenter, UIView *sourceView);

NS_ASSUME_NONNULL_END
