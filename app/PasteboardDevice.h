#import <Foundation/Foundation.h>
#include "misc.h"

// Pasteboard is implementation of /dev/clipboard device
extern struct dev_ops clipboard_dev;
// Sets up /proc/shellix/clipboard and /proc/shellix/clipboard.png and so on
void ClipboardInstall(void);
// The path of a file that shows the picture or PDF on the clipboard, like /root/clipboard.png. It's a link in this user's
// home folder to a file in /proc/shellix, so nothing is saved. Returns nil if there's no such thing on the clipboard.
NSString *ClipboardFilePath(uid_t_ uid);
