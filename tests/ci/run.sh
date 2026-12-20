#!/bin/sh
# Runs shellix-test (tests/device) with the command line version of Shellix on a Mac, the way the automatic check
# in tests/ci/ci.yml does. Needs internet, to install the programs that shellix-test tries.
#
#   tests/ci/run.sh <build dir> <work dir>
#
# The build dir is a meson build of Shellix. The work dir gets a new Alpine filesystem and test.out.
set -eu
cd "$(dirname "$0")/../.."
build=$1 work=$2
rm -rf "$work"
mkdir -p "$work"
"$build/tools/fakefsify" deps/rootfs/alpine-minirootfs-3.25.0-aarch64.tar.gz "$work/alpine"
run() { "$build/shellix" -f "$work/alpine" /bin/sh -c "$1"; }

run 'echo "nameserver 1.1.1.1" > /etc/resolv.conf'
# the programs shellix-test tries, and what it's built with (the same list as the shellix-test package)
run 'apk add -q strace python3 nodejs npm gcc musl-dev linux-headers git sqlite xz openssh coreutils'
# copy in the test sources and build shellix-test
tar -cf - tests/device tests/syscalls tests/regress | run 'mkdir -p /src && tar -xf - -C /src'
run 'cd /src && sh tests/device/build.sh / ci'

# poweroff ends everything and closes Shellix
run 'sleep 100 & (sleep 1; poweroff -f) & sleep 20; touch /root/still-running'
case "$(run 'ls /root')" in *still-running*) echo "poweroff didn't close Shellix" >&2; exit 1 ;; esac

# precompiled-code is skipped: the precompiled code is made for the iPhone app, so the Mac version doesn't use it
status=0
run 'cd /root && shellix-test -o test.out -s precompiled-code' || status=$?
run 'cat /root/test.out' > "$work/test.out"
cat "$work/test.out"
if [ $status -ne 0 ] || grep -q '^summary: .* [1-9][0-9]* failed' "$work/test.out"; then
    echo "shellix-test found problems; see the FAIL lines above" >&2
    exit 1
fi
