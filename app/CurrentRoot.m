//
//  CurrentRoot.m
//  Shellix
//
//  Created by Theodore Dubois on 11/4/21.
//

#import "CurrentRoot.h"
#include "kernel/calls.h"
#include "fs/path.h"


int fs_shellix_version;
int fs_shellix_apk_version;

static ssize_t read_file(const char *path, char *buf, size_t size) {
    struct fd *fd = generic_open(path, O_RDONLY_, 0);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    ssize_t n = fd->ops->read(fd, buf, size);
    fd_close(fd);
    if (n == size)
        return _ENAMETOOLONG;
    return n;
}

static ssize_t write_file(const char *path, const char *buf, size_t size) {
    struct fd *fd = generic_open(path, O_WRONLY_|O_CREAT_|O_TRUNC_, 0644);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    ssize_t n = fd->ops->write(fd, buf, size);
    fd_close(fd);
    return n;
}
static int remove_directory(const char *path) {
    return generic_rmdirat(AT_PWD, path);
}

// Earlier versions added this as /etc/profile.d/ssh-agent.sh. It's only here to recognize it, with the name that the app
// had at the time.
#define SSH_AGENT_SCRIPT(app) \
    "# Added by " app ". Starts ssh-agent if it's installed, and uses the same one in every\n" \
    "# window. Delete this file if you don't want that.\n" \
    "if [ -z \"$SSH_AUTH_SOCK\" ] && command -v ssh-agent >/dev/null 2>&1; then\n" \
    "    export SSH_AUTH_SOCK=\"$HOME/.ssh/agent.sock\"\n" \
    "    ssh-add -l >/dev/null 2>&1\n" \
    "    if [ $? = 2 ]; then\n" \
    "        # not running, or left over from before " app " was closed\n" \
    "        [ -d \"$HOME/.ssh\" ] || mkdir -m 700 \"$HOME/.ssh\"\n" \
    "        rm -f \"$SSH_AUTH_SOCK\"\n" \
    "        ssh-agent -a \"$SSH_AUTH_SOCK\" >/dev/null 2>&1\n" \
    "    fi\n" \
    "fi\n"

static const char ssh_config[] =
    "# Added by Shellix. If ssh-agent is running, it remembers a key after you type its\n"
    "# passphrase. Delete this file if you don't want that.\n"
    "AddKeysToAgent yes\n";
// What builds before 838 wrote, when ssh-agent was started by default
static const char ssh_config_1[] =
    "# Added by Shellix. After you type the passphrase for a key, ssh-agent remembers it until\n"
    "# Shellix is closed. Delete this file if you don't want that.\n"
    "AddKeysToAgent yes\n";

// The folder where Shellix keeps what it knows about this filesystem (its version, which
// Alpine version, what it last wrote to /etc/apk/repositories, ...). It was /ish before
// build 856; FsMoveMetaFolder moves it. If that fails, the old one is used.
static const char *meta_dir = "/shellix";
static const char *meta_path(const char *name) {
    return [NSString stringWithFormat:@"%s/%s", meta_dir, name].UTF8String;
}

// Don't replace something that was already there
static bool write_new_file(const char *path, const char *contents) {
    char buf[1];
    if (read_file(path, buf, sizeof(buf)) != _ENOENT)
        return true;
    return write_file(path, contents, strlen(contents)) >= 0;
}

// Removes the script that started ssh-agent in every window, unless it was changed
static void remove_ssh_agent_script(void) {
    const char *path = "/etc/profile.d/ssh-agent.sh";
    char buf[1024] = {};
    if (read_file(path, buf, sizeof(buf) - 1) <= 0)
        return;
    if (strcmp(buf, SSH_AGENT_SCRIPT("Shellix")) == 0 || strcmp(buf, SSH_AGENT_SCRIPT("iSH")) == 0)
        generic_unlinkat(AT_PWD, path);
}

