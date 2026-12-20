//
//  Roots.m
//  Shellix
//
//  Created by Theodore Dubois on 6/7/20.
//

#import <FileProvider/FileProvider.h>
#import "Roots.h"
#import "AppGroup.h"
#import "UserPreferences.h"
#import "iOSFS.h"
#import "NSObject+SaneKVO.h"
#include "tools/fakefs.h"

static NSURL *RootsDir(void) {
    static NSURL *rootsDir;
    static dispatch_once_t token;
    dispatch_once(&token, ^{
        rootsDir = [ContainerURL() URLByAppendingPathComponent:@"roots"];
        NSFileManager *manager = [NSFileManager defaultManager];
        [manager createDirectoryAtURL:rootsDir
          withIntermediateDirectories:YES
                           attributes:@{}
                                error:nil];
    });
    return rootsDir;
}

static NSString *kDefaultRoot = @"Default Root";
static NSString *kRootToReset = @"Reset Filesystem";

@interface Roots ()
@property NSMutableOrderedSet<NSString *> *roots;
@property BOOL updatingDomains;
@property BOOL domainsNeedUpdate;
@property BOOL wantsVersionFile;
@end

@implementation Roots

- (instancetype)init {
    if (self = [super init]) {
        NSString *resetRoot = [self moveAwayRootToReset];
        NSError *error = nil;
        NSArray<NSString *> *rootNames = [NSFileManager.defaultManager contentsOfDirectoryAtPath:RootsDir().path error:&error];
        NSAssert(error == nil, @"couldn't list roots: %@", error);
        self.roots = [NSMutableOrderedSet orderedSetWithArray:[self removeX86Roots:rootNames]];
        if (resetRoot != nil || !self.roots.count) {
            // import default root
            NSError *error;
            if (![self importRootFromArchive:[NSBundle.mainBundle URLForResource:@"root" withExtension:@"tar.gz"]
                                        name:resetRoot ?: @"default"
                                       error:&error
                            progressReporter:nil]) {
                // After a reset, there can be another filesystem to start from
                NSLog(@"failed to import default root, error %@", error);
                NSAssert(self.roots.count, @"failed to import default root, error %@", error);
            } else {
                _wantsVersionFile = YES;
                if (resetRoot != nil) {
                    self.defaultRoot = resetRoot;
                    // These might need a program that was in the old filesystem
                    for (NSString *key in @[kPreferenceLaunchCommandKey, kPreferenceBootCommandKey])
                        [NSUserDefaults.standardUserDefaults removeObjectForKey:key];
                }
            }
            self.rootToReset = nil;
        }
        [self observe:@[@"roots"] options:0 owner:self usingBlock:^(typeof(self) self) {
            if (self.defaultRoot == nil && self.roots.count)
                self.defaultRoot = self.roots[0];
            [self syncFileProviderDomains];
        }];
        if (resetRoot != nil) {
            // The new filesystem has the same name as the old one, so this has to happen before adding it again
            self.updatingDomains = YES;
            [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
                void (^done)(NSError *error) = ^(NSError *error) {
                    if (error != nil)
                        NSLog(@"error removing domain: %@", error);
                    self.updatingDomains = NO;
                    [self syncFileProviderDomains];
                };
                for (NSFileProviderDomain *domain in domains) {
                    if ([domain.identifier isEqualToString:resetRoot]) {
                        [NSFileProviderManager removeDomain:domain completionHandler:done];
                        return;
                    }
                }
                done(error);
            }];
        } else {
            [self syncFileProviderDomains];
        }

        if ((!self.defaultRoot || ![self.roots containsObject:self.defaultRoot]) && self.roots.count)
            self.defaultRoot = self.roots.firstObject;
    }
    return self;
}

- (NSString *)rootToReset {
    return [NSUserDefaults.standardUserDefaults stringForKey:kRootToReset];
}
- (void)setRootToReset:(NSString *)name {
    [NSUserDefaults.standardUserDefaults setObject:name forKey:kRootToReset];
    [NSUserDefaults.standardUserDefaults synchronize];
}

