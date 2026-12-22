#!/usr/bin/env python3
"""Makes the precompiled code that's built into the app.

usage: precompile.py <shellix> <filesystem> <work directory> <megabytes> [profile] [record] [generate]

shellix has to be built with -Djit=true, and the filesystem has to have the packages listed in
train.sh. The steps are:

profile: runs each part of train.sh, to count how many times each block of code runs
record: chooses the most useful blocks that fit in this many megabytes, then runs all of
    train.sh to compile them
generate: writes app/precompiled.tar.xz, which has a .S file for each program or library

Everything has to be done again after changing gen.c, jit.c, or the structs the code uses.
"""
import hashlib
import collections
import concurrent.futures
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
OUTPUT = os.path.join(HERE, '../../app/precompiled.tar.xz')
STEPS = re.findall(r'^if step (\w+); then', open(f'{HERE}/train.sh').read(), re.M)
# Bytes of code and tables for each block, plus for each instruction in it
BLOCK_SIZE, INSN_SIZE = 250, 40
MAX_IMAGES = 64

def run(args, env, log):
    with open(log, 'w') as f:
        subprocess.run([shellix, '-f', fs, '/bin/sh', '/root/train/train.sh', *args], stdin=subprocess.DEVNULL, stdout=f, stderr=f, env={**os.environ, **env})
    errors = [l for l in open(log, errors='replace') if re.search(r'not found|Traceback|Segmentation fault|illegal instruction|Error:', l)]
    print(' '.join(args) or 'everything', f'finished, {len(errors)} errors', *errors[:3], flush=True)

def install():
    for f in ['train.sh', 'train.py', 'train.js', 'nano.py']:
        subprocess.run([shellix, '-f', fs, '/bin/sh', '-c', f'mkdir -p /root/train; cat > /root/train/{f}'], stdin=open(f'{HERE}/{f}'), check=True)

def profile():
    with concurrent.futures.ThreadPoolExecutor(5) as pool:
        list(pool.map(lambda step: run([step], {'SHELLIX_JIT': '0', 'SHELLIX_NO_CHAIN': '1', 'SHELLIX_BLOCK_PROF_FILE': f'{work}/{step}.prof'}, f'{work}/{step}.log'), STEPS))

def choose():
    worth, insns = collections.Counter(), {}
    for step in STEPS:
        blocks = {}
        for line in open(f'{work}/{step}.prof'):
            f = line.split()
            # only programs that are installed, and not from pip or npm
            if len(f) == 4 and f[0].startswith(('/bin/', '/sbin/', '/lib/', '/usr/')):
                blocks[f[0], f[1]] = int(f[2]) * int(f[3])
                insns[f[0], f[1]] = int(f[2])
        # every step is equally important, no matter how long it takes
        total = sum(blocks.values())
        for block, w in blocks.items():
            worth[block] += w / total
    size, covered, keep = 0, 0, []
    cost = lambda block: BLOCK_SIZE + INSN_SIZE * insns[block]
    for block in sorted(worth, key=lambda block: -worth[block] / cost(block)):
        if size + cost(block) > megabytes * 1e6:
            break
        size += cost(block)
        covered += worth[block]
        keep.append(block)
    print(f'{len(keep)} of {len(worth)} blocks, {100 * covered / len(STEPS):.1f}% of the instructions that ran')
    # A program installed under several names (bzip2, bunzip2 and bzcat are
    # copies of one file) is recorded under whichever name runs, so its blocks
    # go in under every name. At run time an image serves every copy (same
    # build id).
    copies = {}
    def copies_of(module):
        if module not in copies:
            path = f'{fs}/data{module}'
            same = [module]
            if os.path.isfile(path):
                folder, size = os.path.dirname(path), os.path.getsize(path)
                digest = hashlib.sha256(open(path, 'rb').read()).digest()
                for name in sorted(os.listdir(folder)):
                    other = f'{folder}/{name}'
                    if other != path and os.path.isfile(other) and not os.path.islink(other) \
                            and os.path.getsize(other) == size \
                            and hashlib.sha256(open(other, 'rb').read()).digest() == digest:
                        same.append(f'{os.path.dirname(module)}/{name}')
            copies[module] = same
        return copies[module]
    with open(f'{work}/keep.txt', 'w') as f:
        for module, offset in sorted(keep):
            for name in copies_of(module):
                f.write(f'{name} {offset}\n')

def record():
    choose()
    run([], {'SHELLIX_JIT_PIC': '1', 'SHELLIX_JIT_RECORD': f'{work}/recording', 'SHELLIX_JIT_RECORD_MOD': '/', 'SHELLIX_JIT_RECORD_KEEP': f'{work}/keep.txt'}, f'{work}/recording.log')

def generate():
    # One recording for each module. Translations refer to each other by line number.
    header, modules, place = None, collections.defaultdict(list), []
    for line in open(f'{work}/recording'):
        o = json.loads(line)
        if 'header' in o:
            header = line
            continue
        place.append((o['mod'], len(modules[o['mod']])))
        modules[o['mod']].append(o)
    # jit.c uses a 64-bit mask of images. Leave out the ones with the least code.
    for module in sorted(modules, key=lambda m: -len(modules[m]))[MAX_IMAGES:]:
        del modules[module]
    sources = f'{work}/sources'
    shutil.rmtree(sources, ignore_errors=True)
    os.makedirs(sources)
    for module, translations in sorted(modules.items()):
        for t in translations:
            for seg in t['segs']:
                for link in seg['links']:
                    target = place[link[2]] if link[2] >= 0 else None # from the original order
                    link[2] = target[1] if target and target[0] == module else -1
        name = re.sub(r'\W', '_', os.path.basename(module))
        path = f'{work}/{name}.rec'
        with open(path, 'w') as f:
            f.write(header)
            for t in translations:
                f.write(json.dumps(t) + '\n')
        r = subprocess.run([sys.executable, f'{HERE}/../jit_aot/gen.py', path, shellix, f'{fs}/data', f'{sources}/{name}.S', '--name', name], capture_output=True, text=True)
        if r.returncode != 0:
            print(module, 'failed:', (r.stdout + r.stderr)[-300:])
            if os.path.exists(f'{sources}/{name}.S'):
                os.remove(f'{sources}/{name}.S')
        os.remove(path)
    def reproducible(info):
        info.mtime = info.uid = info.gid = 0
        info.uname = info.gname = ''
        return info
    with tarfile.open(OUTPUT, 'w:xz') as tar:
        for name in sorted(os.listdir(sources)):
            tar.add(f'{sources}/{name}', name, filter=reproducible)
    print(len(os.listdir(sources)), 'programs and libraries,', os.path.getsize(OUTPUT) // 1000000, 'MB')

shellix, fs, work, megabytes = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2]), os.path.abspath(sys.argv[3]), float(sys.argv[4])
os.makedirs(work, exist_ok=True)
for step in sys.argv[5:] or ['profile', 'record', 'generate']:
    if step != 'generate':
        install()
    {'profile': profile, 'record': record, 'generate': generate}[step]()
