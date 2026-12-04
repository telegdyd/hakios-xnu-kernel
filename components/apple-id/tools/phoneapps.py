#!/usr/bin/env python3
"""
phoneapps -- install .ipa files on the phone (Darwin 27 / iOS 27.2) from the PC, as installd would.

The phone needs none of Apple's install machinery for a sideloaded app: the kernel checks no code
signature to run a program, and entitlements are read from an ad-hoc signature. What installd does on
an iPhone is done here instead, with the same system calls it makes:

  1. the .app comes out of the IPA; every Mach-O in it is signed ad hoc, keeping its entitlements
     (ldid in WSL); executables get their x bit (a zip unpacked on Windows loses it)
  2. the container manager makes the app's bundle container (hsreg -B: MCMAppContainer, as installd
     asks for it) -- /private/var/containers/Bundle/Application/<UUID>, on the data volume, which
     survives restarts and new kernel/system builds; a directory made there by hand is dropped by
     containermanagerd at the next boot
  3. the bundle goes into it (tar over sweetd), and LaunchServices registers it live (hsreg -c:
     registerContainerizedApplicationWithInstallInfo:..., the call installd makes); LaunchServices
     gives it its data container and SpringBoard its icon

hsreg -A registers every app in the bundle containers that LaunchServices does not have -- what a
rebuilt LaunchServices database (a new system) leaves out, since no installd here remembers them;
connect() runs it each time the phone is found. hsreg is ../src/hsreg.m (build-hsreg.sh).

Talks to sweetd (userland/src/sweetd.c, TCP 5143) itself: the USB link (192.168.7.2) or Wi-Fi.

Command line:  phoneapps.py status | list | install APP.ipa... | remove BUNDLE_ID | repair
"""
import os
import plistlib
import shlex
import socket
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
PORT = 5143
END = b'__SWEETD_END__'
HOSTS = tuple(h.strip() for h in (os.environ.get('SWEETD_HOST') or '192.168.7.2,192.168.1.249').split(',')
              if h.strip())
TOKENS = (
    os.environ.get('SWEETD_TOKEN') or '',
    os.path.join(HERE, '..', '..', '..', 'userland', 'sweetd.token'),
    r'\\wsl.localhost\Debian\home\teleg\negroni\userland\sweetd.token',
)
HSREG = os.environ.get('HSREG') or os.path.join(HERE, 'bin', 'hsreg')
WSL_LDID = os.environ.get('WSL_LDID') or '/home/teleg/theos/toolchain/linux/iphone/bin/ldid'
APPS_ROOT = '/private/var/containers/Bundle/Application'
SH = '/var/jb/bin/sh'           # the package prefix's shell and tools (grafted at every boot)
TAR = '/var/jb/bin/tar'
NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0)


class PhoneError(Exception):
    pass


def _token():
    for path in TOKENS:
        if path and os.path.isfile(path):
            with open(path) as f:
                return f.read().strip()
    raise PhoneError('no sweetd.token (userland/build.sh makes it; or set SWEETD_TOKEN=FILE)')