// Returns the name of the filesystem to reset, which has to be installed again, or nil
- (NSString *)moveAwayRootToReset {
    NSFileManager *manager = NSFileManager.defaultManager;
    // Deleting lots of files takes a while, and iOS kills apps that take too long to start. So
    // just move them out of the way first. If the app gets closed before they're all deleted,
    // continue the next time.
    NSURL *trash = [ContainerURL() URLByAppendingPathComponent:@"deleted roots"];
    NSString *name = self.rootToReset;
    if (name != nil && (name.length == 0 || [name containsString:@"/"] || [name isEqualToString:@"."] || [name isEqualToString:@".."])) {
        // This would be a different folder, like the one with all the filesystems
        NSLog(@"not resetting a filesystem with an invalid name: %@", name);
        name = self.rootToReset = nil;
    }
    // If it doesn't exist, the app was closed after this, but before the new one was installed
    if (name != nil && [manager fileExistsAtPath:[self rootUrl:name].path]) {
        [manager createDirectoryAtURL:trash withIntermediateDirectories:YES attributes:nil error:nil];
        NSError *error;
        if ([manager moveItemAtURL:[self rootUrl:name] toURL:[trash URLByAppendingPathComponent:NSUUID.UUID.UUIDString] error:&error]) {
            // Copies of files that were opened in other apps
            [manager removeItemAtURL:[NSFileProviderManager.defaultManager.documentStorageURL URLByAppendingPathComponent:name] error:nil];
        } else {
            NSLog(@"failed to reset filesystem %@: %@", name, error);
            name = self.rootToReset = nil;
        }
    }
    if ([manager fileExistsAtPath:trash.path]) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            [manager removeItemAtURL:trash error:nil];
        });
    }
    return name;
}

// This used to run x86 programs instead of ARM64. Filesystems from before that can't be
// started, so delete them. If nothing is left, a new one gets installed.
- (NSArray<NSString *> *)removeX86Roots:(NSArray<NSString *> *)names {
    NSMutableArray<NSString *> *remaining = [names mutableCopy];
    NSFileManager *manager = NSFileManager.defaultManager;
    for (NSString *name in names) {
        NSURL *root = [self rootUrl:name];
        if (![manager fileExistsAtPath:[root URLByAppendingPathComponent:@"data/lib/ld-musl-i386.so.1"].path])
            continue;
        NSError *error;
        if (![manager removeItemAtURL:root error:&error]) {
            NSLog(@"failed to remove x86 root %@: %@", name, error);
            continue;
        }
        [remaining removeObject:name];
    }
    return remaining;
}

- (NSString *)defaultRoot {
    return [NSUserDefaults.standardUserDefaults stringForKey:kDefaultRoot];
}
- (void)setDefaultRoot:(NSString *)defaultRoot {
    [NSUserDefaults.standardUserDefaults setObject:defaultRoot forKey:kDefaultRoot];
}

- (NSURL *)rootUrl:(NSString *)name {
    return [RootsDir() URLByAppendingPathComponent:name];
}

- (void)syncFileProviderDomains {
    if (self.updatingDomains) {
        self.domainsNeedUpdate = YES;
        return;
    }
    self.updatingDomains = YES;
    self.domainsNeedUpdate = NO;

    [NSFileProviderManager getDomainsWithCompletionHandler:^(NSArray<NSFileProviderDomain *> *domains, NSError *error) {
        void (^onError)(NSError *error) = ^(NSError *error) {
            if (error != nil)
                NSLog(@"error adjusting domains: %@", error);
        };
        onError(error);
        NSMutableOrderedSet<NSString *> *missingRoots = [self.roots mutableCopy];
        for (NSFileProviderDomain *domain in domains) {
            if ([missingRoots containsObject:domain.identifier]) {
                [missingRoots removeObject:domain.identifier];
            } else {
                [NSFileManager.defaultManager removeItemAtURL:
                 [NSFileProviderManager.defaultManager.documentStorageURL
                  URLByAppendingPathComponent:domain.pathRelativeToDocumentStorage]
                                                        error:nil];
                [NSFileProviderManager removeDomain:domain completionHandler:onError];
            }
        }
        for (NSString *rootId in missingRoots) {
            [NSFileProviderManager addDomain:[[NSFileProviderDomain alloc] initWithIdentifier:rootId
                                                                                  displayName:rootId
                                                                pathRelativeToDocumentStorage:rootId]
                           completionHandler:onError];
        }
        if (self.domainsNeedUpdate)
            [self syncFileProviderDomains];
        self.updatingDomains = NO;
    }];
}

- (BOOL)accessInstanceVariablesDirectly {
    return YES;
}

void root_progress_callback(void *cookie, double progress, const char *message, bool *should_cancel) {
    id <ProgressReporter> reporter = (__bridge id<ProgressReporter>) cookie;
    [reporter updateProgress:progress message:[NSString stringWithUTF8String:message]];
    if ([reporter shouldCancel])
        *should_cancel = true;
}