// Makes ssh add keys to ssh-agent, if the user started it. This only happens once, so that changing or deleting the file
// works. the ssh-agent file in the meta folder is 3 when all of this has been done. Before that, ssh-agent was started by default.
static void FsInstallSshConfig(void) {
    // It was called ish.conf before build 856. If it wasn't changed (it has the text
    // of this build or of an older one), it's renamed, and gets this build's text.
    char old[256] = {};
    const char *old_path = "/etc/ssh/ssh_config.d/ish.conf";
    if (read_file(old_path, old, sizeof(old) - 1) > 0 && (strcmp(old, ssh_config) == 0 || strcmp(old, ssh_config_1) == 0) &&
            generic_renameat(AT_PWD, old_path, AT_PWD, "/etc/ssh/ssh_config.d/shellix.conf", 0) == 0)
        write_file("/etc/ssh/ssh_config.d/shellix.conf", ssh_config, strlen(ssh_config));

    char buf[10] = {};
    int version = 0;
    if (read_file(meta_path("ssh-agent"), buf, sizeof(buf) - 1) > 0)
        version = atoi(buf);
    if (version >= 3)
        return;

    remove_ssh_agent_script();
    if (version < 2) {
        // ssh might not be installed yet
        generic_mkdirat(AT_PWD, "/etc/ssh", 0755);
        generic_mkdirat(AT_PWD, "/etc/ssh/ssh_config.d", 0755);
        if (!write_new_file("/etc/ssh/ssh_config.d/shellix.conf", ssh_config))
            return;
    }
    write_file(meta_path("ssh-agent"), "3\n", 2);
}

static const char la_script[] =
    "#!/bin/sh\n"
    "# Added by Shellix\n"
    "exec ls -a --color=auto \"$@\"\n";
// What la was before it showed colors, to update it if it wasn't changed
static const char la_script_1[] =
    "#!/bin/sh\n"
    "# Added by Shellix\n"
    "exec ls -a \"$@\"\n";

static const char color_script[] =
    "# Added by Shellix. Shows folders, programs and links in color in ls, like other Linux\n"
    "# terminals do. Delete this file if you don't want that.\n"
    "alias ls='ls --color=auto'\n";

// Adds /etc/profile.d/color.sh once, so that deleting it works. the color file in the meta folder is whether it was done.
static void FsInstallColor(void) {
    char buf[4];
    if (read_file(meta_path("color"), buf, sizeof(buf)) > 0)
        return;
    if (write_new_file("/etc/profile.d/color.sh", color_script))
        write_file(meta_path("color"), "1\n", 2);
}

static const char keepalive_script[] =
    "#!/bin/sh\n"
    "# Added by Shellix. Keeps Shellix running in the background for a while, with iOS's\n"
    "# continued processing (iOS 26 and later). See /proc/shellix/keepalive.\n"
    "usage() {\n"
    "    echo 'usage: keepalive TIME   keep running in the background for TIME, like 30m, 2h, or 90s'\n"
    "    echo '                        (a plain number is minutes, at most 24h)'\n"
    "    echo '       keepalive        show whether it is on'\n"
    "    echo '       keepalive stop   stop early'\n"
    "}\n"
    "file=/proc/shellix/keepalive\n"
    "case \"$1\" in\n"
    "    ''|status) cat \"$file\" ;;\n"
    "    stop) echo stop > \"$file\" && sleep 1 && cat \"$file\" ;;\n"
    "    -h|--help|help) usage ;;\n"
    "    *[0-9]h) seconds=$(( ${1%h} * 3600 )) ;;\n"
    "    *[0-9]m) seconds=$(( ${1%m} * 60 )) ;;\n"
    "    *[0-9]s) seconds=${1%s} ;;\n"
    "    *[!0-9]*) usage >&2; exit 2 ;;\n"
    "    *) seconds=$(( $1 * 60 )) ;;\n"
    "esac\n"
    "[ -n \"$seconds\" ] || exit 0\n"
    "case \"$seconds\" in ''|*[!0-9]*) usage >&2; exit 2 ;; esac\n"
    "if ! echo \"$seconds\" > \"$file\" 2>/dev/null; then\n"
    "    [ \"$seconds\" -gt 86400 ] && { echo 'keepalive: the longest is 24h' >&2; exit 2; }\n"
    "    cat \"$file\" >&2; exit 1\n"
    "fi\n"
    "sleep 1\n"
    "cat \"$file\"\n";