class Phone:
    """One phone reached through sweetd."""

    def __init__(self, host):
        self.host = host
        self.token = _token()
        self.hsreg = None           # the phone path hsreg was put at, this session
        self.osrelease = ''
        self.version = ''

    # --- sweetd ---------------------------------------------------------------------------------
    def run(self, args, timeout=60, data=None, size=0, progress=None):
        """Run a program (absolute path) or sweetd built-in; returns (status, output). data: a file
        object of size bytes sent after the arguments (put); progress(sent, size) as it goes."""
        s = socket.create_connection((self.host, PORT), timeout=10)
        try:
            s.settimeout(timeout + 30)
            s.sendall(f'RUN {self.token} {timeout} {len(args)}\n'.encode() +
                      b''.join(a.encode() + b'\n' for a in args))
            if data is not None:
                sent = 0
                while True:
                    chunk = data.read(1 << 20)
                    if not chunk:
                        break
                    s.sendall(chunk)
                    sent += len(chunk)
                    if progress:
                        progress(sent, size)
            buf = b''
            while True:
                try:
                    chunk = s.recv(65536)
                except ConnectionResetError:
                    break
                if not chunk:
                    break
                buf += chunk
        finally:
            s.close()
        cut = buf.rfind(b'\n' + END)
        if cut < 0:
            return -1, buf.decode('utf-8', 'replace') + '\n(connection closed without a status)'
        status = int(buf[cut + len(END) + 1:].split()[0])
        return status, buf[:cut].decode('utf-8', 'replace')

    def sh(self, script, timeout=120):
        return self.run([SH, '-c', script], timeout)

    def put(self, local, remote, mode='644', progress=None, timeout=900):
        size = os.path.getsize(local)
        with open(local, 'rb') as f:
            st, out = self.run(['put', remote, mode, str(size)], timeout, data=f, size=size, progress=progress)
        if st != 0 or f'{size} bytes' not in out:
            raise PhoneError(f'put {remote}: {out.strip()}')

    # --- hsreg ----------------------------------------------------------------------------------
    def hsreg_run(self, args, timeout=120):
        if self.hsreg is None or self.run(['ls', self.hsreg], 15)[0] != 0:
            if not os.path.isfile(HSREG):
                raise PhoneError(f'no hsreg at {HSREG} (build it: build-hsreg.sh)')
            # a fresh path each time: an entitled binary put again at the same path loses its entitlements
            self.sh('rm -f /private/var/tmp/hsreg_*', 30)
            path = '/private/var/tmp/hsreg_%d' % int(time.time() * 1000)
            self.put(HSREG, path, '755')
            self.hsreg = path
        return self.run([self.hsreg] + list(args), timeout)

    def apps(self):
        """The user apps in the bundle containers: [{installed, bid, version, name, path}]"""
        st, out = self.hsreg_run(['-L'])
        return _parse_apps(out)

    def repair(self):
        """Register every user app LaunchServices does not have; returns (apps, output)."""
        st, out = self.hsreg_run(['-A'], 600)
        return _parse_apps(out), out

    def remove(self, bid):
        st, out = self.hsreg_run(['-X', bid], 120)
        if st != 0:
            raise PhoneError(out.strip())
        return out


def _parse_apps(out):
    apps = []
    for line in out.splitlines():
        f = line.split('\t')
        if len(f) >= 6 and f[0] == 'APP':
            apps.append(dict(installed=f[1] == '1', bid=f[2], version=f[3], name=f[4], path=f[5]))
    return apps


def reachable(host, wait=2):
    try:
        socket.create_connection((host, PORT), timeout=wait).close()
        return True
    except OSError:
        return False


def connect(hosts=HOSTS, wait=1.5):
    """The phone, if sweetd answers on one of hosts and it runs Darwin 27; else None."""
    for host in hosts:
        if not reachable(host, wait):
            continue
        p = Phone(host)
        st, out = p.run(['sysctl', 'kern.osrelease', 'kern.version'], 15)
        for line in out.splitlines():
            if line.startswith('kern.osrelease:'):
                p.osrelease = line.split(':', 1)[1].strip()
            elif line.startswith('kern.version:'):
                p.version = line.split(':', 1)[1].strip()
        if p.osrelease:
            return p
    return None


# --- the IPA ------------------------------------------------------------------------------------
MH_MAGIC_64 = 0xfeedfacf
FAT_MAGIC = 0xcafebabe
CPU_ARM64 = 0x0100000c
LC_ENCRYPTION_INFO_64 = 0x2c


def _is_macho(head):
    if len(head) < 4:
        return False
    le, = struct.unpack('<I', head[:4])
    be, = struct.unpack('>I', head[:4])
    return le == MH_MAGIC_64 or be == FAT_MAGIC


def _macho_slices(data):
    """[(offset)] of the arm64 64-bit images in a thin or fat Mach-O"""
    le, = struct.unpack_from('<I', data, 0)
    if le == MH_MAGIC_64:
        return [0]
    be, = struct.unpack_from('>I', data, 0)
    out = []
    if be == FAT_MAGIC:
        n, = struct.unpack_from('>I', data, 4)
        for i in range(n):
            cpu, _sub, off, _size, _align = struct.unpack_from('>iiIII', data, 8 + 20 * i)
            if cpu == CPU_ARM64 and struct.unpack_from('<I', data, off)[0] == MH_MAGIC_64:
                out.append(off)
    return out


