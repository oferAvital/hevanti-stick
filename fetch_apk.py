# Resolve and download Alpine v3.20 armv7 packages (with dependencies) into ./apk/
# Usage: python fetch_apk.py pkg1 pkg2 ...
import io, os, sys, tarfile, urllib.request

REL = 'v3.20'
REPOS = ['main', 'community']
BASE = 'https://dl-cdn.alpinelinux.org/alpine/%s/%s/armv7/'
HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, 'apk')
os.makedirs(OUT, exist_ok=True)

def get(url):
    with urllib.request.urlopen(url, timeout=60) as r:
        return r.read()

pkgs, provides = {}, {}
for repo in REPOS:
    data = get(BASE % (REL, repo) + 'APKINDEX.tar.gz')
    with tarfile.open(fileobj=io.BytesIO(data)) as t:
        idx = t.extractfile('APKINDEX').read().decode()
    for block in idx.split('\n\n'):
        f = {}
        for line in block.splitlines():
            if len(line) > 2 and line[1] == ':':
                f.setdefault(line[0], line[2:])
        if 'P' not in f:
            continue
        f['repo'] = repo
        pkgs[f['P']] = f
        for p in f.get('p', '').split():
            provides.setdefault(p.split('=')[0], f['P'])

base_have = {'musl', 'busybox', 'busybox-binsh', 'alpine-baselayout', 'alpine-baselayout-data',
             'alpine-keys', 'apk-tools', 'ca-certificates-bundle', 'libc-utils', 'scanelf', 'ssl_client',
             'musl-utils', 'libcrypto3', 'libssl3', 'zlib'}
need, seen = list(sys.argv[1:]), set()
while need:
    n = need.pop()
    if n.startswith('!'):
        continue
    name = n.split('=')[0].split('>')[0].split('<')[0].split('~')[0]
    if name.startswith('/'):
        continue
    real = name if name in pkgs else provides.get(name)
    if not real or real in seen:
        continue
    seen.add(real)
    need += pkgs[real].get('D', '').split()

total = 0
for p in sorted(seen):
    f = pkgs[p]
    fn = '%s-%s.apk' % (p, f['V'])
    path = os.path.join(OUT, fn)
    if not os.path.exists(path):
        open(path, 'wb').write(get(BASE % (REL, f['repo']) + fn))
    total += os.path.getsize(path)
    print('%-28s %-16s %8d %s' % (p, f['V'], os.path.getsize(path), '' if p not in base_have else '(base)'))
print('total bytes', total)