static const char *share_script =
    "#!/bin/sh\n"
    "# share FILE...: opens the share sheet with the files, to send them with AirDrop, Mail or\n"
    "# Messages, or save them in the Files app. Added by Shellix (see /proc/shellix/share).\n"
    "if [ $# -eq 0 ] || [ \"$1\" = -h ] || [ \"$1\" = --help ]; then\n"
    "    echo 'usage: share FILE...' >&2\n"
    "    echo 'Opens the share sheet with the files, to send them to another app or device.' >&2\n"
    "    [ $# -eq 0 ] && exit 2 || exit 0\n"
    "fi\n"
    "list=\n"
    "for f in \"$@\"; do\n"
    "    if [ -d \"$f\" ]; then echo \"share: $f is a folder; share a file, like one made with: tar -czf folder.tar.gz folder\" >&2; exit 1; fi\n"
    "    if [ ! -f \"$f\" ]; then echo \"share: $f: no such file\" >&2; exit 1; fi\n"
    "    p=$(realpath \"$f\") || exit 1\n"
    "    list=\"$list$p\n\"\n"
    "done\n"
    "if ! printf '%s' \"$list\" 2>/dev/null > /proc/shellix/share; then\n"
    "    echo 'share: the share sheet could not be opened' >&2\n"
    "    exit 1\n"
    "fi\n";

static const char open_script[] =
    "#!/bin/sh\n"
    "# open LINK: opens a link in Safari, or in the app it belongs to. Added by Shellix (see /proc/shellix/open).\n"
    "if [ $# -ne 1 ] || [ \"$1\" = -h ] || [ \"$1\" = --help ]; then\n"
    "    echo 'usage: open LINK' >&2\n"
    "    echo 'Opens a link, like https://example.com, in Safari or the app it belongs to.' >&2\n"
    "    [ $# -ne 1 ] && exit 2 || exit 0\n"
    "fi\n"
    "if ! printf '%s' \"$1\" 2>/dev/null > /proc/shellix/open; then\n"
    "    echo \"open: $1 could not be opened; a link looks like https://example.com\" >&2\n"
    "    exit 1\n"
    "fi\n";

static const char xclip_script[] =
    "#!/bin/sh\n"
    "# Added by Shellix. Works like xclip, but with the clipboard of iOS, for programs that use xclip to\n"
    "# copy and paste. See /dev/clipboard, /proc/shellix/clipboard and /proc/shellix/clipboard.png.\n"
    "mode=in\n"
    "target=\n"
    "while [ $# -gt 0 ]; do\n"
    "    case \"$1\" in\n"
    "        -o|-out) mode=out ;;\n"
    "        -i|-in) mode=in ;;\n"
    "        -t|-target) target=$2; shift ;;\n"
    "        -se*|-d|-di*|-l|-lo*) shift ;;\n"
    "        -h|-help|--help) echo 'usage: xclip [-i] [FILE...]          copy text'; echo '       xclip -o [-t image/png]      paste text, or a picture'; exit 0 ;;\n"
    "        -*) ;;\n"
    "        *) break ;;\n"
    "    esac\n"
    "    [ $# -gt 0 ] && shift\n"
    "done\n"
    "case \"$mode $target\" in\n"
    "    'out TARGETS') echo TARGETS; exec cat /proc/shellix/clipboard ;;\n"
    "    'out image/png')\n"
    "        if grep -q image/png /proc/shellix/clipboard; then exec cat /proc/shellix/clipboard.png; fi ;;\n"
    "    'out '|'out UTF8_STRING'|'out STRING'|'out TEXT'|'out text/plain'*)\n"
    "        if grep -q UTF8_STRING /proc/shellix/clipboard; then exec cat /dev/clipboard; fi ;;\n"
    "    'in '|'in UTF8_STRING'|'in STRING'|'in TEXT'|'in text/plain'*) cat -- \"$@\" > /dev/clipboard; exit ;;\n"
    "esac\n"
    "echo \"Error: target ${target:-STRING} not available\" >&2\n"
    "exit 1\n";

