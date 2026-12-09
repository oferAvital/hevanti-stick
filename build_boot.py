# Build the stick's boot image: ORIGINAL kernel + QCDT from recovery, new ramdisk.
# Usage: python build_boot.py out.img
#
# Required environment variables (no defaults, nothing personal is baked into this script):
#   STICK_KEY_FILE   path to the SSH identity (secret half) used for the reverse tunnel
#   STICK_WPA_CONF   path to the wpa_supplicant.conf with your WiFi network(s)
#   STICK_CONF       path to your stick.conf (copy of stick.conf.example, filled in)
# Optional:
#   STICK_KNOWN_HOSTS  known_hosts file holding the tunnel server's host key (default: ~/.ssh/known_hosts)
#   STICK_WORK_DIR     directory holding backup/recovery.bin, dl32/alpine-minirootfs-*.tar.gz,
#                      wifi/wlan.ko and rmtfs-port/rmtfs-msm (default: parent of this script's folder)
#   QMISTICK_BIN       path to the compiled qmistick binary (default: ./qmistick)
import gzip, io, os, stat, struct, sys, tarfile, time

HERE = os.path.dirname(os.path.abspath(__file__))

def need_env(name, what):
    v = os.environ.get(name)
    if not v or not os.path.isfile(v):
        sys.exit('error: environment variable %s must point to %s%s' % (
            name, what, ' (file not found: %s)' % v if v else ' (not set)'))
    return v

KEY = need_env('STICK_KEY_FILE', 'the SSH identity file (secret half) for the tunnel')
WPA_CONF = need_env('STICK_WPA_CONF', 'your wpa_supplicant.conf')
STICK_CONF = need_env('STICK_CONF', 'your stick.conf (see stick.conf.example)')
KNOWN = os.environ.get('STICK_KNOWN_HOSTS') or os.path.join(os.path.expanduser('~'), '.ssh', 'known_hosts')
MC = os.environ.get('STICK_WORK_DIR') or os.path.dirname(HERE)
REC = os.path.join(MC, 'backup', 'recovery.bin')
MINI = os.path.join(MC, 'dl32', 'alpine-minirootfs-3.20.10-armv7.tar.gz')
APKDIR = os.path.join(HERE, 'apk')
ALP_PKGS = ('openssh-client-default', 'openssh-client-common', 'openssh-keygen',
            'libedit', 'libncursesw', 'ncurses-terminfo-base',
            'wpa_supplicant', 'iw', 'libnl3', 'dbus-libs', 'pcsc-lite-libs')
WIFI = os.path.join(MC, 'wifi')

def conf_value(name):
    """Value of NAME=... in stick.conf (plain KEY=VALUE lines, optional quotes)."""
    val = ''
    for line in open(STICK_CONF, encoding='utf-8', errors='replace'):
        line = line.split('#', 1)[0].strip()
        if line.startswith(name + '='):
            val = line[len(name) + 1:].strip().strip('"' + "'")
    return val

TUNNEL_HOST = os.environ.get('TUNNEL_HOST') or conf_value('TUNNEL_HOST')
if not TUNNEL_HOST:
    sys.exit('error: TUNNEL_HOST is not set in %s' % STICK_CONF)
BOOT_PART_SIZE = int(os.environ.get('STICK_BOOT_PART_SIZE', '16252928'))  # size of the boot partition (from your backup)

def parse_cpio(data):
    out, i = [], 0
    while True:
        h = data[i:i + 110]
        f = [int(h[6 + 8 * k:14 + 8 * k], 16) for k in range(13)]
        mode, fsize, nsize = f[1], f[6], f[11]
        name = data[i + 110:i + 110 + nsize - 1].decode()
        i += 110 + nsize; i += (4 - i % 4) % 4
        body = data[i:i + fsize]; i += fsize; i += (4 - i % 4) % 4
        if name == 'TRAILER!!!':
            return out
        out.append([name, mode, body])

