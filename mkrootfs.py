# Merge Alpine armv7 minirootfs + downloaded .apk packages into one rootfs tarball.
# Usage: python mkrootfs.py out.tar.gz
import gzip, io, os, sys, tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
MINI = os.path.join(HERE, '..', 'dl32', 'alpine-minirootfs-3.20.10-armv7.tar.gz')
APKDIR = os.path.join(HERE, 'apk')

members = {}  # name -> (TarInfo, bytes)

def add_from(tf):
    for m in tf:
        name = m.name.lstrip('./')
        if not name or name.startswith('.') or name.startswith('.SIGN') or name in ('.PKGINFO',):
            continue
        if m.pax_headers:
            m.pax_headers = {}
        data = tf.extractfile(m).read() if m.isfile() else b''
        m.name = name
        members[name] = (m, data)

with tarfile.open(MINI, 'r:gz') as t:
    add_from(t)
for fn in sorted(os.listdir(APKDIR)):
    raw = gzip.decompress(open(os.path.join(APKDIR, fn), 'rb').read())  # all gzip members
    with tarfile.open(fileobj=io.BytesIO(raw), mode='r:', ignore_zeros=True) as t:
        add_from(t)

with tarfile.open(sys.argv[1], 'w:gz', format=tarfile.GNU_FORMAT) as out:
    for name in sorted(members, key=lambda n: (members[n][0].isdir() is False, n)):
        m, data = members[name]
        if m.islnk():
            # hard links: store as copies to keep busybox tar happy
            src = m.linkname.lstrip('./')
            if src in members:
                m2 = tarfile.TarInfo(name); m2.mode = members[src][0].mode; m2.size = len(members[src][1])
                out.addfile(m2, io.BytesIO(members[src][1]))
            continue
        out.addfile(m, io.BytesIO(data) if m.isfile() else None)
print(sys.argv[1], os.path.getsize(sys.argv[1]), 'bytes,', len(members), 'entries')
