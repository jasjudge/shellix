# Privacy policy

Last updated: December 8, 2026

**Shellix doesn't collect any data about you.** There are no accounts, ads, analytics, or tracking, and the developer doesn't have a server that the app connects to.

## What stays on your device

Your files, settings, installed programs, and SSH keys are stored on your device. If you have device backups turned on, they might be included in those. Deleting the app deletes them from the device.

## What connects to the internet

- **When it starts**, the app connects to `captive.apple.com`, which belongs to Apple. In some countries, iOS only asks for permission to use the network after an app has tried to connect to something. The response isn't used.
- **When you install or update programs**, they're downloaded from Alpine Linux's servers (`dl-cdn.alpinelinux.org`), or from other repositories if you add them. Like any server, they can see your IP address and what you download.
- **Programs that you run** can connect to anything on the internet or your local network. What they send depends on the program and what you do with it, and it isn't sent to the developer of Shellix.

## Permissions

Shellix doesn't use your location, camera, microphone, contacts, or photo library.

- **Local network** is used when programs connect to other devices on your network.
- **The clipboard** is used when you copy or paste, or when a program in Shellix reads or writes it.
- **Files and folders from other apps** can only be used after you choose them.

## TestFlight and the App Store

If you use a beta version from TestFlight, Apple shares crash reports, usage information like the number of sessions, and any feedback you send with the developer. If you were invited by email, that includes your name and email address. For versions from the App Store, crash reports are only shared if you allow it in the Settings app. This information is only used to fix problems in Shellix. See [Apple's privacy policy](https://www.apple.com/legal/privacy/) for what Apple does with it.

## Test reports

TestFlight versions of Shellix have Settings → Debug Report, which sends the results of the `shellix-test` command by email. The app only opens an email with the file attached; it's sent only if you send it, from your own email account. The results have the Shellix and iOS versions, the model code of the device (like `iPhone19,4`), and the test results, and no personal information.

## Reporting bugs

Issues on GitHub are public. Please don't include passwords, keys, or other private information.

## Changes and questions

Changes to this policy will be published on this page, and [its history](https://github.com/jasjudge/shellix/commits/master/PRIVACY.md) shows what changed. If you have questions, please [open an issue](https://github.com/jasjudge/shellix/issues).
