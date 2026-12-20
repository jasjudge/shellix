//
//  Roots.h
//  Shellix
//
//  Created by Theodore Dubois on 6/7/20.
//

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@protocol ProgressReporter

- (void)updateProgress:(double)progressFraction message:(NSString *)progressMessage;
- (BOOL)shouldCancel;

@end

@interface Roots : NSObject

+ (instancetype)instance;

@property (readonly) NSOrderedSet<NSString *> *roots;
@property NSString *defaultRoot;
@property (readonly) BOOL wantsVersionFile;
- (NSURL *)rootUrl:(NSString *)name;
- (BOOL)importRootFromArchive:(NSURL *)archive name:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress;
- (BOOL)exportRootNamed:(NSString *)name toArchive:(NSURL *)archive error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress;
- (BOOL)destroyRootNamed:(NSString *)name error:(NSError **)error;
- (BOOL)renameRoot:(NSString *)name toName:(NSString *)newName error:(NSError **)error;
// Why a new filesystem can't have this name, or nil if it can.
- (nullable NSString *)problemWithNewName:(NSString *)name;
// Adds a filesystem with the same files as a new install.
- (BOOL)addNewRootNamed:(NSString *)name error:(NSError **)error progressReporter:(id<ProgressReporter> _Nullable)progress;

// If this is set, the filesystem with this name gets deleted and replaced with a new one the next
// time the app starts. It can't be deleted right away because it's in use.
@property (nullable) NSString *rootToReset;

@end

NS_ASSUME_NONNULL_END
