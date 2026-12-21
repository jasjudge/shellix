<p align="center">
<img src="docs/images/header.jpg" alt="Shellix">
</p>

# Shellix

A Linux terminal that runs on your iPhone or iPad. There's no server and no remote connection: programs run on the device, in a real [Alpine Linux](https://alpinelinux.org) system with its package manager.

It isn't on the App Store yet. For now, you can [join the TestFlight beta](#join-the-testflight-beta), or [build it yourself](#building-the-app).

<p align="center">
<img src="docs/images/iphone-1.jpg" width="24%" alt="A real Linux terminal">
<img src="docs/images/iphone-2.jpg" width="24%" alt="Install thousands of programs">
<img src="docs/images/iphone-3.jpg" width="24%" alt="Write code anywhere">
<img src="docs/images/iphone-4.jpg" width="24%" alt="Use the tools you know">
</p>

## Join the TestFlight beta

Shellix is in an open beta on [TestFlight](https://testflight.apple.com). Anyone can join:

1. Install [TestFlight](https://apps.apple.com/app/testflight/id899247664) from the App Store.
2. Open **[the Shellix beta link](https://testflight.apple.com/join/qGsHmyvF)** on your iPhone or iPad.
3. Tap **Accept**, then **Install**.

Shellix needs iOS 15 or later. Use **Send Beta Feedback** in TestFlight, or [open an issue](https://github.com/jasjudge/shellix/issues), to report problems.

## What it can do

- **Runs 64-bit ARM Linux programs.** The default system is Alpine 3.25. Python, Node.js, Go, GCC, Git, PostgreSQL, ffmpeg, and OpenSSH all work, and many more can be installed with `apk add`.
- **Uses the hardware.** Programs can use all of the device's cores, and the app asks iOS for a higher memory limit.
- **Speeds up common programs** with code that's compiled ahead of time, and commands like `sort`, `grep`, and `gzip` that are built into the app.
- **Encodes video in hardware** with the `hwencode` command.
- **Supports iPhone Duo.** The layout adapts when it's folded, unfolded, or propped up like a laptop, with the extra keys in the fold.
- **Remembers SSH keys** until the app is closed, if OpenSSH is installed.
- **Runs Claude Code**, Anthropic's coding tool, on the device itself, in build 842 or later. [Install it from this page](https://shellix-repo.jasjudge.com/#claude) (about 340 MB). It needs an internet connection and a Claude account. This is experimental: it can't read large pictures yet, and scrolling and typing can lag a little. Shellix isn't made or endorsed by Anthropic.

<p align="center">
<img src="docs/images/duo-mockup.jpg" width="80%" alt="Shellix on an iPhone Duo, propped up like a laptop">
</p>

<p align="center">
<img src="docs/images/ipad-1.jpg" width="32%" alt="Shellix on iPad">
<img src="docs/images/duo-folded-1.jpg" width="29%" alt="Shellix on a folded iPhone Duo">
<img src="docs/images/duo-laptop-1.jpg" width="29%" alt="Shellix on an iPhone Duo in laptop mode">
</p>

iOS doesn't let apps run code that they create themselves, so programs are slower than on a computer with the same processor. Programs that generate code while they're running, like Node.js, are affected the most.

## Getting started

Packages are installed with `apk`:

```
apk update
apk add python3 git
```

To use other repositories, edit `/etc/apk/repositories`. If one of them stops working, **Settings → Reset Repositories** goes back to the default, and keeps your version in `/etc/apk/repositories.old`.

**Settings → Filesystems** has two shortcuts:

- **Install Recommended Programs** installs or updates ffmpeg, Python, pip, nano, and OpenSSH.
- **Reset Filesystem** deletes *everything* in the filesystem that's mounted at `/` and starts over with a new one. Other filesystems aren't changed.

Some commands are specific to Shellix:

| Command | What it does |
|---|---|
| `la` | Short for `ls -a` |
| `keepalive 2h` | Keeps Shellix running in the background for 2 hours, for example for a server. iOS shows the time that's left and can still stop it early. Needs iOS 26 or later. `keepalive stop` stops it. |
| `share report.pdf` | Opens the share sheet with a file, to send it with AirDrop, Mail or Messages, or save it in the Files app. |
| `open https://example.com` | Opens a link in Safari, or in the app it belongs to. |
| `hwencode input.mp4 output.mp4` | Converts a video with the hardware encoder. Needs ffmpeg. Run it without arguments to see the options. |

Web pages can link to a command with `shellix://type?command=` followed by the command, URL-encoded. Shellix asks before typing it, and it only runs when you press Return.

To move the cursor, hold the space bar and drag in any direction. You can get to your files from the Files app.

## How it's different from iSH

| | iSH | Shellix |
|---|---|---|
| Programs | 32-bit x86 | 64-bit ARM |
| Running programs | Interpreter | Interpreter, plus precompiled code for common programs |
| Default system | Alpine for x86, with packages from iSH's servers | Alpine 3.25 for ARM64, with packages from Alpine's servers |

The ARM64 engine is based on [OpenMinis/ish-arm64](https://github.com/OpenMinis/ish-arm64), which is also a fork of iSH. Many instructions and system calls have been fixed since then.

Filesystems from iSH, or from versions of this fork that ran x86 programs, don't work in Shellix. **If there's one in the app, it gets deleted when the app starts.**

## How it works

- **The interpreter** (`asbestos`) turns each block of a program's code into a list of pointers to small pieces of assembly called gadgets. Each gadget does its work and jumps to the next one. The idea, and the original x86 version, are from iSH.
- **Precompiled code** (`app/precompiled.tar.xz`) is made on a Mac by running common programs with a JIT compiler and saving the code for the parts that run the most. It becomes part of the app, so nothing has to be compiled on the device. Programs or versions that it doesn't cover use the interpreter.
- **The kernel** (`kernel` and `fs`) implements Linux system calls on top of iOS.
- **Built-in commands** (`kernel/builtin.c`) take over for the versions in busybox, but only when they can do the same thing. Run `export SHELLIX_BUILTINS=0` to turn them off.

## Building the app

You need a Mac with Xcode, and:

- Python 3
- [Meson](https://mesonbuild.com) and Ninja (`brew install meson ninja`)
- Clang and LLD (`brew install llvm lld`)
- libarchive (`brew install libarchive`), for the command line tools

Use the iOS 27.1 SDK or later to get everything that's specific to iPhone Duo.

1. Clone the repository with its submodules:
   ```
   git clone --recurse-submodules https://github.com/jasjudge/shellix.git
   ```
2. In `app/Shellix.xcconfig`, change `ROOT_BUNDLE_IDENTIFIER` to something unique, and set `DEVELOPMENT_TEAM` to your team ID.
3. Open `Shellix.xcodeproj`, choose the Shellix scheme and your device, and click Run.

Or build it from the command line:

```
xcodebuild -project Shellix.xcodeproj -scheme Shellix -configuration Release -destination 'generic/platform=iOS' -allowProvisioningUpdates build
```

To make Bash, GCC, and a few other programs faster, add `SHELLIX_PRECOMPILED_GPL3=YES` to the end of that command. Don't use this for the App Store or TestFlight.

If Xcode complains about app groups, register `group.<your bundle identifier>` in your Apple developer account, and add it to the identifiers of both the app and its `FileProvider` extension.

## Building the command line version

This runs the same engine on a Mac, which is useful for testing. It has only been tested on Apple silicon.

```
meson setup build
ninja -C build
build/tools/fakefsify deps/rootfs/alpine-minirootfs-3.25.0-aarch64.tar.gz alpine
build/shellix -f alpine /bin/sh
```

Use `meson setup build -Djit=true` for a version that compiles code while it's running. That's a lot faster, but it doesn't work on iOS.

### Tests

- [`tests/insn`](tests/insn/README.md) compares instructions with the Mac's processor.
- `tests/syscalls` tests system calls. Compile and run these inside Shellix.
- `tests/builtin` compares the built-in commands with the ones in busybox. Run these scripts inside Shellix.
- [`tests/regress`](tests/regress/README.md) has tests from the ARM64 engine.

### Updating the precompiled code

`tools/precompile/precompile.py` makes the precompiled code, and `tools/precompile/train.sh` has the programs it's made from. This has to be done again after some changes to the engine. The comments at the top of `precompile.py` explain how.

### Logging

To log what programs are doing, set `SHELLIX_LOG` in `app/Shellix.xcconfig`, or run `meson configure -Dlog="<channels>"` in the build directory. The channels are separated by spaces:

- `strace`: the parameters and results of almost every system call
- `instr`: every instruction, which is very slow
- `verbose`: everything else

## Security

Shellix isn't a security boundary between the programs in it. It relies on iOS to keep the app separate from everything else on the device, so don't use it to isolate programs that you don't trust from your files in Shellix. See [SECURITY.md](SECURITY.md).

## Reporting bugs

Please [open an issue](https://github.com/jasjudge/shellix/issues) with the command you ran, what happened, and the output of `uname -a`.

## Credits

Shellix is based on [iSH](https://github.com/ish-app/ish) by Theodore Dubois and contributors, and has been modified by [jasjudge](https://github.com/jasjudge) since December 2026. The ARM64 engine is based on [OpenMinis/ish-arm64](https://github.com/OpenMinis/ish-arm64). See [CREDITS.md](CREDITS.md) for details, and [CHANGELOG.md](CHANGELOG.md) for the changes.

## License

Shellix is licensed under the GPLv3, with the same additional terms for the App Store as iSH. See [LICENSE.md](LICENSE.md) and [LICENSE.IOS](LICENSE.IOS). Alpine Linux and the programs in it have their own licenses. All of them are in `app/Licenses`, and in the app's settings.

Shellix doesn't collect any data, see the [privacy policy](PRIVACY.md).
