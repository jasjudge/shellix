//
//  Share.m
//  Shellix
//

#import <UIKit/UIKit.h>
#import "Share.h"
#import "SceneDelegate.h"
#include "fs/proc/shellix.h"

static void removeFolder(NSURL *folder) {
    [NSFileManager.defaultManager removeItemAtURL:folder error:nil];
}

// Runs on the thread of the program that wrote to /proc/shellix/share. It doesn't wait for the main
// thread, which might be waiting for the kernel.
static int share(const char *hostDir) {
    NSURL *folder = [NSURL fileURLWithPath:[NSString stringWithUTF8String:hostDir] isDirectory:YES];
    NSArray<NSURL *> *files = [NSFileManager.defaultManager contentsOfDirectoryAtURL:folder
                                                          includingPropertiesForKeys:nil options:0 error:nil];
    if (files.count == 0)
        return -1;
    dispatch_async(dispatch_get_main_queue(), ^{
        UIViewController *vc = currentTerminalViewController;
        if (vc == nil || vc.view.window == nil) {
            removeFolder(folder);
            return;
        }
        while (vc.presentedViewController != nil && !vc.presentedViewController.isBeingDismissed)
            vc = vc.presentedViewController;
        UIActivityViewController *sheet = [[UIActivityViewController alloc] initWithActivityItems:files applicationActivities:nil];
        sheet.completionWithItemsHandler = ^(UIActivityType type, BOOL completed, NSArray *items, NSError *error) {
            // Other apps get their own copy, so the files aren't needed anymore
            removeFolder(folder);
        };
        // On iPad it's a popover, so it needs a place to point at
        sheet.popoverPresentationController.sourceView = vc.view;
        sheet.popoverPresentationController.sourceRect = CGRectMake(CGRectGetMidX(vc.view.bounds), CGRectGetMidY(vc.view.bounds), 0, 0);
        sheet.popoverPresentationController.permittedArrowDirections = 0;
        [vc presentViewController:sheet animated:YES completion:nil];
    });
    return 0;
}

// Runs on the thread of the program that wrote to /proc/shellix/open, and doesn't wait for the main thread either
static int openLink(const char *link) {
    NSString *string = [NSString stringWithUTF8String:link];
    NSURL *url = string == nil ? nil : [NSURL URLWithString:string];
    if (url == nil)
        return -1;
    dispatch_async(dispatch_get_main_queue(), ^{
        // Programs in the background can't switch to another app
        if (UIApplication.sharedApplication.applicationState == UIApplicationStateActive)
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:nil];
    });
    return 0;
}

void ShareInstall(void) {
    proc_shellix_share = share;
    proc_shellix_open = openLink;
}
