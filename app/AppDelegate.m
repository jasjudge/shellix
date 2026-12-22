//
//  AppDelegate.m
//  Shellix
//
//  Created by Theodore Dubois on 10/17/17.
//

#include <resolv.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netdb.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import "AboutViewController.h"
#import "AppDelegate.h"
#import "AppGroup.h"
#import "CurrentRoot.h"
#import "ExceptionExfiltrator.h"
#import "iOSFS.h"
#import "SceneDelegate.h"
#import "PasteboardDevice.h"
#import "NSObject+SaneKVO.h"
#import "Roots.h"
#import "KeepAlive.h"
#import "Share.h"
#import "DebugReport.h"
#import "TerminalViewController.h"
#import "UserPreferences.h"
#import "UIApplication+OpenURL.h"
#include "kernel/init.h"
#include "kernel/calls.h"
#include "kernel/mm.h"
#import <mach/mach.h>
#import <os/proc.h>
#import <MetricKit/MetricKit.h>
#include <stdatomic.h>
#include <sys/utsname.h>
#include "kernel/flightlog.h"
#include "fs/fake-db.h"
#include "fs/dyndev.h"
#include "fs/videoenc.h"
#include "fs/devices.h"
#include "fs/path.h"


@interface AppDelegate () <MXMetricManagerSubscriber>

@property SCNetworkReachabilityRef reachability;

@end

static void ios_handle_exit(struct task *task, int code) {
    // we are interested in init and in children of init
    // this is called with pids_lock as an implementation side effect, please do not cite as an example of good API design
    if (task->parent != NULL && task->parent->parent != NULL)
        return;
    // pid should be saved now since task would be freed
    pid_t pid = task->pid;
    dispatch_async(dispatch_get_main_queue(), ^{
        [[NSNotificationCenter defaultCenter] postNotificationName:ProcessExitedNotification
                                                            object:nil
                                                          userInfo:@{@"pid": @(pid),
                                                                     @"code": @(code)}];
    });
}

static void ios_handle_die(const char *msg) {
    flightlog("Shellix stopped itself: %s", msg);
    NSString *message = [NSString stringWithFormat:@"%s: %s", __func__, msg];
    ShellixExceptionHandler([[NSException alloc] initWithName:NSGenericException reason:message userInfo:nil]);
}

static int bootError;

// Feed the kernel's memory governor the two numbers
// jetsam actually operates on: the app's physical footprint and its remaining
// allowance. `limit = phys_footprint + os_proc_available_memory()` is the live
// per-app jetsam line, so there is no hardcoded per-device table and no
// boot-time snapshot that goes stale.
//
// Without this feed shellix_footprint_mode() stays false and admission falls back
// to the fixed ANON_MMAP_LIMIT_PAGES ledger, which is not device-derived --
// V8's ~5x128MB startup cage commit then hits that ceiling regardless of how
// much memory the device actually has. The kernel side owns the state machine
// (BRAKE below 10% headroom, release above 15%, critical pressure forces it,
// and a feed older than 2s fails closed); this just reports the truth.
// For kernel/flightlog.c: what the app is doing, when it's worth saying
static atomic_bool appInBackground;
static const char *app_state(void) {
    return atomic_load(&appInBackground) ? "in the background" : NULL;
}

// `event`: something iOS said about memory, logged right away
static void shellix_memory_governor_tick(bool pressureCritical, const char *event) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    uint64_t footprint = 0;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS)
        footprint = info.phys_footprint;
    uint64_t avail = (uint64_t) os_proc_available_memory();
    if (footprint != 0 && avail != 0) // else the kernel's staleness rule handles a dead feed
        shellix_set_memory_status(footprint + avail, avail, pressureCritical);
    shellix_oom_check();
    if (footprint == 0)
        return;
    // avail is 0 when iOS doesn't say (the simulator): logged without a limit
    if (event != NULL)
        flightlog_sample(footprint, avail, event, app_state());
    else
        flightlog_tick(footprint, avail, app_state());
}

