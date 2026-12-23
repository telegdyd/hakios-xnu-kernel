"""tools/build-image's leftovers(): what an earlier build left in the object directory never passes for this one's."""
from importlib.machinery import SourceFileLoader
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
loader = SourceFileLoader('build_image', str(HERE / 'build-image'))
spec = importlib.util.spec_from_loader('build_image', loader)
build_image = importlib.util.module_from_spec(spec)
loader.exec_module(build_image)


class LeftoversTest(unittest.TestCase):
    def test_leftovers(self):
        with tempfile.TemporaryDirectory() as tmp:
            obj, tree = Path(tmp) / 'obj', Path(tmp) / 'tree'
            for folder in (obj, tree / 'lib/Some.bundle', tree / 'bin', tree / 'sbin'):
                folder.mkdir(parents=True)

            def put(name, where, age):
                (obj / name).write_text(name)
                os.utime(obj / name, (1000 - age, 1000 - age))
                if where:
                    (tree / where / name).write_text(name)

            (obj / '.inj26.made').write_text('cached.dylib\n')
            put('cached.dylib', 'lib', 500)             # reused: its inputs are unchanged
            put('new_test', 'bin', 0)                   # made by this build
            put('unused.dylib', None, 500)              # left there, and not taken
            self.assertEqual(build_image.leftovers(obj, tree, 1000), [])
            put('old.dylib', 'lib', 500)
            put('dropbear', 'bin', 500)
            put('OldPlugin', 'lib/Some.bundle', 500)
            self.assertEqual(build_image.leftovers(obj, tree, 1000),
                             ['bin/dropbear', 'lib/Some.bundle/OldPlugin', 'lib/old.dylib'])


if __name__ == '__main__':
    unittest.main()
