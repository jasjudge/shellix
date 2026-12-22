//
//  UpgradeRootViewController.m
//  Shellix
//
//  Created by Theodore Dubois on 11/27/21.
//

#import "UpgradeRootViewController.h"
#import "AppDelegate.h"
#import "TerminalView.h"
#import "CurrentRoot.h"
#include "kernel/calls.h"
#include "kernel/init.h"
#include "fs/devices.h"

@interface UpgradeRootViewController ()

@property (weak, nonatomic) IBOutlet TerminalView *terminalView;
@property (weak, nonatomic) IBOutlet UIBarButtonItem *upgradeButton;
@property (nonatomic) Terminal *terminal;
@property (nonatomic) struct tty *tty;
@property (nonatomic) int upgradePid;

@end

@implementation UpgradeRootViewController

- (void)viewDidLoad {
    [super viewDidLoad];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(processExited:) name:ProcessExitedNotification object:nil];

    lock(&pids_lock);
    current = pid_get_task(1); // assumes init (pid 1) is still running
    unlock(&pids_lock);
    self.terminal = [Terminal createPseudoTerminal:&self->_tty];
    current = NULL;
    
    self.terminalView.terminal = self.terminal;
    self.upgradeButton.enabled = NO;
    if (self.packages != nil) {
        self.navigationItem.title = @"Install Programs";
        self.upgradeButton.enabled = YES;
        // Keep the lines short, because they get cut off if the terminal gets narrower
        [self printToTerminal:@"# apk add \\\n    %@", [self.packages componentsJoinedByString:@" \\\n    "]];
    } else if (FsNeedsRepositoryUpdate()) {
        self.upgradeButton.enabled = YES;
        [self printToTerminal:@"# /sbin/apk upgrade"];
    } else {
        [self showAlertWithTitle:@"Already up to date" message:@"There's nothing to upgrade."];
    }
}

- (NSArray<NSString *> *)command {
    if (self.packages != nil)
        // -U gets the latest list of packages first, like apk update. --upgrade is for the ones that are already installed.
        return [@[@"/sbin/apk", @"add", @"-U", @"--upgrade"] arrayByAddingObjectsFromArray:self.packages];
    return @[@"/sbin/apk", @"upgrade"];
}

- (void)printToTerminal:(NSString *)message, ... {
    va_list args;
    va_start(args, message);
    message = [[NSString alloc] initWithFormat:message arguments:args];
    message = [message stringByReplacingOccurrencesOfString:@"\n" withString:@"\r\n"];
    [self.terminal sendOutput:message.UTF8String length:(int)[message lengthOfBytesUsingEncoding:NSUTF8StringEncoding]];
}

- (void)showAlertWithTitle:(NSString *)title message:(NSString *)message, ... {
    va_list args;
    va_start(args, message);
    message = [[NSString alloc] initWithFormat:message arguments:args];
    UIAlertController *alert = [UIAlertController alertControllerWithTitle:title message:message preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self presentViewController:alert animated:YES completion:nil];
}

- (void)processExited:(NSNotification *)notif {
    int pid = [notif.userInfo[@"pid"] intValue];
    if (pid != self.upgradePid)
        return;
    self.upgradePid = 0;
    [self setDismissable:YES];
    int code = [notif.userInfo[@"code"] intValue];
    [self printToTerminal:@"\n"];
    if (self.packages != nil) {
        if (code != 0)
            [self printToTerminal:@"Couldn't install everything. Check your internet connection and the messages above, then try again.\n"];
        else
            [self printToTerminal:@"Done! You can use the programs now.\n"];
    } else if (code != 0) {
        [self printToTerminal:@"Upgrade failed with exit status %d.\nIf you added repositories, one of them might be offline. Use Reset Repositories in the settings, then try again.\nIf that doesn't help, please send a bug report.\n", code];
    } else {
        lock(&pids_lock);
        current = pid_get_task(1); // assumes init (pid 1) is still running
        unlock(&pids_lock);
        FsUpdateRepositories();
        current = NULL;
        [self printToTerminal:@"Upgrade complete!\nIf anything that was working before stops working, please send a bug report.\n"];
    }
    [self.terminal destroy];
    self.terminal = nil;
}

- (int)startUpgrade {
    if (self.upgradePid != 0)
        return _EEXIST;
    int err = become_new_init_child();
    if (err < 0)
        return err;
    if (self.packages == nil)
        FsUpdateOnlyRepositoriesFile();
    NSString *stdioFile = [NSString stringWithFormat:@"/dev/pts/%d", self.tty->num];
    err = create_stdio(stdioFile.fileSystemRepresentation, TTY_PSEUDO_SLAVE_MAJOR, self.tty->num);
    if (err < 0)
        return err;
    NSArray<NSString *> *command = self.command;
    char argv[4096];
    [Terminal convertCommand:command toArgs:argv limitSize:sizeof(argv)];
    err = do_execve(command[0].UTF8String, command.count, argv, "TERM=xterm-256color\0PATH=/usr/sbin:/usr/bin:/sbin:/bin\0");
    if (err < 0)
        return err;
    self.upgradePid = current->pid;
    task_start(current);
    current = NULL;
    return 0;
}

- (IBAction)upgrade:(id)sender {
    self.upgradeButton.enabled = NO;
    [self setDismissable:NO];
    [self printToTerminal:@"\n"];
    int err = [self startUpgrade];
    if (err < 0) {
        [self setDismissable:YES];
        [self showAlertWithTitle:self.packages != nil ? @"Failed to start installing" : @"Failed to start upgrade" message:@"error %d", err];
    }
}

- (void)setDismissable:(BOOL)dismissable {
    [self.navigationItem setHidesBackButton:!dismissable animated:YES];
    self.navigationController.interactivePopGestureRecognizer.enabled = dismissable;
    if (@available(iOS 13, *)) {
        self.modalInPresentation = !dismissable;
    }
}

- (void)dealloc {
    [self.terminal destroy];
    if (self.tty != NULL)
        tty_release(self.tty);
}

@end