static void shellix_memory_governor_start(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
        // 250ms cadence: guest dirtying is bounded by emulation speed, so the
        // per-tick overshoot stays small against a 10%-of-limit brake margin.
        static dispatch_source_t timer;
        timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW,
                                  250 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(timer, ^{ shellix_memory_governor_tick(false, NULL); });
        dispatch_resume(timer);
        // OS pressure events arrive faster than any poll -- treat CRITICAL as
        // an immediate brake regardless of our own arithmetic.
        static dispatch_source_t pressure;
        pressure = dispatch_source_create(DISPATCH_SOURCE_TYPE_MEMORYPRESSURE, 0,
                                          DISPATCH_MEMORYPRESSURE_WARN | DISPATCH_MEMORYPRESSURE_CRITICAL,
                                          q);
        dispatch_source_set_event_handler(pressure, ^{
            bool critical = (dispatch_source_get_data(pressure) & DISPATCH_MEMORYPRESSURE_CRITICAL) != 0;
            shellix_memory_governor_tick(critical, critical ? "iOS says memory is critical" : "iOS memory warning");
        });
        dispatch_resume(pressure);
    });
    // Synchronous first feed so footprint mode is active before the first
    // guest process ever runs.
    shellix_memory_governor_tick(false, "at start");
}

// Install the legacy ledger cap from the device's
// real allowance. This stays as the fallback regime for the case where the
// governor can never measure (footprint mode never activates); once the first
// governor feed lands this stops being the admission control and only keeps
// counting for meminfo/diagnostics.
//
// Divide by the HOST page size, not the guest 4KB one: the counter is in guest
// pages but each committed guest page occupies a whole host page, so
// converting a host-byte budget with 4096 authorises 4x what was intended.
static void shellix_install_anon_cap(void) {
    size_t avail = os_proc_available_memory();
    size_t hostPage = (size_t) getpagesize();
    if (avail == 0 || hostPage == 0) {
        NSLog(@"Shellix: os_proc_available_memory unavailable -- keeping default anon cap");
        return;
    }
    static const double kGuestMemoryShare = 0.8;
    long pages = (long)((double) avail * kGuestMemoryShare / (double) hostPage);
    shellix_set_anon_page_limit(pages);
    extern _Atomic long anon_page_limit;
    long effective = atomic_load(&anon_page_limit);
    double capMB = (double) effective * (double) hostPage / (1024 * 1024);
    NSLog(@"Shellix: guest anon cap = %.0f MB host (%ld guest pages, host page %zuKB, "
          @"share %.0f%%, available %.0f MB)",
          capMB, effective, hostPage / 1024, kGuestMemoryShare * 100.0,
          (double) avail / (1024 * 1024));
}

@implementation AppDelegate

- (int)boot {
    // Both of these have to happen before the first program runs
    shellix_install_anon_cap();
    shellix_memory_governor_start();

    NSURL *root = [Roots.instance rootUrl:Roots.instance.defaultRoot];

    int err = mount_root(&fakefs, [root URLByAppendingPathComponent:@"data"].fileSystemRepresentation);
    if (err < 0)
        return err;

    fs_register(&iosfs);
    fs_register(&iosfs_unsafe);

    // need to do this first so that we can have a valid current for the generic_mknod calls
    err = become_first_process();
    if (err < 0)
        return err;

    FsInitialize();

    create_some_device_nodes();
    
    // Permissions on / have been broken for a while, let's fix them
    generic_setattrat(AT_PWD, "/", (struct attr) {.type = attr_mode, .mode = 0755}, false);
    
    // Register clipboard device driver and create device node for it
    err = dyn_dev_register(&clipboard_dev, DEV_CHAR, DYN_DEV_MAJOR, DEV_CLIPBOARD_MINOR);
    if (err != 0) {
        return err;
    }
    generic_mknodat(AT_PWD, "/dev/clipboard", S_IFCHR|0666, dev_make(DYN_DEV_MAJOR, DEV_CLIPBOARD_MINOR));
    
    // Older versions had a device for this
    struct statbuf statbuf;
    if (generic_statat(AT_PWD, "/dev/location", &statbuf, false) == 0 && S_ISCHR(statbuf.mode) && statbuf.rdev == dev_make(DYN_DEV_MAJOR, DEV_OLD_LOCATION_MINOR))
        generic_unlinkat(AT_PWD, "/dev/location");

    err = videoenc_init();
    if (err != 0)
        return err;

    do_mount(&procfs, "proc", "/proc", "", 0);
    do_mount(&sysfs, "sysfs", "/sys", "", 0);
    do_mount(&devptsfs, "devpts", "/dev/pts", "", 0);

    iosfs_init(); // let it mount any filesystems from user defaults

    [self configureDns];
    
    exit_hook = ios_handle_exit;
    die_handler = ios_handle_die;
#if !TARGET_OS_SIMULATOR
    NSString *sockTmp = [NSTemporaryDirectory() stringByAppendingString:@"s"];
    sock_tmp_prefix = strdup(sockTmp.UTF8String);
#endif
    
    tty_drivers[TTY_CONSOLE_MAJOR] = &ios_console_driver;
    set_console_device(TTY_CONSOLE_MAJOR, 1);
    err = create_stdio("/dev/console", TTY_CONSOLE_MAJOR, 1);
    if (err < 0)
        return err;
    
    NSArray<NSString *> *command;
    command = UserPreferences.shared.bootCommand;
    NSLog(@"%@", command);
    char argv[4096];
    [Terminal convertCommand:command toArgs:argv limitSize:sizeof(argv)];
    const char *envp = "TERM=xterm-256color\0";
    err = do_execve(command[0].UTF8String, command.count, argv, envp);
    if (err < 0)
        return err;
    task_start(current);

    
    return 0;
}


