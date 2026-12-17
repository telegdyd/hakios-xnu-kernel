#!/usr/bin/env python3
"""What must never enter a repository: Apple's files, and a phone's or its owner's private data.

  tools/check-private.py --staged            what the commit being made adds or changes (.githooks/pre-commit)
  tools/check-private.py --all               every file the checkout tracks (workbench/run.sh, CI)
  tools/check-private.py --commits A..B      every file each of those commits adds or changes (CI, on a push)
  ... --repo DIR                             another checkout than this one (the negroni package's hook)

Refused:
  - a binary file (a NUL byte in its first 8000, as git decides) that is not a picture or a path in
    tools/check-private.allow: Mach-O programs and libraries, firmware, disk images, an IPSW's parts
  - whatever its contents, by name: credentials.bin, tokens (*.token), signing material (.p12 .mobileprovision), a
    phone's identity store (identity/)
  - a binary file named as an IPSW or one of its parts (.ipsw .im4p .img4 .dmg .aea), a disk or app image (.apfs
    .ipa), compiled shaders (.metallib) or dyld's shared cache, even where tools/check-private.allow lists it
  - text carrying a unit's or a person's values: an address on btmac=, a seed on identity=, a password on
    wifi_psk= (the documentation's placeholders pass), a personal e-mail address
  - this computer's phones' own values, wherever their identity store can be read ($HAKIOS_IDENTITY_DIR alone when
    set; else $XDG_CONFIG_HOME/hakios/identity, and WSL's from Windows): the seed, the serial numbers, the ECID,
    the addresses, the provisioned Bluetooth address (tools/identity.py), in any of their written forms

What is found is named by file and kind; a value is never printed.
"""
import argparse
import fnmatch
import importlib.util
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
PICTURES = ('*.png', '*.jpg', '*.jpeg', '*.gif', '*.ico', '*.webp', '*.bmp')
SECRET_NAMES = ('credentials.bin', '*.token', '*.p12', '*.mobileprovision', 'identity/*', '*/identity/*')
APPLE_NAMES = ('*.ipsw', '*.im4p', '*.img4', '*.dmg', '*.aea', '*.apfs', '*.ipa', '*.metallib', 'dyld_shared_cache*')
# (the placeholders the documentation and the tests use)
PLACEHOLDER_SEEDS = {'0123456789abcdef', '0011223344556677', '00112233aabbccdd', '0000000000000000'}
PLACEHOLDER_MACS = {'001122334455', '0123456789ab', '000000000000', 'aabbccddeeff', '020000000000'}
PATTERNS = (
    ('a Bluetooth address on btmac=', re.compile(rb'btmac=([0-9A-Fa-f]{12})(?![0-9A-Fa-f])'),
     lambda v: v.lower() not in PLACEHOLDER_MACS),
    ('a seed on identity=', re.compile(rb'identity=([0-9A-Fa-f]{16})(?![0-9A-Fa-f])'),
     lambda v: v.lower() not in PLACEHOLDER_SEEDS),
    ('a password on wifi_psk=', re.compile(rb'wifi_psk=([^\s"\'`$<>%{}()\[\],;|\\]{8,})'),
     lambda v: v.upper().strip('.') not in ('PASS', 'PASSWORD', 'PASSPHRASE', 'SECRET', 'XXXXXXXX')),
    ('a personal e-mail address', re.compile(
        rb'[A-Za-z0-9._%+-]+@(?:gmail|googlemail|icloud|me|mac|outlook|hotmail|live|yahoo|protonmail)\.com\b'
        rb'|[A-Za-z0-9._%+-]+@(?:proton|pm)\.me\b'),
     lambda v: True),
)


def git(repo, *args, data=None):
    return subprocess.run(['git', '-C', str(repo), *args], input=data, capture_output=True, check=True).stdout


