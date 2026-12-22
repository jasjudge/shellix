//
//  SceneDelegate.m
//  Shellix
//
//  Created by Theodore Dubois on 10/26/19.
//

#import "SceneDelegate.h"
#import "AboutViewController.h"
#include "kernel/flightlog.h"

// For the log kept after a crash: which window, by the start of its session's id
static const char *scene_name(UISceneSession *session) {
    return session.persistentIdentifier.length >= 8 ? [session.persistentIdentifier substringToIndex:8].UTF8String : "?";
}

static int connected_scenes(void) {
    return (int) UIApplication.sharedApplication.connectedScenes.count;
}

TerminalViewController *currentTerminalViewController = NULL;

@interface SceneDelegate ()

@property NSString *terminalUUID;

@end

static NSString *const TerminalUUID = @"TerminalUUID";

@implementation SceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)connectionOptions {
    if ([NSUserDefaults.standardUserDefaults boolForKey:@"recovery"]) {
        UINavigationController *vc = [[UIStoryboard storyboardWithName:@"About" bundle:nil] instantiateInitialViewController];
        AboutViewController *avc = (AboutViewController *) vc.topViewController;
        avc.recoveryMode = YES;
        self.window.rootViewController = vc;
        return;
    }

    flightlog("window %s: opened (%s), %d windows", scene_name(session),
              session.stateRestorationActivity == nil ? "new" : "restored", connected_scenes());
    TerminalViewController *vc = (TerminalViewController *) self.window.rootViewController;
    vc.sceneSession = session;
    if (session.stateRestorationActivity == nil) {
        [vc startNewSession];
    } else {
        self.terminalUUID = session.stateRestorationActivity.userInfo[TerminalUUID];
        [vc reconnectSessionFromTerminalUUID:
         [[NSUUID alloc] initWithUUIDString:self.terminalUUID]];
    }
    // Opened with a shellix:// link
    for (UIOpenURLContext *context in connectionOptions.URLContexts)
        [vc handleLink:context.URL];
}

- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts {
    TerminalViewController *vc = (TerminalViewController *) self.window.rootViewController;
    if (![vc isKindOfClass:TerminalViewController.class])
        return;
    for (UIOpenURLContext *context in URLContexts)
        [vc handleLink:context.URL];
}

- (NSUserActivity *)stateRestorationActivityForScene:(UIScene *)scene {
    NSUserActivity *activity = [[NSUserActivity alloc] initWithActivityType:@"com.jasjudge.shellix.scene"];
    TerminalViewController *vc = (TerminalViewController *) self.window.rootViewController;
    if ([vc isKindOfClass:TerminalViewController.class]) {
        self.terminalUUID = vc.sessionTerminalUUID.UUIDString;
        if (self.terminalUUID != nil) {
            [activity addUserInfoEntriesFromDictionary:@{TerminalUUID: self.terminalUUID}];
        }
    }
    return activity;
}

- (void)sceneDidDisconnect:(UIScene *)scene {
    flightlog("window %s: let go by iOS (it can still come back), %d windows left", scene_name(scene.session), connected_scenes());
}

- (void)sceneWillEnterForeground:(UIScene *)scene {
    flightlog("window %s: back on screen", scene_name(scene.session));
}

- (void)sceneDidEnterBackground:(UIScene *)scene {
    flightlog("window %s: in the background", scene_name(scene.session));
}

- (void)sceneDidBecomeActive:(UIScene *)scene {
    TerminalViewController *terminalViewController = (TerminalViewController *) self.window.rootViewController;;
    currentTerminalViewController = terminalViewController;
}

- (void)sceneWillResignActive:(UIScene *)scene {
    TerminalViewController *terminalViewController = (TerminalViewController *) self.window.rootViewController;

    if (currentTerminalViewController == terminalViewController) {
        currentTerminalViewController = NULL;
    }
}

@end
