"""tools/build-image on another machine first: a build started on the owner's own PC is made on a faster one when that
one answers, and comes back checked, as though it had been made here.

~/.config/hakios/build-host on the machine that asks names the other one (a name of ~/.ssh/config). HOST has the
layout of a build machine: ~/ncommon/hakios and ~/ncommon/packages/BOARD (git trees), its own inputs file, the tools.
What this machine has is what is built: its commits, and its inputs where the two inputs files differ."""
import concurrent.futures
import fcntl
import os
import re
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

SSH = ['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5']
WAIT = 900                      # seconds for another build there to end
COPIED = ('tree', 'list', 'sha256')     # the kinds of input that are brought up to date there


class Unavailable(Exception):
    """The other machine cannot be used now: build here."""


class Failed(Exception):
    """The build itself failed there, as it would here."""


def differing(ours, text):
    """The inputs of OURS that the inputs file TEXT of the other machine has otherwise, as {name: its path there}, and
    TEXT with our checks in it."""
    lines, other = [], {}
    for line in text.splitlines():
        words = line.split('#', 1)[0].split()
        if len(words) >= 3 and words[0] in ours:
            name, entry = words[0], ours[words[0]]
            path = line.split(None, 1)[1].rsplit(None, 1)[0].strip()
            check = f'{entry["kind"]}:{entry["want"]}'
            if words[-1] != check:
                if entry['kind'] not in COPIED:
                    raise Unavailable(f'its input {name} is another one ({path})')
                other[name] = path
                line = line[:line.rindex(words[-1])] + check
        lines.append(line)
    missing = [n for n in ours if not any(l.split()[:1] == [n] for l in lines)]
    if missing:
        raise Unavailable('its inputs file does not name ' + ', '.join(missing))
    return other, '\n'.join(lines) + '\n'