def identity_module():
    spec = importlib.util.spec_from_file_location('identity', HERE / 'identity.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def stores():
    """Where phones' identities are kept on this computer (tools/identity.py's store)."""
    if os.environ.get('HAKIOS_IDENTITY_DIR'):
        return [Path(os.environ['HAKIOS_IDENTITY_DIR'])]
    found = [Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config') / 'hakios' / 'identity']
    if os.name == 'nt':
        # (WSL's, where the build keeps it: each distribution's homes, through its share)
        try:
            names = subprocess.run(['wsl.exe', '-l', '-q'], capture_output=True, timeout=20).stdout
            for distro in names.decode('utf-16-le', 'ignore').replace('\0', '').split():
                home = Path(rf'\\wsl.localhost\{distro}\home')
                for user in (home.iterdir() if home.is_dir() else ()):
                    found.append(user / '.config' / 'hakios' / 'identity')
        except (OSError, subprocess.SubprocessError):
            pass
    return [d for d in found if d.is_dir()]


def own_values():
    """(kind, bytes) for every value of every phone kept here, in each written form."""
    values = []

    def mac(kind, octets):
        h = ''.join(f'{o:02x}' for o in octets)
        for form in (h, ':'.join(h[i:i + 2] for i in range(0, 12, 2)), '-'.join(h[i:i + 2] for i in range(0, 12, 2))):
            values.extend([(kind, form.encode()), (kind, form.upper().encode())])

    identity = None
    for store in stores():
        for f in sorted(store.iterdir()):
            text = f.read_text(errors='ignore').strip().lower().replace(':', '').replace('-', '')
            if f.name.endswith('.bluetooth') and re.fullmatch(r'[0-9a-f]{12}', text):
                mac(f"{f.stem}'s provisioned Bluetooth address", bytes.fromhex(text))
            elif re.fullmatch(r'[0-9a-f]{16}', text):
                identity = identity or identity_module()
                seed, u = int(text, 16), identity.unit(int(text, 16))
                name = f.name
                values += [(f"{name}'s identity seed", text.encode()), (f"{name}'s identity seed", text.upper().encode()),
                           (f"{name}'s serial number", u['serial'].encode()), (f"{name}'s MLB serial", u['mlb'].encode()),
                           (f"{name}'s ECID", f'{u["ecid"]:x}'.encode()), (f"{name}'s ECID", f'{u["ecid"]:X}'.encode()),
                           (f"{name}'s ECID", str(u['ecid']).encode())]
                mac(f"{name}'s Wi-Fi address", u['wifi'])
                mac(f"{name}'s Bluetooth address", u['bluetooth'])
    return values


def allowed_binaries(repo):
    patterns = list(PICTURES)
    allow = Path(repo) / 'tools' / 'check-private.allow'
    if allow.is_file():
        patterns += [line.strip() for line in allow.read_text().splitlines() if line.strip() and not line.startswith('#')]
    return patterns


def matches(path, patterns):
    return any(fnmatch.fnmatch(path, p) or fnmatch.fnmatch(path.rsplit('/', 1)[-1], p) for p in patterns)


def parse_raw(out):
    """(path, blob) of each added or changed file in `git diff --raw -z` output, links and submodules left out."""
    fields, files, i = out.split(b'\0'), [], 0
    while i < len(fields) - 1:
        meta = fields[i].split()
        if not meta or not meta[0].startswith(b':'):
            i += 1
            continue
        status = meta[4][:1]
        path = fields[i + 2] if status in (b'R', b'C') else fields[i + 1]
        i += 3 if status in (b'R', b'C') else 2
        if meta[1] in (b'100644', b'100755'):
            files.append((path.decode(), meta[3].decode()))
    return files


def files_of(repo, mode, commits):
    if mode == 'staged':
        return [('the commit being made', parse_raw(git(repo, 'diff', '--cached', '--raw', '-z', '--no-abbrev',
                                                     '--diff-filter=ACMR')))]
    if mode == 'all':
        files = []
        for entry in git(repo, 'ls-files', '-s', '-z').split(b'\0'):
            if entry:
                meta, path = entry.split(b'\t', 1)
                file_mode, blob = meta.split()[:2]
                if file_mode in (b'100644', b'100755'):
                    files.append((path.decode(), blob.decode()))
        return [('the checkout', files)]
    found = []
    for commit in git(repo, 'rev-list', '--reverse', commits).split():
        out = git(repo, 'diff-tree', '-r', '-z', '--raw', '--no-abbrev', '--root', '-m', '--first-parent',
                  '--no-commit-id', '--diff-filter=ACMR', commit.decode())
        found.append((f'commit {commit.decode()[:10]}', parse_raw(out)))
    return found


def blobs(repo, ids):
    """The contents of each blob, by one git cat-file."""
    ids = sorted(set(ids))
    out, contents, i = git(repo, 'cat-file', '--batch', data=''.join(f'{b}\n' for b in ids).encode()), {}, 0
    while i < len(out):
        header_end = out.index(b'\n', i)
        blob, _, size = out[i:header_end].split()
        start = header_end + 1
        contents[blob.decode()] = out[start:start + int(size)]
        i = start + int(size) + 1
    return contents


def check(repo, mode, commits=None):
    """Lines naming what was found, empty when nothing was."""
    groups = files_of(repo, mode, commits)
    contents = blobs(repo, [blob for _, files in groups for _, blob in files])
    allow, own, problems = allowed_binaries(repo), own_values(), []
    for where, files in groups:
        for path, blob in files:
            data = contents[blob]
            found = []
            binary = b'\0' in data[:8000]
            if matches(path, SECRET_NAMES):
                found.append('a file of a kind that is never kept in a repository (credentials, a token, an identity)')
            if binary and matches(path, APPLE_NAMES):
                found.append("an IPSW's part, a disk or app image, or compiled shaders")
            elif binary and not matches(path, allow):
                found.append('a binary file (not a picture, not in tools/check-private.allow)')
            for kind, pattern, real in PATTERNS:
                if any(real(m.group(1 if pattern.groups else 0).decode(errors='replace')) for m in pattern.finditer(data)):
                    found.append(kind)
            found += sorted({kind for kind, value in own if value in data})
            problems += [f'{where}: {path}: {kind}' for kind in found]
    return problems


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    what = p.add_mutually_exclusive_group(required=True)
    what.add_argument('--staged', action='store_true')
    what.add_argument('--all', action='store_true')
    what.add_argument('--commits', metavar='A..B')
    p.add_argument('--repo', default='.', help='the checkout (default: the current directory\'s)')
    options = p.parse_args(argv)
    repo = git(options.repo, 'rev-parse', '--show-toplevel').decode().strip()
    mode = 'staged' if options.staged else 'all' if options.all else 'commits'
    problems = check(repo, mode, options.commits)
    if problems:
        print('check-private: refused -- what must never be in a repository (tools/check-private.py):', file=sys.stderr)
        for line in problems:
            print('  ' + line, file=sys.stderr)
        print('Keep it outside the checkout (a phone\'s identity: tools/identity.py; Apple\'s files: the build\'s inputs).',
              file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
