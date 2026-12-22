#include <stddef.h>
#include <stdbool.h>
#include <sys/types.h>

struct user_default_key {
    char *name;
    char *underlying_name;
};

extern char **(*get_all_defaults_keys)(void);
extern char *(*get_friendly_name)(const char *name);
extern char *(*get_underlying_name)(const char *name);
extern bool (*get_user_default)(const char *name, char **buffer, size_t *size);
extern bool (*set_user_default)(const char *name, char *buffer, size_t size);
extern bool (*remove_user_default)(const char *name);
extern char *(*get_documents_directory)(void);
// For /proc/shellix/keepalive, set by the app (app/KeepAlive.m). Writing a number of seconds starts
// it, and writing "stop" stops it. Returns 0, -1 for something it doesn't understand, or -2
// when it isn't available.
extern int (*proc_shellix_keepalive_control)(const char *data, size_t size);
extern void (*proc_shellix_keepalive_describe)(char *buf, size_t size);
// For /proc/shellix/share, set by the app (app/Share.m). Writing file paths, one per line, copies the
// files to a new folder on the host and calls this with it, to show the share sheet. Returns 0,
// or -1 when the app isn't on screen. The app deletes the folder when the sheet closes.
extern int (*proc_shellix_share)(const char *host_dir);
// For /proc/shellix/open, set by the app (app/Share.m). Opens a link, if the app is on screen. Returns 0,
// or -1 if it isn't a link.
extern int (*proc_shellix_open)(const char *link);
// For /proc/shellix/clipboard, /proc/shellix/clipboard.png, .jpg and so on, set by the app (app/PasteboardDevice.m).
// has_image and has_text don't read the clipboard, so iOS doesn't ask the user. read_file reads a part of
// what's on the clipboard as this kind of file, and returns how much it read, or -1 if there's no such thing.
extern bool (*proc_shellix_clipboard_has_image)(void);
extern bool (*proc_shellix_clipboard_has_text)(void);
extern ssize_t (*proc_shellix_clipboard_read_file)(const char *extension, char *buf, size_t size, off_t off);
// For /proc/shellix/report, set by the app (app/DebugReport.m). Reading it gives the file name for a
// test report, like Shellix_1.0-824_iOS27.3_iPhone19,4_2026-12-10_2144.txt. Writing a report to it
// (the file name on the first line, then the report) hands it to the app, for Settings → Debug Report.
// Each write comes with its position in the file. Returns 0, or -1 if it couldn't be saved.
extern void (*proc_shellix_report_name)(char *buf, size_t size);
extern int (*proc_shellix_report_write)(const char *data, size_t size, off_t off);