- (void)configureDns {
    struct __res_state res;
    if (EXIT_SUCCESS != res_ninit(&res)) {
        NSLog(@"failed to get the DNS servers");
        return;
    }
    NSMutableString *resolvConf = [NSMutableString new];
    if (res.dnsrch[0] != NULL) {
        [resolvConf appendString:@"search"];
        for (int i = 0; res.dnsrch[i] != NULL; i++) {
            [resolvConf appendFormat:@" %s", res.dnsrch[i]];
        }
        [resolvConf appendString:@"\n"];
    }
    union res_sockaddr_union servers[NI_MAXSERV];
    int serversFound = res_getservers(&res, servers, NI_MAXSERV);
    char address[NI_MAXHOST];
    for (int i = 0; i < serversFound; i ++) {
        union res_sockaddr_union s = servers[i];
        if (s.sin.sin_len == 0)
            continue;
        getnameinfo((struct sockaddr *) &s.sin, s.sin.sin_len,
                    address, sizeof(address),
                    NULL, 0, NI_NUMERICHOST);
        [resolvConf appendFormat:@"nameserver %s\n", address];
    }
    
    current = pid_get_task(1);
    struct fd *fd = generic_open("/etc/resolv.conf", O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0666);
    if (!IS_ERR(fd)) {
        fd->ops->write(fd, resolvConf.UTF8String, [resolvConf lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
        fd_close(fd);
    }
}

+ (int)bootError {
    return bootError;
}

- (BOOL)application:(UIApplication *)application willFinishLaunchingWithOptions:(NSDictionary<UIApplicationLaunchOptionsKey,id> *)launchOptions {
    [self startLog]; // first, so that starting up is in it too
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    if ([defaults boolForKey:@"hail mary"]) {
        [defaults removeObjectForKey:kPreferenceBootCommandKey];
        [defaults removeObjectForKey:kPreferenceLaunchCommandKey];
        [defaults setBool:NO forKey:@"hail mary"];
    }
    if ([NSUserDefaults.standardUserDefaults boolForKey:@"recovery"])
        return YES;

    bootError = [self boot];


    return YES;
}

void NetworkReachabilityCallback(SCNetworkReachabilityRef target, SCNetworkReachabilityFlags flags, void *info) {
    AppDelegate *self = (__bridge AppDelegate *) info;
    [self configureDns];
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
    // get the network permissions popup to appear on chinese devices
    [[NSURLSession.sharedSession dataTaskWithURL:[NSURL URLWithString:@"http://captive.apple.com"]] resume];

    if ([NSUserDefaults.standardUserDefaults boolForKey:@"FASTLANE_SNAPSHOT"])
        [UIView setAnimationsEnabled:NO];

    NSString *shellixVersion = [NSString stringWithFormat:@"Shellix %@ (%@)",
                         [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                         [NSBundle.mainBundle objectForInfoDictionaryKey:(NSString *) kCFBundleVersionKey]];
    extern const char *proc_shellix_version;
    proc_shellix_version = strdup(shellixVersion.UTF8String);
    extern const char *uname_version;
    // So that programs can find out which version of iOS this is
    uname_version = strdup([NSString stringWithFormat:@"%@ %@ %@", shellixVersion, UIDevice.currentDevice.systemName, UIDevice.currentDevice.systemVersion].UTF8String);
    KeepAliveInstall();
    ShareInstall();
    ClipboardInstall();
    DebugReportInstall();
    // this defaults key is set when taking app store screenshots
    extern const char *uname_hostname_override;
    NSString *hostnameOverride = UserPreferences.shared._hostnameOverride;
    if (@available(iOS 16.0, *)) { // Hostname obfuscation is in effect
        hostnameOverride = hostnameOverride ? hostnameOverride : UserPreferences.shared.hostnameOverride;
    }
    if (hostnameOverride) {
        uname_hostname_override = strdup(hostnameOverride.UTF8String);
    }
    
    [UserPreferences.shared observe:@[@"shouldDisableDimming"] options:NSKeyValueObservingOptionInitial
                              owner:self usingBlock:^(typeof(self) self) {
        dispatch_async(dispatch_get_main_queue(), ^{
            UIApplication.sharedApplication.idleTimerDisabled = UserPreferences.shared.shouldDisableDimming;
        });
    }];
    
    // This code is IPv4 and IPv6 aware: see https://developer.apple.com/library/archive/samplecode/Reachability/Listings/ReadMe_md.html
    struct sockaddr_in address = {
        .sin_len = sizeof(address),
        .sin_family = AF_INET,
    };
    self.reachability = SCNetworkReachabilityCreateWithAddress(kCFAllocatorDefault, (struct sockaddr *) &address);
    SCNetworkReachabilityContext context = {
        .info = (__bridge void *) self,
    };
    SCNetworkReachabilitySetCallback(self.reachability, NetworkReachabilityCallback, &context);
    SCNetworkReachabilityScheduleWithRunLoop(self.reachability, CFRunLoopGetMain(), kCFRunLoopCommonModes);

    if (self.window != nil) {
        // For iOS <13, where the app delegate owns the window instead of the scene
        if ([NSUserDefaults.standardUserDefaults boolForKey:@"recovery"]) {
            UINavigationController *vc = [[UIStoryboard storyboardWithName:@"About" bundle:nil] instantiateInitialViewController];
            AboutViewController *avc = (AboutViewController *) vc.topViewController;
            avc.recoveryMode = YES;
            self.window.rootViewController = vc;
            return YES;
        }
        TerminalViewController *vc = (TerminalViewController *) self.window.rootViewController;
        currentTerminalViewController = vc;
        [vc startNewSession];
    }
    return YES;
}

- (void)application:(UIApplication *)application didDiscardSceneSessions:(NSSet<UISceneSession *> *)sceneSessions API_AVAILABLE(ios(13.0)) {
    for (UISceneSession *sceneSession in sceneSessions) {
        flightlog("window %s: closed (its session ends)", sceneSession.persistentIdentifier.length >= 8 ?
                  [sceneSession.persistentIdentifier substringToIndex:8].UTF8String : "?");
        NSString *terminalUUID = sceneSession.stateRestorationActivity.userInfo[@"TerminalUUID"];
        [[Terminal terminalWithUUID:[[NSUUID alloc] initWithUUIDString:terminalUUID]] destroy];
    }
}

- (void)dealloc {
    if (self.reachability != NULL) {
        SCNetworkReachabilityUnscheduleFromRunLoop(self.reachability, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        CFRelease(self.reachability);
    }
}

#pragma mark - Log kept after a crash (kernel/flightlog.c)

- (void)startLog {
    struct utsname u;
    uname(&u);
    NSString *version = [NSString stringWithFormat:@"Shellix %@ (%@), %@ %@, %s",
                         [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"],
                         [NSBundle.mainBundle objectForInfoDictionaryKey:(NSString *) kCFBundleVersionKey],
                         UIDevice.currentDevice.systemName, UIDevice.currentDevice.systemVersion, u.machine];
    flightlog_open([ContainerURL() URLByAppendingPathComponent:@"Logs"].fileSystemRepresentation, version.UTF8String);

    NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
    [center addObserverForName:UIApplicationDidEnterBackgroundNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        atomic_store(&appInBackground, true);
        fake_db_set_background(true);
        flightlog("app: went to the background");
    }];
    [center addObserverForName:UIApplicationWillEnterForegroundNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        atomic_store(&appInBackground, false);
        fake_db_set_background(false);
        flightlog("app: back on screen");
    }];
    [center addObserverForName:UIApplicationDidReceiveMemoryWarningNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        flightlog("app: iOS memory warning");
    }];
    [center addObserverForName:UIApplicationProtectedDataWillBecomeUnavailable object:nil queue:nil usingBlock:^(NSNotification *note) {
        flightlog("app: the device is being locked");
    }];
    [center addObserverForName:UIApplicationProtectedDataDidBecomeAvailable object:nil queue:nil usingBlock:^(NSNotification *note) {
        flightlog("app: the device was unlocked");
    }];
    [center addObserverForName:UIApplicationWillTerminateNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        flightlog("=== stop: iOS closed Shellix");
    }];
    [center addObserverForName:NSProcessInfoThermalStateDidChangeNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        static const char *names[] = {"normal", "fair", "serious", "critical"};
        NSProcessInfoThermalState state = NSProcessInfo.processInfo.thermalState;
        flightlog("app: the device's temperature is %s", state < 4 ? names[state] : "unknown");
    }];

    // iOS's own reports: why the app ended (out of memory, crashed, frozen...),
    // and crash reports, given to the app at a later start
    [MXMetricManager.sharedManager addSubscriber:self];
}