def write_cpio(entries):
    buf = io.BytesIO()
    for n, (name, mode, body) in enumerate(entries + [['TRAILER!!!', 0, b'']]):
        nb = name.encode() + b'\0'
        hdr = '070701' + ''.join('%08X' % v for v in (
            300000 + n, mode, 0, 0, 1, int(time.time()), len(body), 0, 0, 0, 0, len(nb), 0))
        buf.write(hdr.encode() + nb); buf.write(b'\0' * ((4 - (110 + len(nb)) % 4) % 4))
        buf.write(body); buf.write(b'\0' * ((4 - len(body) % 4) % 4))
    return buf.getvalue()

def lf(path):
    return open(path, 'rb').read().replace(b'\r\n', b'\n')

def tar_entries(tf, prefix, into):
    for m in tf:
        name = m.name.lstrip('./')
        if not name or name.startswith('.'):
            continue
        full = prefix + name
        perm = m.mode & 0o7777
        if m.isdir():
            into[full] = [full, 0o040000 | perm, b'']
        elif m.issym():
            into[full] = [full, 0o120000 | 0o777, m.linkname.encode()]
        elif m.isfile():
            into[full] = [full, 0o100000 | perm, tf.extractfile(m).read()]
        elif m.islnk():
            src = prefix + m.linkname.lstrip('./')
            if src in into:
                into[full] = [full, into[src][1], into[src][2]]

