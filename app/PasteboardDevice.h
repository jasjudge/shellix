// Pasteboard is implementation of /dev/clipboard device
extern struct dev_ops clipboard_dev;
// Sets up /proc/ish/clipboard and /proc/ish/clipboard.png
void ClipboardInstall(void);