static NSURL *logsFolder(void) {
    return [ContainerURL() URLByAppendingPathComponent:@"Logs"];
}

static void saveReport(NSData *json, NSString *kind) {
    NSDateFormatter *format = [NSDateFormatter new];
    format.dateFormat = @"yyyy-MM-dd_HHmmss";
    format.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    NSString *name = [NSString stringWithFormat:@"ios-%@-%@.json", kind, [format stringFromDate:NSDate.date]];
    [json writeToURL:[logsFolder() URLByAppendingPathComponent:name] atomically:YES];
    flightlog("iOS gave a %s report, saved as %s", kind.UTF8String, name.UTF8String);
}

- (void)didReceiveMetricPayloads:(NSArray<MXMetricPayload *> *)payloads {
    for (MXMetricPayload *payload in payloads) {
        saveReport(payload.JSONRepresentation, @"metrics");
        MXAppExitMetric *exits = payload.applicationExitMetrics;
        if (exits == nil)
            continue;
        MXForegroundExitData *fg = exits.foregroundExitData;
        MXBackgroundExitData *bg = exits.backgroundExitData;
        flightlog("iOS: how Shellix ended, %s to %s. On screen: %lu normally, %lu out of memory, %lu crashed (%lu bad access, %lu illegal instruction), %lu frozen. "
                  "In the background: %lu normally, %lu out of memory, %lu for other apps' memory, %lu crashed (%lu bad access, %lu illegal instruction), %lu frozen, %lu too much CPU, %lu holding a file lock, %lu background task too long",
                  payload.timeStampBegin.description.UTF8String, payload.timeStampEnd.description.UTF8String,
                  (unsigned long) fg.cumulativeNormalAppExitCount, (unsigned long) fg.cumulativeMemoryResourceLimitExitCount,
                  (unsigned long) fg.cumulativeAbnormalExitCount, (unsigned long) fg.cumulativeBadAccessExitCount,
                  (unsigned long) fg.cumulativeIllegalInstructionExitCount, (unsigned long) fg.cumulativeAppWatchdogExitCount,
                  (unsigned long) bg.cumulativeNormalAppExitCount, (unsigned long) bg.cumulativeMemoryResourceLimitExitCount,
                  (unsigned long) bg.cumulativeMemoryPressureExitCount, (unsigned long) bg.cumulativeAbnormalExitCount,
                  (unsigned long) bg.cumulativeBadAccessExitCount, (unsigned long) bg.cumulativeIllegalInstructionExitCount,
                  (unsigned long) bg.cumulativeAppWatchdogExitCount, (unsigned long) bg.cumulativeCPUResourceLimitExitCount,
                  (unsigned long) bg.cumulativeSuspendedWithLockedFileExitCount,
                  (unsigned long) bg.cumulativeBackgroundTaskAssertionTimeoutExitCount);
    }
}

