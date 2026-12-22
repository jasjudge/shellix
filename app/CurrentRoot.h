//
//  CurrentRoot.h
//  Shellix
//
//  Created by Theodore Dubois on 11/4/21.
//

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

extern int fs_shellix_version;
extern int fs_shellix_apk_version;

void FsInitialize(void);
bool FsIsManaged(void);
bool FsNeedsRepositoryUpdate(void);
/// Updates /etc/apk/repositories, unless the user changed it. When upgrading, this also switches those to the new version of Alpine.
void FsUpdateOnlyRepositoriesFile(void);
/// Goes back to the default, and keeps the old ones in /etc/apk/repositories.old. Like the rest of these, current has to be set.
BOOL FsResetRepositories(void);
void FsUpdateRepositories(void);

/// An integer representing the current major version of the apk repositories. An upgrade will be run if the number in /shellix/apk-version is smaller. After a successful upgrade, the newer number is copied into /shellix/apk-version.
/// To upgrade:
/// - update the default rootfs to the same version, in gen_root.py
/// - update gen_apk_repositories.py to generate the new version of /etc/apk/repositories
/// - set both of the following constants appropriately, making sure to use a larger number than the previous one
#define CURRENT_APK_VERSION 32500
#define CURRENT_APK_VERSION_STRING "Alpine v3.25"

extern NSString *const FsUpdatedNotification;

NS_ASSUME_NONNULL_END
