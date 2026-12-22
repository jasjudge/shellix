#!/bin/sh
# Uses programs in lots of different ways, so that there's precompiled code for them.
# This runs in Shellix, see precompile.py. With an argument, it only does that step. Needs these packages:
# bash git perl gcc musl-dev ffmpeg openssh curl nano nodejs npm python3 py3-pip openssl sqlite ripgrep jq vim coreutils gawk xz zstd bzip2 file less rsync make linux-headers
export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin HOME=/root
T=/root/train
ONLY=$1
step() { [ -z "$ONLY" ] || [ "$ONLY" = "$1" ] || return 1; echo "== $1 $(date +%T)" >&2; }
W=/tmp/w$ONLY; rm -rf $W; mkdir $W; cd $W

if step shell; then
for sh in sh 'busybox sh' bash; do $sh -c 'i=0; s=; while [ $i -lt 6000 ]; do case $i in *7) s=$s$i;; *) x=${s#?};; esac; i=$((i+2)); done; f() { echo "$1" | sed s/a/b/; }; for j in 1 2 3 4 5 6; do f abc$j; done; [ -f /etc/passwd ] && echo yes; for w in $(cat /etc/passwd | tr : " "); do n=$((n+1)); done; echo $n; trap "echo bye" EXIT; read a b < /etc/passwd; printf "%05d %s\n" 7 "$a"'; done
bash -c 'for ((i=0;i<6000;i++)); do a[i%50]=$i; s=${a[i%7]:0:2}; [[ $s == 1* ]] && ((n++)); done; echo $n; declare -A m; m[x]=1; echo ${!m[@]}; [[ abc123 =~ ([a-z]+)([0-9]+) ]] && echo ${BASH_REMATCH[2]}'
sh -lc 'echo login; cd /usr; pwd; ls | head -2'
fi

if step files; then
for p in '' 'busybox '; do ${p}ls -la /usr/bin /etc > l1; ${p}ls --color=always /usr/lib > l2; ${p}find /usr/share -name '*.h' > l3; ${p}cp -r /usr/include/linux q; ${p}du -s /usr/lib; ${p}rm -r q; ${p}mkdir -p a/b/c; ${p}touch a/x; ${p}mv a/x a/y; ${p}chmod 600 a/y; ${p}ln -s y a/z; ${p}cat /etc/passwd | ${p}sort | ${p}uniq | ${p}head -3; ${p}df -h; ${p}date; ${p}ps; ${p}id; ${p}uname -a; ${p}env | ${p}wc -l; ${p}rm -rf a; done
file /bin/busybox; less -F /etc/passwd | tail -1; free; top -b -n1 | head -3; which python3; whoami; hostname; dd if=/dev/zero of=z bs=64k count=40 2>/dev/null; rsync -a /etc/apk r; tar cf - /etc 2>/dev/null | tar tf - | wc -l
fi