- (void)didReceiveDiagnosticPayloads:(NSArray<MXDiagnosticPayload *> *)payloads {
    for (MXDiagnosticPayload *payload in payloads) {
        saveReport(payload.JSONRepresentation, @"diagnostics");
        for (MXCrashDiagnostic *crash in payload.crashDiagnostics)
            flightlog("iOS crash report: build %s, exception %s, signal %s, %s",
                      crash.metaData.applicationBuildVersion.UTF8String, crash.exceptionType.description.UTF8String,
                      crash.signal.description.UTF8String, crash.terminationReason.UTF8String ?: "");
        for (MXHangDiagnostic *hang in payload.hangDiagnostics)
            flightlog("iOS: Shellix froze for %s", hang.hangDuration.description.UTF8String);
        for (MXCPUExceptionDiagnostic *cpu in payload.cpuExceptionDiagnostics)
            flightlog("iOS: too much CPU, %s in %s", cpu.totalCPUTime.description.UTF8String, cpu.totalSampledTime.description.UTF8String);
        for (MXDiskWriteExceptionDiagnostic *disk in payload.diskWriteExceptionDiagnostics)
            flightlog("iOS: too many disk writes, %s", disk.totalWritesCaused.description.UTF8String);
    }
}

@end

NSString *const ProcessExitedNotification = @"ProcessExitedNotification";