def check_executable(path):
    """Why the main executable cannot run here, or None."""
    with open(path, 'rb') as f:
        data = f.read()
    slices = _macho_slices(data)
    if not slices:
        return 'the app has no 64-bit ARM executable'
    for off in slices:
        ncmds, = struct.unpack_from('<I', data, off + 16)
        at = off + 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', data, at)
            if cmd == LC_ENCRYPTION_INFO_64 and struct.unpack_from('<I', data, at + 16)[0] != 0:
                return ('the app is encrypted (an App Store copy, FairPlay): it cannot run -- '
                        'use a decrypted IPA')
            at += size
    return None


def _wsl_path(p):
    p = os.path.abspath(p).replace('\\', '/')
    return '/mnt/' + p[0].lower() + p[2:] if len(p) > 1 and p[1] == ':' else p


def prepare_ipa(ipa, work, log=print):
    """Unpack the .app of an IPA into work, sign it, and tar it; returns a dict with bid, name,
    version, app (the bundle's name) and tar (the archive to send)."""
    with zipfile.ZipFile(ipa) as z:
        names = [i for i in z.infolist() if i.filename.startswith('Payload/') and '.app/' in i.filename]
        roots = sorted({i.filename.split('/')[1] for i in names if i.filename.split('/')[1].endswith('.app')})
        if len(roots) != 1:
            raise PhoneError(f'expected one .app in Payload/, found {roots or "none"}')
        appname = roots[0]
        files, links = [], []
        for i in names:
            rel = i.filename[len('Payload/'):]
            if not rel.startswith(appname + '/') and rel != appname + '/':
                continue
            mode = (i.external_attr >> 16) & 0xffff
            if i.is_dir():
                continue
            if stat.S_ISLNK(mode):
                links.append((rel, z.read(i).decode('utf-8')))
                continue
            dest = os.path.join(work, *rel.split('/'))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with z.open(i) as src, open(dest, 'wb') as out:
                while True:
                    b = src.read(1 << 20)
                    if not b:
                        break
                    out.write(b)
            files.append(rel)
    appdir = os.path.join(work, appname)
    info = plistlib.load(open(os.path.join(appdir, 'Info.plist'), 'rb'))
    bid = info.get('CFBundleIdentifier')
    exe = info.get('CFBundleExecutable')
    if not bid or not exe:
        raise PhoneError('Info.plist has no CFBundleIdentifier or CFBundleExecutable')
    name = info.get('CFBundleDisplayName') or info.get('CFBundleName') or appname[:-4]
    version = info.get('CFBundleShortVersionString') or info.get('CFBundleVersion') or ''
    why = check_executable(os.path.join(appdir, exe))
    if why:
        raise PhoneError(why)

    # every Mach-O signed ad hoc, its own entitlements kept; the deepest first, the app's own last
    machos = []
    for rel in files:
        with open(os.path.join(work, *rel.split('/')), 'rb') as f:
            if _is_macho(f.read(4)):
                machos.append(rel)
    main = f'{appname}/{exe}'
    machos.sort(key=lambda r: (r == main, -r.count('/')))
    log(f'signing {len(machos)} Mach-O file{"s" if len(machos) != 1 else ""} (ldid, entitlements kept)')
    script = ['set -e', 'e=$(mktemp)']
    for rel in machos:
        q = shlex.quote(_wsl_path(os.path.join(work, *rel.split('/'))))
        script.append(f'{WSL_LDID} -e {q} > "$e" 2>/dev/null || : > "$e"; '
                      f'if [ -s "$e" ]; then {WSL_LDID} -S"$e" {q}; else {WSL_LDID} -S {q}; fi')
    script.append('rm -f "$e"')
    r = subprocess.run(['wsl', '-e', 'bash', '-c', '\n'.join(script)], capture_output=True, text=True,
                       creationflags=NO_WINDOW)
    if r.returncode != 0:
        raise PhoneError('ldid failed: ' + (r.stderr or r.stdout).strip()[-400:])

    # the archive: Mach-Os 0755 (the x bit the unzip lost), other files 0644, links as links
    tarpath = os.path.join(work, 'app.tar')
    macho_set = set(machos)
    now = int(time.time())
    with tarfile.open(tarpath, 'w', format=tarfile.PAX_FORMAT) as t:
        dirs = set()
        for rel in files + [l for l, _ in links]:
            parts = rel.split('/')
            for k in range(1, len(parts)):
                dirs.add('/'.join(parts[:k]))
        for d in sorted(dirs):
            ti = tarfile.TarInfo(d)
            ti.type, ti.mode, ti.mtime = tarfile.DIRTYPE, 0o755, now
            t.addfile(ti)
        for rel in files:
            p = os.path.join(work, *rel.split('/'))
            ti = tarfile.TarInfo(rel)
            ti.size = os.path.getsize(p)
            ti.mode = 0o755 if rel in macho_set else 0o644
            ti.mtime = now
            with open(p, 'rb') as f:
                t.addfile(ti, f)
        for rel, target in links:
            ti = tarfile.TarInfo(rel)
            ti.type, ti.linkname, ti.mode, ti.mtime = tarfile.SYMTYPE, target, 0o755, now
            t.addfile(ti)
    return dict(bid=bid, name=name, version=version, app=appname, tar=tarpath)


