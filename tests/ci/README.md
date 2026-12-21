# Automatic check (not turned on yet)

`ci.yml` is a GitHub Actions job that checks every change to main and every pull request. It:

1. builds the command line version of Shellix on a Mac,
2. makes a new Alpine filesystem from `deps/rootfs`, installs the programs that shellix-test tries, and runs
   shellix-test (`run.sh`), and
3. builds the iPhone app, without signing it.

It fails when any shellix-test check fails. test.out is saved with each run.

To turn it on, move `ci.yml` to `.github/workflows/ci.yml`. To try the test part on your own Mac:

```
meson setup build -Djit=true -Djit_emit=false && ninja -C build
tests/ci/run.sh build ci-work
```