def main():
    d = open(REC, 'rb').read()
    hdr = struct.unpack('<8s10I', d[:48])
    ks, rs, ss, ps, dts = hdr[1], hdr[3], hdr[5], hdr[8], hdr[9]
    up = lambda n: (n + ps - 1) // ps * ps
    ro = ps + up(ks); so = ro + up(rs); do = so + up(ss)
    entries = parse_cpio(gzip.decompress(d[ro:ro + rs]))
    byname = {e[0]: e for e in entries}

    # init.rc: permissive SELinux, run the stick supervisor instead of the recovery UI
    rc = byname['init.rc'][2].decode()
    rc = rc.replace('on early-init\n', 'on early-init\n    setenforce 0\n', 1)
    rc = rc.replace('service recovery /sbin/recovery\n',
                    'service stick /system/bin/sh /sbin/stick-start.sh\n    class default\n', 1)
    # Powered up by plugging in USB/charger, the bootloader may pass androidboot.mode=charger;
    # Android 4.4 init then runs only the 'charger' trigger. Run the normal stages anyway.
    rc += '\non charger\n    trigger fs\n    trigger boot\n'
    # USB: RNDIS network next to adb (adb is interface 2, Google driver PID 4EE4)
    assert 'idProduct D001' in rc and 'android0/functions adb' in rc
    rc = rc.replace('android0/idProduct D001', 'android0/idProduct 4EE4', 1)
    rc = rc.replace('android0/functions adb', ('android0/functions rndis,adb\n'
        '    write /sys/class/android_usb/android0/f_rndis/wceis 1\n'
        '    write /sys/class/android_usb/android0/f_rndis/ethaddr 02:48:56:00:00:01'), 1)
    assert 'stick-start.sh' in rc and 'setenforce 0' in rc
    byname['init.rc'][2] = rc.encode()

    alp = {'alp': ['alp', 0o040755, b'']}  # the kernel does not create missing parent dirs
    with tarfile.open(MINI, 'r:gz') as t:
        tar_entries(t, 'alp/', alp)
    for fn in sorted(os.listdir(APKDIR)):
        if not fn.startswith(ALP_PKGS) or not fn[len(fn.rsplit('-', 2)[0]):].startswith('-'):
            continue
        if fn.rsplit('-', 2)[0] not in ALP_PKGS:
            continue
        raw = gzip.decompress(open(os.path.join(APKDIR, fn), 'rb').read())
        with tarfile.open(fileobj=io.BytesIO(raw), mode='r:', ignore_zeros=True) as t:
            tar_entries(t, 'alp/', alp)
    assert 'alp/usr/bin/ssh' in alp, 'ssh missing'
    # not needed on the stick; keeps the image inside the boot partition
    for k in list(alp):
        if (k in ('alp/sbin/eapol_test',) or k.startswith('alp/usr/share/doc') or
                k.startswith(('alp/usr/lib/libnl-idiag', 'alp/usr/lib/libnl-nf', 'alp/usr/lib/libnl-xfrm'))):
            del alp[k]
    assert 'alp/sbin/wpa_supplicant' in alp and 'alp/usr/sbin/iw' in alp, 'wifi tools missing'
    alp['alp/etc/wpa_supplicant.conf'] = ['alp/etc/wpa_supplicant.conf', 0o100600,
                                          lf(WPA_CONF)]

    with tarfile.open(MINI, 'r:gz') as t:
        mem = {m.name.lstrip('./'): m for m in t.getmembers()}
        bb = t.extractfile(mem['bin/busybox']).read()
        m = mem['lib/ld-musl-armhf.so.1']
        while m.issym():
            m = mem['lib/' + os.path.basename(m.linkname)]
        musl = t.extractfile(m).read()

    known = b''.join(l + b'\n' for l in open(KNOWN, 'rb').read().splitlines()
                     if l.startswith((TUNNEL_HOST.encode() + b' ', b'[' + TUNNEL_HOST.encode() + b']:')))
    assert known, 'no known_hosts entry for tunnel host'

    add = [
        ['lib', 0o040755, b''], ['system/bin', 0o040755, b''],
        ['lib/ld-musl-armhf.so.1', 0o100755, musl],
        ['sbin/busybox', 0o100755, bb],
        ['system/bin/sh', 0o120777, b'/sbin/busybox'],
        ['sbin/rmtfs', 0o100755, open(os.path.join(MC, 'rmtfs-port', 'rmtfs-msm'), 'rb').read()],
        ['sbin/qmistick', 0o100755, open(os.environ.get('QMISTICK_BIN') or os.path.join(HERE, 'qmistick'), 'rb').read()],
        ['sbin/stick-start.sh', 0o100755, lf(os.path.join(HERE, 'stick-start.sh'))],
        ['sbin/stick-lib.sh', 0o100755, lf(os.path.join(HERE, 'stick-lib.sh'))],
        ['sbin/stick.conf', 0o100600, lf(STICK_CONF)],
        ['sbin/web-api.sh', 0o100755, lf(os.path.join(HERE, 'web-api.sh'))],
        ['web', 0o040755, b''],
        ['web/index.html', 0o100644, lf(os.path.join(HERE, 'web', 'index.html'))],
        ['lib/modules', 0o040755, b''],
        ['lib/modules/wlan.ko', 0o100644, open(os.path.join(WIFI, 'wlan.ko'), 'rb').read()],
    ]
    for k in sorted(alp):
        add.append(alp[k])
    add += [['alp/root/.ssh', 0o040700, b''],
            ['alp/root/.ssh/known_hosts', 0o100644, known],
            ['alp/root/.ssh/tunnel-key', 0o100600, open(KEY, 'rb').read().replace(b'\r\n', b'\n')]]

    names = {e[0] for e in entries}
    final = [e for e in entries if e[0] != 'system/bin/sh']
    for a in add:
        if a[0] in names and stat.S_ISDIR(a[1]):
            continue
        final = [e for e in final if e[0] != a[0]]
        final.append(a); names.add(a[0])
    # parents before children
    final.sort(key=lambda e: (e[0].count('/'), e[0]) if stat.S_ISDIR(e[1]) else (99, e[0]))

    new_rd = gzip.compress(write_cpio(final), 9)
    pad = lambda b: b + b'\0' * ((ps - len(b) % ps) % ps)
    h = bytearray(d[:ps]); struct.pack_into('<I', h, 16, len(new_rd))
    img = bytes(h) + d[ps:ps + up(ks)] + pad(new_rd) + d[do:do + up(dts)]
    out = sys.argv[1]
    open(out, 'wb').write(img)
    print('%s %d bytes (boot partition %d, %s); ramdisk %d' % (
        out, len(img), BOOT_PART_SIZE, 'FITS' if len(img) <= BOOT_PART_SIZE else 'TOO BIG', len(new_rd)))

main()