def install_ipa(phone, ipa, log=print, progress=None):
    """Install (or update) the app of an IPA on the phone; returns its apps() entry."""
    with tempfile.TemporaryDirectory(prefix='phoneapps-') as work:
        log(f'unpacking {os.path.basename(ipa)}')
        a = prepare_ipa(ipa, work, log)
        log(f'{a["name"]} {a["version"]} ({a["bid"]}): sending {os.path.getsize(a["tar"]) / 1e6:.1f} MB')
        remote_tar = '/private/var/tmp/phoneapps-%d.tar' % int(time.time() * 1000)
        phone.put(a['tar'], remote_tar, '644', progress=progress)
    try:
        st, out = phone.hsreg_run(['-B', a['bid']])
        container = next((l.split('\t')[1] for l in out.splitlines() if l.startswith('CONTAINER\t')), None)
        if st != 0 or not container:
            raise PhoneError('no bundle container: ' + out.strip())
        log(f'bundle container {container}')
        # an update: the old bundle out first; the data container stays (LaunchServices keeps it)
        c, t = shlex.quote(container), shlex.quote(remote_tar)
        st, out = phone.sh(f'rm -rf {c}/*.app && {TAR} -xpf {t} -C {c} && echo UNPACKED', 300)
        if 'UNPACKED' not in out:
            raise PhoneError('unpacking on the phone failed: ' + out.strip())
    finally:
        phone.sh(f'rm -f {shlex.quote(remote_tar)}', 30)
    log('registering with LaunchServices')
    st, out = phone.hsreg_run(['-c', f'{container}/{a["app"]}'], 120)
    if st != 0 or '-> YES' not in out:
        raise PhoneError('LaunchServices did not take it:\n' + out.strip()[-1500:])
    log(f'installed: {a["name"]} {a["version"]}')
    return dict(installed=True, bid=a['bid'], version=a['version'], name=a['name'],
                path=f'{container}/{a["app"]}')


# --- command line -------------------------------------------------------------------------------
def _main(argv):
    if not argv or argv[0] not in ('status', 'list', 'install', 'remove', 'repair'):
        sys.exit(__doc__)
    p = connect()
    if p is None:
        sys.exit(f'no phone: sweetd does not answer at {", ".join(HOSTS)}:{PORT}')
    print(f'phone at {p.host}: Darwin {p.osrelease}')
    cmd = argv[0]
    if cmd == 'status':
        return
    if cmd in ('list', 'repair'):
        apps, out = p.repair() if cmd == 'repair' else (p.apps(), '')
        for a in apps:
            print(f'  {"ok     " if a["installed"] else "MISSING"}  {a["name"]} {a["version"]}  {a["bid"]}')
        if not apps:
            print('  (no apps installed from the PC)')
        return
    if cmd == 'remove':
        for bid in argv[1:]:
            print(p.remove(bid).strip())
        return
    rc = 0
    for ipa in argv[1:]:
        try:
            install_ipa(p, ipa, progress=lambda s, n: sys.stderr.write(f'\r  sent {100 * s // max(n, 1)}%'))
            sys.stderr.write('\n')
        except PhoneError as e:
            print(f'{os.path.basename(ipa)}: {e}')
            rc = 1
    sys.exit(rc)


if __name__ == '__main__':
    _main(sys.argv[1:])