- (BOOL)importRootFromArchive:(NSURL *)archive name:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSAssert(![self.roots containsObject:name], @"root already exists: %@", name);
    struct fakefsify_error fs_err;
    NSURL *destination = [self rootUrl:name];
    NSURL *tempDestination = [NSFileManager.defaultManager.temporaryDirectory
                              URLByAppendingPathComponent:[NSProcessInfo.processInfo globallyUniqueString]];
    if (tempDestination == nil)
        return NO;
    if (!fakefs_import(archive.fileSystemRepresentation,
                       tempDestination.fileSystemRepresentation,
                       &fs_err, (struct progress) {(__bridge void *) progress, root_progress_callback})) {
        NSString *domain = NSPOSIXErrorDomain;
        if (fs_err.type == ERR_SQLITE)
            domain = @"SQLite";
        *error = [NSError errorWithDomain:domain
                                     code:fs_err.code
                                 userInfo:@{NSLocalizedDescriptionKey:
                                                [NSString stringWithFormat:@"%s, line %d", fs_err.message, fs_err.line]}];
        if (fs_err.type == ERR_CANCELLED)
            *error = nil;
        free(fs_err.message);
        [NSFileManager.defaultManager removeItemAtURL:tempDestination error:nil];
        return NO;
    }
    if (![NSFileManager.defaultManager moveItemAtURL:tempDestination toURL:destination error:error])
        return NO;

    void (^addRoot)(void) = ^{
        [[self mutableOrderedSetValueForKey:@"roots"] addObject:name];
    };
    if (!NSThread.isMainThread)
        dispatch_sync(dispatch_get_main_queue(), addRoot);
    else
        addRoot();
    return YES;
}

- (BOOL)exportRootNamed:(NSString *)name toArchive:(NSURL *)archive error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSAssert([self.roots containsObject:name], @"trying to export a root that doesn't exist: %@", name);
    struct fakefsify_error fs_err;
    if (!fakefs_export([self rootUrl:name].fileSystemRepresentation,
                       archive.fileSystemRepresentation,
                       &fs_err, (struct progress) {(__bridge void *) progress, root_progress_callback})) {
        // TODO: dedup with above method
        NSString *domain = NSPOSIXErrorDomain;
        if (fs_err.type == ERR_SQLITE)
            domain = @"SQLite";
        *error = [NSError errorWithDomain:domain
                                     code:fs_err.code
                                 userInfo:@{NSLocalizedDescriptionKey: [NSString stringWithUTF8String:fs_err.message]}];
        if (fs_err.type == ERR_CANCELLED)
            *error = nil;
        free(fs_err.message);
        return NO;
    }
    return YES;
}

- (BOOL)destroyRootNamed:(NSString *)name error:(NSError **)error {
    if ([name isEqualToString:self.defaultRoot]) {
        *error = [NSError errorWithDomain:@"Shellix" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Cannot delete the default filesystem"}];
        return NO;
    }
    NSAssert([self.roots containsObject:name], @"root does not exist: %@", name);
    if (![NSFileManager.defaultManager removeItemAtURL:[self rootUrl:name] error:error])
        return NO;
    [[self mutableOrderedSetValueForKey:@"roots"] removeObject:name];
    return YES;
}

- (NSString *)problemWithNewName:(NSString *)name {
    if (name.length == 0)
        return @"Filesystem name can't be empty";
    if ([name containsString:@"/"])
        return @"Filesystem name can't contain /";
    if ([name isEqualToString:@"."] || [name isEqualToString:@".."])
        return @"Filesystem name can't be . or ..";
    if ([self.roots containsObject:name])
        return [NSString stringWithFormat:@"There's already a filesystem named %@", name];
    return nil;
}

- (BOOL)addNewRootNamed:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress {
    NSString *problem = [self problemWithNewName:name];
    if (problem != nil) {
        *error = [NSError errorWithDomain:@"Shellix" code:0 userInfo:@{NSLocalizedDescriptionKey: problem}];
        return NO;
    }
    return [self importRootFromArchive:[NSBundle.mainBundle URLForResource:@"root" withExtension:@"tar.gz"]
                                  name:name error:error progressReporter:progress];
}

- (BOOL)renameRoot:(NSString *)name toName:(NSString *)newName error:(NSError **)error {
    if ([newName isEqualToString:name])
        return YES;
    NSString *problem = [self problemWithNewName:newName];
    if (problem != nil) {
        *error = [NSError errorWithDomain:@"Shellix" code:0 userInfo:@{NSLocalizedDescriptionKey: problem}];
        return NO;
    }
    if ([name isEqualToString:self.defaultRoot]) {
        *error = [NSError errorWithDomain:@"Shellix" code:0 userInfo:@{NSLocalizedDescriptionKey: @"Cannot rename the default filesystem"}];
        return NO;
    }
    NSAssert([self.roots containsObject:name], @"root does not exist: %@", name);
    
    if (![NSFileManager.defaultManager moveItemAtURL:[self rootUrl:name] toURL:[self rootUrl:newName] error:error])
        return NO;
    NSUInteger index = [self.roots indexOfObject:name];
    [[self mutableOrderedSetValueForKey:@"roots"] replaceObjectAtIndex:index withObject:newName];
    return YES;
}

+ (instancetype)instance {
    static Roots *instance;
    static dispatch_once_t token;
    dispatch_once(&token, ^{
        instance = [Roots new];
    });
    return instance;
}

@end
