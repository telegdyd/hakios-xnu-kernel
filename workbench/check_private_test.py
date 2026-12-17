"""tools/check-private.py: Apple's files and a phone's or its owner's private data are refused, in what a commit adds,
in a whole checkout and in a range of commits; placeholders, pictures and the allowed binaries pass.

    python3 workbench/check_private_test.py
"""
import importlib.util
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('check_private', ROOT / 'tools/check-private.py')
check_private = importlib.util.module_from_spec(spec)
spec.loader.exec_module(check_private)
spec = importlib.util.spec_from_file_location('identity', ROOT / 'tools/identity.py')
identity = importlib.util.module_from_spec(spec)
spec.loader.exec_module(identity)

SEED = 0x5eed5eed5eed5eed
MACHO = b'\xcf\xfa\xed\xfe' + bytes(60)


class CheckPrivate(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self.tmp.name) / 'repo'
        self.store = Path(self.tmp.name) / 'identity'
        self.store.mkdir()
        (self.store / 'phone').write_text(f'{SEED:016x}\n')
        (self.store / 'phone.bluetooth').write_text('02aabbccdd11\n')
        self.old = os.environ.get('HAKIOS_IDENTITY_DIR')
        os.environ['HAKIOS_IDENTITY_DIR'] = str(self.store)
        self.git('init', '-q', str(self.repo))
        self.git('-C', str(self.repo), 'config', 'user.email', 'test@example.invalid')
        self.git('-C', str(self.repo), 'config', 'user.name', 'test')
        self.write('README.md', b'a repository\n')
        self.commit()

    def tearDown(self):
        if self.old is None:
            del os.environ['HAKIOS_IDENTITY_DIR']
        else:
            os.environ['HAKIOS_IDENTITY_DIR'] = self.old
        self.tmp.cleanup()

    def git(self, *args):
        subprocess.run(['git', *args], check=True, capture_output=True)

    def write(self, path, data):
        f = self.repo / path
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_bytes(data)
        self.git('-C', str(self.repo), 'add', path)

    def commit(self):
        self.git('-C', str(self.repo), 'commit', '-q', '-m', 'x')

    def staged(self):
        return check_private.check(str(self.repo), 'staged')

    def refused(self, path, data, kind):
        self.write(path, data)
        problems = self.staged()
        self.assertTrue(any(path in p and kind in p for p in problems), (path, problems))
        self.git('-C', str(self.repo), 'rm', '-q', '--cached', path)
        (self.repo / path).unlink()

    def test_apple_files_and_binaries_are_refused(self):
        self.refused('lib/libfoo.dylib', MACHO, 'a binary file')
        self.refused('fw/modem.mbn', b'\x7fELF\x00\x01' + bytes(40), 'a binary file')
        self.refused('restore.ipsw', b'PK\x03\x04\x00' + bytes(30), "an IPSW's part")
        self.refused('ramdisk.apfs', bytes(64), "an IPSW's part")

    def test_secrets_are_refused_by_name_whatever_they_hold(self):
        self.refused('fairplay/credentials.bin', b'text\n', 'credentials')
        self.refused('etc/sweetd.token', b'abc\n', 'a token')
        self.refused('identity/negroni', b'0123456789abcdef\n', 'an identity')

    def test_private_values_in_text_are_refused(self):
        # (each value made here, so that this file holds none of them for the check of the repository itself)
        self.refused('board.dts', b'bootargs = "wifi=1", "btmac' + b'=6a53aeb7813d";\n', 'btmac=')
        self.refused('run.sh', b'LINE="identity' + b'=fe01dc23ba45f6e7 cam=5"\n', 'identity=')
        self.refused('join.sh', b'echo wifi_psk' + b'=correcthorse\n', 'wifi_psk=')
        self.refused('NOTES.md', b'mail somebody.real@' + b'gmail.com about it\n', 'e-mail')

    def test_this_computers_phones_own_values_are_refused_in_any_form(self):
        u = identity.unit(SEED)
        self.refused('a.txt', f'seed {SEED:016X}\n'.encode(), "phone's identity seed")
        self.refused('b.txt', f'serial {u["serial"]}\n'.encode(), "phone's serial number")
        self.refused('c.txt', f'ecid {u["ecid"]:#x}\n'.encode(), "phone's ECID")
        wifi = ':'.join(f'{o:02X}' for o in u['wifi'])
        self.refused('d.txt', f'en0 {wifi}\n'.encode(), "phone's Wi-Fi address")
        self.refused('e.txt', b'bdaddr 02:AA:BB:CC:DD:11\n', "phone's provisioned Bluetooth address")

    def test_what_is_found_is_never_printed(self):
        self.write('board.dts', b'"btmac' + b'=6a53aeb7813d"\n')
        self.assertFalse(any('6a53aeb7813d' in p for p in self.staged()))

    def test_placeholders_pictures_and_allowed_binaries_pass(self):
        self.write('Documentation/boot-args.md', b'wifi_psk=PASS identity=0123456789abcdef btmac=001122334455\n')
        self.write('test.c', b'"identity=0011223344556677" "wifi_psk=%s" "identity=001122334455667"\n')
        self.write('graphics/banner.png', b'\x89PNG\r\n\x1a\n\x00\x00')
        self.write('rc.jobs.apfs', b'# a text file with a disk image\'s name\n')
        self.write('tools/check-private.allow', b'# fixtures\nfixtures/*.bin\n')
        self.write('fixtures/table.bin', bytes(16))
        self.assertEqual(self.staged(), [])

    def test_a_range_of_commits_is_checked_commit_by_commit(self):
        start = subprocess.run(['git', '-C', str(self.repo), 'rev-parse', 'HEAD'], capture_output=True,
                               text=True, check=True).stdout.strip()
        self.write('lib/libfoo.dylib', MACHO)
        self.commit()
        self.git('-C', str(self.repo), 'rm', '-q', 'lib/libfoo.dylib')
        self.commit()
        # (gone from the checkout, still in the history a push would publish)
        self.assertEqual(check_private.check(str(self.repo), 'all'), [])
        problems = check_private.check(str(self.repo), 'commits', f'{start}..HEAD')
        self.assertTrue(any('lib/libfoo.dylib' in p and 'binary' in p for p in problems), problems)


if __name__ == '__main__':
    unittest.main()