// Adds a command, unless there's already something with that name. If it's an older
// version of the same script that wasn't changed, it's replaced.
static void install_command_replacing(const char *path, const char *script, const char *old) {
    char buf[8192];
    ssize_t n = read_file(path, buf, sizeof(buf));
    if (n != _ENOENT && !(old != NULL && n == (ssize_t) strlen(old) && memcmp(buf, old, n) == 0))
        return;
    if (write_file(path, script, strlen(script)) < 0)
        return;
    generic_setattrat(AT_PWD, path, make_attr(mode, 0755), true);
}

// Also replaces the same script from before build 856, which used /proc/ish (now a link
// to /proc/shellix, so an old one that was changed still works)
static void install_command(const char *path, const char *script) {
    NSString *old = [@(script) stringByReplacingOccurrencesOfString:@"/proc/shellix" withString:@"/proc/ish"];
    install_command_replacing(path, script, [old isEqualToString:@(script)] ? NULL : old.UTF8String);
}

static void FsInstallCommands(void) {
    install_command_replacing("/bin/la", la_script, la_script_1);
    install_command("/bin/keepalive", keepalive_script);
    install_command("/bin/share", share_script);
    install_command("/bin/open", open_script);
    install_command("/bin/xclip", xclip_script);
}

// Moves /ish, where builds before 856 kept the meta folder, to /shellix
static void FsMoveMetaFolder(void) {
    char buf[64];
    if (read_file("/shellix/version", buf, sizeof(buf)) != _ENOENT)
        return;
    if (read_file("/ish/version", buf, sizeof(buf)) == _ENOENT)
        return;
    if (generic_renameat(AT_PWD, "/ish", AT_PWD, "/shellix", 0) < 0)
        meta_dir = "/ish";
}

