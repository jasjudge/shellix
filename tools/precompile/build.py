#!/usr/bin/env python3
"""Compiles app/precompiled.tar.xz into a static library, which has to be linked with -force_load.

usage: build.py <archive> <output> <gpl3: true or false> <compiler> [arguments]
"""
import concurrent.futures
import fnmatch
import os
import subprocess
import sys
import tarfile
import tempfile

archive, output, gpl3, compiler = sys.argv[1], os.path.abspath(sys.argv[2]), sys.argv[3] == 'true', sys.argv[4:]

# The code for these is made from programs that are GPLv3, which conflicts with the App
# Store's terms. They still work without it, but they're slower. Alpine compiles ffmpeg in
# a way that makes it GPLv3. The libraries that come with GCC aren't here because they have
# an exception.
GPL3 = [
    'bash', 'coreutils', 'gawk', 'make', 'nano', 'rsync',
    'as', 'cc1', 'collect2', 'gcc', 'ld', 'libbfd_*', 'libopcodes_*',
    'libavcodec_*', 'libavfilter_*', 'libavutil_*', 'libswscale_*', 'libglslang_*',
]

with tempfile.TemporaryDirectory() as tmp:
    with tarfile.open(archive) as tar:
        for member in tar:
            with open(os.path.join(tmp, os.path.basename(member.name)), 'wb') as f:
                f.write(tar.extractfile(member).read())
    sources = sorted(f for f in os.listdir(tmp) if f.endswith('.S'))
    if not gpl3:
        for pattern in GPL3:
            if not fnmatch.filter(sources, pattern + '.S'):
                sys.exit(f'error: {pattern} is not in {archive}, update the list in {sys.argv[0]}')
        sources = [f for f in sources if not any(fnmatch.fnmatchcase(f, pattern + '.S') for pattern in GPL3)]
    def compile(source):
        subprocess.run([*compiler, '-c', source, '-o', source + '.o'], cwd=tmp, check=True)
    with concurrent.futures.ThreadPoolExecutor(os.cpu_count()) as pool:
        list(pool.map(compile, sources))
    if os.path.exists(output):
        os.remove(output)
    subprocess.run(['ar', 'rcs', output, *[s + '.o' for s in sources]], cwd=tmp, check=True)
