import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from compare_system import compare, verified_image


class CompareSystemTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def measure(self, before, after):
        old, new = self.root / 'before', self.root / 'after'
        old.write_bytes(before)
        new.write_bytes(after)
        return compare(old, new, len(after), 4)

    def test_equal(self):
        self.assertEqual(self.measure(b'12345', b'12345'), (0, 0, 0))

    def test_runs_and_short_tail(self):
        self.assertEqual(self.measure(b'0' * 14, b'1000' b'0000' b'0001' b'10'), (10, 2, 6))

    def test_length_change(self):
        self.assertEqual(self.measure(b'123', b'12345'), (5, 1, 5))
        self.assertEqual(self.measure(b'1234', b'12345'), (1, 1, 1))
        self.assertEqual(self.measure(b'12345', b'123'), (0, 0, 0))

    def test_record(self):
        record = self.root / 'build.json'
        record.write_text(json.dumps(dict(kernel_only=True, files={})))
        with self.assertRaisesRegex(ValueError, 'full build'):
            verified_image(self.root)
        image = self.root / 'system.apfs'
        entry = dict(size=3, sha256=hashlib.sha256(b'abc').hexdigest())
        record.write_text(json.dumps(dict(board='test', files={image.name: entry})))
        image.write_bytes(b'abc')
        self.assertEqual(verified_image(self.root), (image, 3, 'test'))
        image.write_bytes(b'abd')
        with self.assertRaisesRegex(ValueError, 'SHA-256'):
            verified_image(self.root)
        image.write_bytes(b'ab')
        with self.assertRaisesRegex(ValueError, 'size'):
            verified_image(self.root)


if __name__ == '__main__':
    unittest.main()