if step text; then
cat /usr/include/*.h /usr/include/linux/*.h > t
for p in '' 'busybox '; do ${p}grep -c define t; ${p}grep -rn 'struct stat' /usr/include | ${p}wc -l; ${p}sed 's/int/INT/g; /^$/d' t | ${p}md5sum; ${p}head -20000 t | ${p}sort | ${p}uniq -c | ${p}sort -n | ${p}tail -2; ${p}awk '{n+=NF; c[$1]++} END {for (k in c) m++; print n, m, sin(1), substr("hello",2,3)}' t; ${p}tr a-z A-Z < t | ${p}cut -c1-40 | ${p}wc; ${p}diff /usr/include/stdio.h /usr/include/stdlib.h | ${p}head -2; done
grep -E '(un)?signed +(int|long)' t | wc -l; rg -c define /usr/include | tail -1; jq -n '[range(3000)] | map(.*2) | add'; vim -es -u NONE -c '%s/int/INT/ge' -c 'q!' /usr/include/stdio.h
fi

if step archives; then
cat /usr/bin/git /usr/lib/libcrypto.so.3 > b
for p in '' 'busybox '; do ${p}tar czf a.tgz -C /usr/include linux; ${p}tar xzf a.tgz; ${p}gzip -6 < b | ${p}gunzip | ${p}sha1sum; for s in sha256sum sha512sum md5sum cksum; do ${p}$s b; done; done
xz -1 -c /usr/bin/git | xz -d | wc -c; zstd -qc b | zstd -dq | wc -c; bzip2 -c /usr/bin/ssh | bunzip2 | wc -c;
# the default levels, and busybox's own decoders, which `tar -xJf`, `-xjf` and `-xzf` use
xz -c /usr/bin/git > g.xz; xz -9 -c /usr/bin/ssh | xz -dc | wc -c; bzip2 -9 -c /usr/bin/git > g.bz2; gzip -9 -c /usr/bin/git > g.gz
for i in 1 2; do busybox unxz -c g.xz | wc -c; busybox bunzip2 -c g.bz2 | wc -c; busybox gunzip -c g.gz | wc -c; done; busybox bzip2 -c /usr/bin/ssh | busybox bunzip2 | wc -c; xz -dc g.xz | bzip2 | bunzip2 | wc -c
tar cJf a.txz -C /usr/include linux; tar xJf a.txz; tar cjf a.tbz -C /usr/include linux; tar xjf a.tbz; rm -rf linux a.txz a.tbz g.xz g.bz2 g.gz
 openssl speed -seconds 1 -bytes 1024 sha256 aes-128-cbc 2>&1 | tail -1; openssl dgst -sha256 b
fi

if step python; then
python3 $T/train.py; python3 -c 'import json, re'; printf 'import math\nx=[i for i in range(50)]\ndef f(a):\n  return a+1\n\nprint(f(3), math.pi)\n' | python3 -i 2>&1 | tail -1; python3 -m json.tool < /usr/lib/node_modules/npm/package.json | tail -1; python3 -m compileall -q -f /usr/lib/python3.14/json /usr/lib/python3.14/http
fi

if step pip; then
python3 -m venv v; v/bin/pip install -q --disable-pip-version-check --no-cache-dir requests rich; v/bin/pip list; v/bin/pip show requests | head -2; v/bin/python -c 'import requests; print(requests.get("https://example.com").status_code)'; v/bin/python -m rich.table | tail -1; v/bin/pip uninstall -qy rich; pip3 --version; pip3 download --no-cache-dir -q -d pd flask
fi

if step node; then
for i in 1 2 3; do node $T/train.js | cat; done; node -p '[1,2,3].map(x=>x*2)' | cat; node -e 'for(let i=0,s=0;i<3e5;i++)s+=i%7;console.log(1)' | cat; node --version
fi

if step npm; then
mkdir n; cd n; npm init -y | tail -1; npm install --no-audit --no-fund lodash chalk commander express | tail -2; npm ls | cat; npm run 2>&1 | tail -1; node -e 'const e=require("express")();e.get("/",(q,r)=>r.send("hi"));const s=e.listen(0,()=>require("http").get({port:s.address().port},r=>{r.on("data",d=>console.log(d+""));r.on("end",()=>process.exit())}))' | cat; npm uninstall chalk | tail -1; npm --version; npm view express version; npm config list | tail -1; npm outdated | cat; cd ..
fi

if step nano; then
cp /usr/include/stdio.h /tmp/e.c; python3 $T/nano.py; tail -1 /tmp/e.c
fi

if step git; then
git init -q g; cd g; cp /usr/include/a*.h /usr/include/s*.h .; git add .; git -c user.name=a -c user.email=a@b commit -qm x; echo hi >> stdio.h; git diff | tail -2; git status -s; git log --stat | tail -1; git -c user.name=a -c user.email=a@b commit -qam y; git gc -q; git checkout -q HEAD~1; git branch z; git show HEAD | wc -l; cd ..; git clone -q --depth 1 https://github.com/octocat/Hello-World.git hw && ls hw
fi

if step gcc; then
cat > z.c <<'X'
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct node { int key; struct node *left, *right; };
static struct node *add(struct node *n, int k) { if (!n) { n = calloc(1, sizeof(*n)); n->key = k; } else if (k < n->key) n->left = add(n->left, k); else n->right = add(n->right, k); return n; }
static int cmp(const void *a, const void *b) { return *(int *) a - *(int *) b; }
int main(void) { double a = 0, b = 2; int v[500]; struct node *t = NULL; for (int i = 0; i < 500; i++) { double m = (a + b) / 2; if (m * m > 2) b = m; else a = m; v[i] = (i * 37) % 503; t = add(t, v[i]); } qsort(v, 500, 4, cmp); char s[50]; snprintf(s, 50, "%f %d %d", a, v[3], t->key); puts(s); return strlen(s) == 0; }
X
gcc -O2 -Wall z.c -o z -lm && ./z; gcc -O0 -g -c z.c; printf 'all: y\ny: z.c\n\tcc -o y z.c\n' > Makefile; make -s
fi

if step perl; then
perl -MData::Dumper -e 'my %h; for my $i (1..9000) { $h{$i%97}.=chr(65+$i%26); } my $s=join q(,),map {qq($_=$h{$_})} sort {$a<=>$b} keys %h; my @w=split /,/,$s; $s=~s/([A-F]+)/lc $1/ge; printf qq(%d %s\n),length $s,scalar @w; print length Dumper(\%h);'
fi

if step sqlite; then
sqlite3 :memory: 'create table t(a,b); with recursive c(x) as (select 1 union all select x+1 from c where x<6000) insert into t select x,x*7%100 from c; create index i on t(b); select b,count(*) from t group by b order by 2 limit 2'
fi

if step ssh; then
rm -f k*; ssh-keygen -q -t ed25519 -N '' -f k -C train; ssh-keygen -q -t rsa -b 2048 -N pass -f k2; ssh-keygen -q -A; mkdir -p -m 700 /root/.ssh; cat k.pub >> /root/.ssh/authorized_keys
/usr/sbin/sshd -p 2299 -o ListenAddress=127.0.0.1 -o PermitRootLogin=yes -o StrictModes=no; sleep 1; O='-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR'
ssh-agent -a $PWD/s > /dev/null; export SSH_AUTH_SOCK=$PWD/s; ssh-add -q k; ssh-add -l
ssh $O -p 2299 root@127.0.0.1 'ls -la /usr/bin; cat /usr/include/stdio.h' | wc -l; ssh -i k -tt $O -p 2299 root@127.0.0.1 'ls /; echo done' | tail -1; scp -q $O -P 2299 /usr/bin/git root@127.0.0.1:$W/gitc; cmp gitc /usr/bin/git; tar c /usr/include/bits 2>/dev/null | ssh $O -C -p 2299 root@127.0.0.1 'tar t | wc -l'
pkill sshd; pkill ssh-agent; sed -i '/train$/d' /root/.ssh/authorized_keys
fi

if step network; then
curl -sS https://dl-cdn.alpinelinux.org/alpine/v3.25/main/aarch64/APKINDEX.tar.gz | sha256sum; busybox wget -qO- https://example.com | wc -c; apk update | tail -1; apk info -v | wc -l; apk search python3 | head -1; apk add -q --no-progress tree; apk del -q --no-progress tree
fi

if step ffmpeg; then
F='ffmpeg -nostdin -v error'
$F -f lavfi -i mandelbrot=s=480x272:r=24 -t 2 -c:v libx264 -preset medium -f null -; $F -f lavfi -i smptebars=s=352x288:r=30:d=3 -vf hue=s=0.5,scale=320:240 -c:v libx264 -preset fast m.mp4; $F -f lavfi -i testsrc=s=480x270:r=25:d=3 -c:v libx264 -preset veryfast m2.mp4; $F -i m2.mp4 -vf scale=320:180 -f null -; $F -f lavfi -i 'aevalsrc=sin(2*PI*t*(300+t*80))*0.5+random(0)*0.1:d=6' -c:a aac m.m4a; $F -i m.m4a -c:a libmp3lame m.mp3; $F -f lavfi -i testsrc=s=160x96:d=0.4 -c:v libx265 -x265-params log-level=error -f null -
fi

cd /tmp; rm -rf $W; [ -n "$ONLY" ] || rm -f e.c; echo "== done" >&2
