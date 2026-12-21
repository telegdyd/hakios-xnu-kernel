"""Content keys for local compiler outputs. Never reuse a packaged image."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


def digest(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b''):
            h.update(chunk)
    return h.hexdigest()


def key(*parts):
    return hashlib.sha256(json.dumps(parts, sort_keys=True).encode()).hexdigest()


def tree(root, exclude=()):
    """Include untracked inputs, submodules and symlink contents, ignoring Git metadata."""
    root = Path(root)
    files = []
    def failed(error):
        raise error
    for base, dirs, names in os.walk(root, onerror=failed, followlinks=True):
        rel = Path(base).relative_to(root)
        dirs[:] = sorted(d for d in dirs if d not in ('.git', '__pycache__')
                         and str(rel / d) not in exclude)
        for name in sorted(names):
            path = Path(base) / name
            if name == '.git' or str(rel / name) in exclude:
                continue
            files.append((str(rel / name), path.stat().st_mode, digest(path)))
    return key(str(root), files)


def toolchain(names, search):
    paths = set()
    for name in names:
        found = shutil.which(name, path=search)
        if not found:
            raise FileNotFoundError(name)
        paths.add(found)
        # LLVM drivers on Debian are tiny front ends to shared libraries.
        libs = subprocess.run(['ldd', found], capture_output=True, text=True)
        paths.update(s for s in libs.stdout.split() if s.startswith('/'))
    return key([(p, digest(p)) for p in sorted(paths)])


def read(path):
    try:
        value = json.loads(path.read_bytes())
        return value if isinstance(value, dict) else {}
    except (FileNotFoundError, ValueError):
        return {}


def publish(path, records):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        f.write(json.dumps(records, sort_keys=True).encode())
    os.replace(f.name, path)


def matches(record, inputs, output):
    return (output.is_file() and not output.is_symlink()
            and record == [inputs, digest(output)])


def mu_key(mu, pin, command, env):
    # build_uefi.py temporarily applies patches inside Mu_Basecore. Only record
    # a build when its inputs are restored after the compiler exits.
    generated = ('Build', 'Conf/.cache', 'Conf/.AutoGenIdFile.txt',
                 'BootShim/BootShim.elf', 'BootShim/BootShim.bin',
                 'Mu-' + command[3] + '.img')
    venv = env.get('VIRTUAL_ENV')
    return key(digest(__file__), pin, command, env, tree(mu, generated),
               tree(venv) if venv else None,
               toolchain([command[0], 'clang', 'lld-link', 'llvm-objcopy', 'llvm-ar',
                          'make', 'iasl'], env['PATH']))


def injection_key(repo, obj, deps, strip):
    clang_dir = Path((deps / 'host/clang-dir').read_text().strip() or '/usr/bin')
    resource = subprocess.check_output([clang_dir / 'clang', '-print-resource-dir'], text=True).strip()
    tools = ['xnu-clang', 'xnu-clang++', str(clang_dir / 'clang'), str(clang_dir / 'clang++'),
             str(deps / 'host/bin/ld64'), os.environ['LDID'], strip]
    headers = subprocess.check_output(['git', 'ls-files', '-z', '*.h', '*.hpp', '*.inc', '*.def'],
                                      cwd=repo).decode().split('\0')
    return key(digest(__file__), digest(repo / 'darwin/userland/inj26.sh'),
               digest(repo / 'darwin/userland/env.sh'), toolchain(tools, os.environ['PATH']),
               tree(resource), tree(os.environ['SDK']), tree(deps / 'hostinc'), tree(obj / 'boards'),
               [(p, digest(repo / p)) for p in headers if p and (repo / p).is_file()],
               [(str(p), digest(p)) for p in sorted((obj / 'src').rglob('*.h'))])


def compile_libraries(obj, commands, common, previous):
    pending = {}
    for args in commands:
        output = Path(args[args.index('-o') + 1])
        sources = [arg for arg in args if arg.endswith(('.c', '.m', '.cpp', '.tbd'))]
        inputs = key(common, args, [digest(p) for p in sources])
        if (output.name != 'libhakios-prof.dylib' and sources
                and matches(previous.get(output.name), inputs, output)):
            print(output.name)
        else:
            subprocess.run(args, check=True, stdout=sys.stderr)
        pending[output.name] = inputs
    return pending


if __name__ == '__main__':
    obj = Path(os.environ['OBJ'])
    stamp = obj / '.inj26.json'
    pending = obj / '.inj26.pending'
    if sys.argv[1] == 'compile':
        commands = [line.split('\0') for line in sys.stdin.buffer.read().decode().split('\0\0') if line]
        common = injection_key(Path(__file__).resolve().parents[1], obj, Path(sys.argv[2]), sys.argv[3])
        publish(pending, compile_libraries(obj, commands, common, read(stamp)))
    elif sys.argv[1] == 'signed':
        publish(stamp, {name: [inputs, digest(obj / name)] for name, inputs in read(pending).items()})
        pending.unlink()
