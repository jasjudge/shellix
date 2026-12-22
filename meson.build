project('shellix', 'c',
    default_options: ['default_library=static', 'c_std=gnu11', 'warning_level=2'])
cc = meson.get_compiler('c')

if cc.get_id() == 'clang'
    add_project_arguments('-Wimplicit-fallthrough', '-Wtautological-constant-in-range-compare', language: 'c')
endif

if get_option('b_sanitize').split(',').contains('undefined')
    add_project_arguments('-fno-sanitize=alignment', language: 'c')
endif

log_on = get_option('log').split()
log_off = get_option('nolog').split()
foreach channel : log_on + log_off
    if log_on.contains(channel)
        add_project_arguments('-DDEBUG_' + channel + '=1', language: 'c')
    else
        add_project_arguments('-DDEBUG_' + channel + '=0', language: 'c')
    endif
endforeach
add_project_arguments('-DLOG_HANDLER_' + get_option('log_handler').to_upper() + '=1', language: 'c')


if get_option('no_crlf')
    add_project_arguments('-DNO_CRLF', language: 'c')
endif

# Native JIT for the ARM64 guest (asbestos/guest-arm64/jit.h). Off by default;
# without it the build is the plain gadget engine.
shellix_jit = get_option('jit')
if shellix_jit
    if host_machine.system() != 'darwin' or host_machine.cpu_family() != 'aarch64'
        error('-Djit=true needs an Apple arm64 host')
    endif
    add_project_arguments('-DSHELLIX_JIT=1', language: 'c')
    if not get_option('jit_emit')
        # Run only AOT images a target links in (asbestos/guest-arm64/aot.h);
        # never map executable memory (iOS release builds).
        add_project_arguments('-DSHELLIX_JIT_NO_EMIT=1', language: 'c')
    endif
endif

add_project_arguments('-Wno-switch', language: 'c')

# SHELLIX_GADGET_PROFILE: enable gadget call ring-buffer + atexit dump.
# Activate via:  meson setup ... -Dc_args=-DSHELLIX_GADGET_PROFILE
#                or env CFLAGS=-DSHELLIX_GADGET_PROFILE meson setup ...
# Adds ~9 instructions per gret (ring-buffer write); not for production builds.

includes = [include_directories('.')]

threads = dependency('threads')
librt = cc.find_library('rt', required: false)
libm = cc.find_library('m', required: false)
libdl = cc.find_library('dl', required: false)
sqlite3 = cc.find_library('sqlite3')
zlib = cc.find_library('z')
dependencies = [librt, libm, libdl, threads, sqlite3, zlib]

subdir('vdso/arm64')
includes += include_directories('vdso/arm64')

offsets = custom_target('offsets',
    output: 'cpu-offsets.h', input: 'asbestos/offsets.c', depfile: 'cpu-offsets.h.d',
    # The last argument isn't used. It's there to run this again when the option changes,
    # because that changes the layout of structs.
    command: [find_program('tools/staticdefine.sh'), '@OUTDIR@/compile_commands.json', '@INPUT@', '@OUTPUT@', '@DEPFILE@', 'jit=' + shellix_jit.to_string()])

# Common emu sources
emu_src = [
    'emu/tlb.c',
    'emu/arch/arm64/fpu.c',
]
gadgets = 'asbestos/guest-arm64/gadgets-' + host_machine.cpu_family()
emu_src += [
    'asbestos/asbestos.c',
    'asbestos/guest-arm64/gen.c',
    'asbestos/guest-arm64/crypto_helpers.c',
    'asbestos/helpers.c',
    gadgets+'/entry.S',
    gadgets+'/memory.S',
    gadgets+'/control.S',
    gadgets+'/math.S',
    gadgets+'/bits.S',
    gadgets+'/crypto.S',
    gadgets+'/native.S',
    offsets,
]
if shellix_jit
    emu_src += 'asbestos/guest-arm64/jit.c'
endif

libshellix_emu = library('shellix_emu', emu_src, include_directories: includes)

if shellix_jit
    custom_target('precompiled',
        input: 'app/precompiled.tar.xz', output: 'libprecompiled.a',
        depend_files: 'tools/precompile/build.py',
        command: [find_program('python3'), files('tools/precompile/build.py'), '@INPUT@', '@OUTPUT@',
            get_option('precompiled_gpl3').to_string()] +
            cc.cmd_array() + (meson.is_cross_build() ? get_option('c_args') : []),
        build_by_default: false)