class Remote:
    def __init__(self, host, say):
        self.host, self.say = host, say
        self.holder = self.fetching = None

    def ssh(self, command, timeout=60, **more):
        try:
            done = subprocess.run([*SSH, self.host, command], capture_output=True, text=True, timeout=timeout, **more)
        except subprocess.TimeoutExpired:
            raise Unavailable('it stopped answering')
        if done.returncode == 255:
            raise Unavailable('it does not answer')
        return done

    def must(self, command, what, **more):
        done = self.ssh(command, **more)
        if done.returncode != 0:
            raise Unavailable(f'{what}: {done.stderr.strip()[-300:]}')
        return done.stdout

    def rsync(self, *words, what):
        done = subprocess.run(['rsync', '-a', '--timeout=60', '-e', shlex.join(SSH), *map(str, words)],
                              capture_output=True, text=True)
        if done.returncode != 0:
            raise Unavailable(f'{what}: {done.stderr.strip()[-300:]}')
        return done.stdout

    def lock(self):
        """One build at a time there. Held by a connection of its own: gone with this process, whatever ends it."""
        self.holder = subprocess.Popen([*SSH, self.host, f'exec flock -w {WAIT} ncommon/.build-lock sh -c '
                                        '"echo locked; exec cat"'], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.DEVNULL, text=True)
        with concurrent.futures.ThreadPoolExecutor(1) as pool:
            answer = pool.submit(self.holder.stdout.readline)
            try:
                line = answer.result(timeout=6)
            except concurrent.futures.TimeoutError:
                self.say(f'{self.host} is building something else: waiting for it')
                line = answer.result()
        if line.strip() != 'locked':
            raise Unavailable('another build there did not end')

    def close(self):
        """The other machine is free again."""
        if self.holder:
            self.holder.stdin.close()
            try:
                self.holder.wait(10)
            except subprocess.TimeoutExpired:
                self.holder.kill()
            self.holder = None

    def send(self, board, trees, inputs, full):
        """The commits, the inputs, and what the inputs file does not name but the images hold: the unit's identity,
        sweetd's token, and for a system image the shared cache and the listing of the root file system."""
        for tree, there in trees:
            # (the published commit too: every checkout knows it. With only the last one built there, which another
            # checkout may not have, git sends the whole tree again: 50 s)
            known = subprocess.run(['git', '-C', str(tree), 'rev-parse', '-q', '--verify', '@{upstream}^{commit}'],
                                   capture_output=True, text=True).stdout.strip()
            published = [f'{known}:refs/heads/published'] if known else []
            done = subprocess.run(['git', '-C', str(tree), '-c', f'core.sshCommand={shlex.join(SSH)}', 'push', '-q',
                                   '-f', f'{self.host}:{there}', 'HEAD:refs/heads/incoming', *published],
                                  capture_output=True, text=True)
            if done.returncode != 0:
                raise Unavailable(f'the commits did not go over: {done.stderr.strip()[-300:]}')
        settings = f'.config/hakios/inputs/{board}'
        other, text = differing(inputs, self.must(f'cat {settings}', 'its inputs file'))
        for name, path in other.items():
            self.say(f'{self.host}: bringing its {name} up to date')
            ours = Path(inputs[name]['path'])
            self.must(f'mkdir -p {shlex.quote(str(Path(path).parent))}', name)
            if ours.is_dir():
                self.rsync('--delete', f'{ours}/', f'{self.host}:{path}/', what=name)
            else:
                self.rsync(ours, f'{self.host}:{path}', what=name)
        if other:
            self.must(f'cat > {settings}.new && mv {settings}.new {settings}', 'its inputs file', input=text)
        self.must('mkdir -p -m 700 .config/hakios/identity', 'the identity')
        config = Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config')
        self.rsync(config / 'hakios/identity', f'{self.host}:.config/hakios/', what='the identity')
        ios, there = Path(inputs['ios']['path']), next(
            l.split(None, 1)[1].rsplit(None, 1)[0].strip() for l in text.splitlines() if l.split()[:1] == ['ios'])
        if (ios / 'obj/sweetd.token').is_file():
            self.rsync(ios / 'obj/sweetd.token', f'{self.host}:{there}/obj/', what="sweetd's token")
        # (the restore image's kernel, for the small image's FairPlay driver: darwin/tools/fairplay_kext.py)
        self.rsync(*sorted(ios.glob('kernelcache.*.im4p')), f'{self.host}:{there}/', what="the iPhone's kernel")
        if full:
            self.rsync('--delete', ios / 'dyld-strip', ios / 'rootfs.slt', *sorted(ios.glob('DeviceTree.*.im4p')),
                       f'{self.host}:{there}/', what='the shared cache')

    def build(self, board, words, built_from):
        """Runs it there, its lines shown here. Returns the build's name."""
        steps = ' && '.join([
            f'cd ~/ncommon/packages/{board}', 'git checkout -q -f -B build incoming', 'git clean -qfd',
            'cd ~/ncommon/hakios', 'git checkout -q -f -B build incoming', 'git clean -qfd',
            f'HAKIOS_BUILT_FROM={shlex.quote(built_from)} exec python3 tools/build-image {shlex.join([board, *words])}'])
        # (a lock of its own: a build whose connection went is let end before the trees change under it)
        run = subprocess.Popen([*SSH, self.host, f'exec flock ncommon/.build-run sh -c {shlex.quote(steps)} 2>&1'],
                               stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True, errors='replace')
        self.running, name = run, None
        for line in run.stdout:
            line = line.rstrip()
            print(f'{self.host}: {line}', flush=True)
            found = re.match(r'build-image: built \S*/([^/\s]+)', line)
            name = found.group(1) if found else name
        code = run.wait()
        if code == 255 or code < 0:
            raise Unavailable('the connection went during the build')
        if code != 0 or not name:
            raise Failed(f'the build failed on {self.host} (above). It would here too, unless it is something about '
                         'that machine: --local builds here')
        return name

    def fetch(self, name, images):
        """The build, into images/.fetch/NAME; of a system image only what the newest one here has not."""
        place = images / '.fetch'
        place.mkdir(parents=True, exist_ok=True)
        # (what a stopped copy left goes, but not one another build-image is making: each holds its name's lock)
        for old in [d for d in place.iterdir() if d.is_dir() and d.name != name]:
            with open(place / (old.name + '.lock'), 'w') as lock:
                try:
                    fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                except BlockingIOError:
                    continue
                shutil.rmtree(old)
        self.fetching = open(place / (name + '.lock'), 'w')      # held until this process ends
        fcntl.flock(self.fetching, fcntl.LOCK_EX)
        have = sorted((d for d in images.iterdir() if (d / 'system.apfs').is_file() and (d / 'build.json').is_file()),
                      key=lambda d: d.stat().st_mtime)
        near = ['--copy-dest', have[-1]] if have and not name.endswith('-kernel') else []
        words = ['--partial', '--stats', *near, f'{self.host}:ncommon/images/{name}/', f'{place / name}/']
        try:
            stats = self.rsync(*words, what='the copy back')
        except Unavailable:
            stats = self.rsync(*words, what='the copy back')       # (goes on where it stopped)
        got = re.search(r'Total bytes received: ([\d,.]+)', stats)
        self.say(f'{name} fetched, {int(re.sub("[,.]", "", got.group(1))) / 1e6:.0f} MB over the network' if got else
                 f'{name} fetched')
        return place / name


def check(root, build, use, packages):
    """tools/check-build, on the copy: every file's sha256, the commits, the contents."""
    done = subprocess.run([sys.executable, str(root / 'tools' / 'check-build'), str(build), '--for', use],
                          capture_output=True, text=True, env=dict(os.environ, HAKIOS_DEVICES=str(packages)))
    if done.returncode != 0:
        raise Failed('tools/check-build refuses the copy of the build:\n' +
                     '\n'.join(l for l in done.stdout.splitlines() if 'FAIL' in l) + done.stderr[-500:])
    return done.stdout.strip().splitlines()[-1]