void FsInitialize(void) {
    FsMoveMetaFolder();
    // version (in the meta folder) is the last Shellix version that opened this root. Used to migrate the filesystem.
    char buf[1000];
    ssize_t n = read_file(meta_path("version"), buf, sizeof(buf));
    if (n >= 0) {
        NSString *currentVersion = NSBundle.mainBundle.infoDictionary[(__bridge NSString *) kCFBundleVersionKey];
        NSString *currentVersionFile = [NSString stringWithFormat:@"%@\n", currentVersion];

        NSString *version = [[NSString alloc] initWithBytesNoCopy:buf length:n encoding:NSUTF8StringEncoding freeWhenDone:NO];
        version = [version stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
        fs_shellix_version = version.intValue;

        version = nil;

        n = read_file(meta_path("apk-version"), buf, sizeof(buf));
        if (n >= 0) {
            NSString *version = [[NSString alloc] initWithBytesNoCopy:buf length:n encoding:NSUTF8StringEncoding freeWhenDone:NO];
            version = [version stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
            fs_shellix_apk_version = version.intValue;
        }

        FsInstallSshConfig();
        FsInstallCommands();
        FsInstallColor();

        // If no newer value for CURRENT_APK_VERSION, do silent update.
        if (fs_shellix_apk_version >= CURRENT_APK_VERSION)
            FsUpdateRepositories();

        if (currentVersion.intValue > fs_shellix_version) {
            fs_shellix_version = currentVersion.intValue;
            write_file(meta_path("version"), currentVersionFile.UTF8String, [currentVersionFile lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
        }
    }
}

bool FsIsManaged(void) {
    return fs_shellix_version != 0;
}

bool FsNeedsRepositoryUpdate(void) {
    return FsIsManaged() && fs_shellix_apk_version < CURRENT_APK_VERSION;
}

static NSString *const kRepositoriesPath = @"/etc/apk/repositories";
// What Shellix last wrote to it, to find out if it's been changed
#define kSavedRepositoriesPath @(meta_path("repositories"))

// Returns nil if there's no file. Sets failed if there is one, but it can't be read.
static NSString *read_text(NSString *path, BOOL *failed) {
    NSMutableData *data = [NSMutableData dataWithLength:1 << 16];
    ssize_t n = read_file(path.UTF8String, data.mutableBytes, data.length);
    *failed = NO;
    if (n == _ENOENT)
        return nil;
    NSString *text = nil;
    if (n >= 0)
        text = [[NSString alloc] initWithBytes:data.bytes length:n encoding:NSUTF8StringEncoding];
    *failed = text == nil;
    return text;
}
static BOOL write_text(NSString *path, NSString *text) {
    return write_file(path.UTF8String, text.UTF8String, [text lengthOfBytesUsingEncoding:NSUTF8StringEncoding]) >= 0;
}

static NSString *default_repositories(void) {
    NSURL *url = [NSBundle.mainBundle URLForResource:@"repositories" withExtension:@"txt"];
    NSString *repositories = url == nil ? nil : [NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:nil];
    if (repositories == nil)
        return nil;
    return [@"# These are the default repositories. You can change this file, and Shellix will keep\n"
            @"# your changes. To go back to the default, use Reset Repositories in the settings.\n" stringByAppendingString:repositories];
}

// The lines that aren't empty or comments
static NSArray<NSString *> *repository_lines(NSString *text) {
    NSMutableArray<NSString *> *lines = [NSMutableArray new];
    for (NSString *line in [text componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]) {
        NSString *trimmed = [line stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if (trimmed.length != 0 && ![trimmed hasPrefix:@"#"])
            [lines addObject:trimmed];
    }
    return lines;
}

// 32500 is v3.25
static NSString *alpine_version_path(int version) {
    return [NSString stringWithFormat:@"/v%d.%d/", version / 10000, version / 100 % 100];
}

void FsUpdateOnlyRepositoriesFile(void) {
    NSString *defaults = default_repositories();
    BOOL failed, savedFailed;
    NSString *contents = read_text(kRepositoriesPath, &failed);
    NSString *saved = read_text(kSavedRepositoriesPath, &savedFailed);
    if (defaults == nil || failed)
        return;
    // Older versions didn't save it, but always replaced it when the app started
    if (contents != nil && ![repository_lines(contents) isEqual:repository_lines(saved ?: defaults)]) {
        // Someone changed it, so only switch to the new version of Alpine when upgrading
        if (fs_shellix_apk_version > 0 && fs_shellix_apk_version < CURRENT_APK_VERSION) {
            NSString *upgraded = [contents stringByReplacingOccurrencesOfString:alpine_version_path(fs_shellix_apk_version)
                                                                    withString:alpine_version_path(CURRENT_APK_VERSION)];
            if (![upgraded isEqualToString:contents])
                write_text(kRepositoriesPath, upgraded);
        }
        return;
    }
    if (![defaults isEqualToString:contents] && !write_text(kRepositoriesPath, defaults))
        return;
    if (![defaults isEqualToString:saved])
        write_text(kSavedRepositoriesPath, defaults);
}

BOOL FsResetRepositories(void) {
    NSString *defaults = default_repositories();
    if (defaults == nil)
        return NO;
    BOOL failed;
    NSString *contents = read_text(kRepositoriesPath, &failed);
    if (contents != nil && ![repository_lines(contents) isEqual:repository_lines(defaults)])
        write_text([kRepositoriesPath stringByAppendingString:@".old"], contents);
    return write_text(kRepositoriesPath, defaults) && write_text(kSavedRepositoriesPath, defaults);
}

void FsUpdateRepositories(void) {
    FsUpdateOnlyRepositoriesFile();
    fs_shellix_apk_version = CURRENT_APK_VERSION;
    NSString *currentVersionFile = [NSString stringWithFormat:@"%d\n", fs_shellix_apk_version];
    write_file(meta_path("apk-version"), currentVersionFile.UTF8String, [currentVersionFile lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
    remove_directory(meta_path("apk"));
    dispatch_async(dispatch_get_main_queue(), ^{
        [NSNotificationCenter.defaultCenter postNotificationName:FsUpdatedNotification object:nil];
    });
}

NSString *const FsUpdatedNotification = @"FsUpdatedNotification";
