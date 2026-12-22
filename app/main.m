//
//  main.m
//  Shellix
//
//  Created by Theodore Dubois on 10/17/17.
//

#import <UIKit/UIKit.h>
#import "AppDelegate.h"
#import "ExceptionExfiltrator.h"
#include <signal.h>
#include "asbestos/asbestos.h"

// A fault in the code that runs a program becomes that program's segmentation
// fault (asbestos_recover_host_fault). Anything else is a real crash: the
// default action is put back and the fault happens again when the handler
// returns, so iOS still writes its crash report.
static void host_fault_handler(int sig, siginfo_t *info, void *ctx) {
    if (asbestos_recover_host_fault(sig, info, ctx))
        return;
    signal(sig, SIG_DFL);
}

int main(int argc, char * argv[]) {
    NSSetUncaughtExceptionHandler(ShellixExceptionHandler);
    struct sigaction sa = {0};
    sa.sa_sigaction = host_fault_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
    }
}