endif

libfakefs = library('fakefs',
    ['fs/fake-db.c', 'fs/fake-migrate.c', 'fs/fake-rebuild.c', 'fs/fsprof.c'],
    include_directories: includes,
    dependencies: sqlite3)

src = [
    'kernel/init.c',
    'kernel/errno.c',

    'kernel/calls.c',
    'kernel/arch/arm64/calls.c',
    'kernel/memory.c',
    'kernel/user.c',
    'kernel/vdso.c', vdso,
    'kernel/task.c',
    'kernel/group.c',
    'kernel/log.c',
    'kernel/flightlog.c',

    'kernel/fork.c',
    'kernel/exec.c',
    'kernel/builtin.c',
    'kernel/exit.c',
    'kernel/time.c',
    'kernel/mmap.c',
    'kernel/uname.c',
    'kernel/tls.c',
    'kernel/futex.c',
    'kernel/getset.c',
    'kernel/signal.c',
    'kernel/resource.c',
    'kernel/random.c',
    'kernel/misc.c',
    'kernel/seccomp.c',
    'kernel/eventfd.c',
    'kernel/pidfd.c',
    'kernel/signalfd.c',
    'kernel/memfd.c',
    'kernel/mqueue.c',
    'kernel/xattr.c',
    'kernel/inotify.c',
    'kernel/ipc.c',
    'kernel/ptrace.c',

    'kernel/fs.c',
    'kernel/fs_info.c',
    'fs/mount.c',
    'fs/fd.c',
    'fs/inode.c',
    'fs/stat.c',
    'fs/dir.c',
    'fs/generic.c',
    'fs/path.c',
    'fs/real.c',
    'fs/fake.c',

    'fs/proc.c',
    'fs/proc/entry.c',
    'fs/proc/shellix.c',
    'fs/proc/net.c',
    'fs/proc/root.c',
    'fs/proc/sys.c',
    'fs/proc/pid.c',

    'fs/dyndev.c',

    'fs/adhoc.c',
    'fs/sock.c',
    'fs/netlink.c',
    'fs/pipe.c',
    'fs/sockrestart.c',
    'fs/acceptq.c',
    'fs/lock.c',

    'fs/dev.c',
    'fs/mem.c',
    'fs/tty.c',
    'fs/tty-real.c',
    'fs/pty.c',
    'fs/tmp.c',

    'fs/poll.c',
    'kernel/poll.c',
    'kernel/epoll.c',

    'util/timer.c',
    'util/sync.c',
    'util/fifo.c',
    'util/verbosetrace.c',
    'util/fchdir.c',
    'util/signpost.c',

    'platform/' + host_machine.system() + '.c',
]

# only needed by the app and the command line tool, libshellix is a static library
frameworks = []
if host_machine.system() == 'darwin'
    src += ['fs/videoenc.c']
    frameworks += dependency('appleframeworks', modules: ['VideoToolbox', 'CoreMedia', 'CoreVideo', 'CoreFoundation'])
endif

libshellix = library('shellix', src,
    include_directories: includes)
shellix = declare_dependency(
    link_with: [libshellix, libshellix_emu, libfakefs],
    # cpu-offsets.h is generated, and main.c includes it: every target
    # using shellix waits for it before compiling (else a fresh build dir can
    # compile main.c before the header exists or while it is written).
    sources: offsets,
    dependencies: dependencies + frameworks,
    include_directories: includes)

if not meson.is_cross_build()
    # AOT images are not part of shellix: the CLI links them in only when
    # given (-Dcli_aot=aot_<name>.S from tools/jit_aot/gen.py).
    cli_aot = get_option('cli_aot')
    if cli_aot.length() > 0 and not shellix_jit
        error('-Dcli_aot needs -Djit=true (the images register with the JIT runtime)')
    endif
    executable('shellix', ['main.c'] + files(cli_aot), dependencies: shellix)
endif

subdir('tools')

gdb_scripts = ['shellix-gdb.gdb']
foreach script : gdb_scripts
    custom_target(script,
        output: script, input: script,
        command: ['ln', '-sf', '@INPUT@', '@OUTPUT@'],
        build_by_default: true)
endforeach
