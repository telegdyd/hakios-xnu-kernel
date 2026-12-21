import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import component_cache as cache


class ComponentCacheTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def test_mu_inputs(self):
        source = self.root / 'Probe.c'
        source.write_text('one')
        generated = self.root / 'Build'
        generated.mkdir()
        command = ['python3', 'build_uefi.py', '-d', 'board', '-r', 'DEBUG']
        with patch.object(cache, 'toolchain', return_value='compiler') as tools:
            def inputs():
                return cache.mu_key(self.root, 'pin', command, {'PATH': ''})
            original = inputs()
            (generated / 'output').write_text('ignored')
            self.assertEqual(inputs(), original)
            source.write_text('two')
            self.assertNotEqual(inputs(), original)
            source.write_text('one')
            tools.return_value = 'different compiler'
            self.assertNotEqual(inputs(), original)
            tools.return_value = 'compiler'
            command[-1] = 'RELEASE'
            self.assertNotEqual(inputs(), original)

    def test_libraries(self):
        names = ['a', 'b', 'libhakios-prof.dylib']
        commands = []
        for name in names:
            src = self.root / (name + '.c')
            src.write_text('original')
            commands.append(['clang', '-o', str(self.root / name), str(src)])
        previous = {}
        def build(common='sdk'):
            with patch.object(cache.subprocess, 'run') as run, contextlib.redirect_stdout(io.StringIO()):
                pending = cache.compile_libraries(self.root, commands, common, previous)
                for name in names:
                    output = self.root / name
                    output.write_text('signed')
                    previous[name] = [pending[name], cache.digest(output)]
                return [Path(call.args[0][2]).name for call in run.call_args_list]
        self.assertEqual(build(), names)
        self.assertEqual(build(), names[2:])
        (self.root / 'b.c').write_text('modified')
        self.assertEqual(build(), names[1:])
        commands[1].append('-DOTHER')
        self.assertEqual(build(), names[1:])
        (self.root / 'b').write_text('broken')
        self.assertEqual(build(), names[1:])
        (self.root / 'b').unlink()
        self.assertEqual(build(), names[1:])
        self.assertEqual(build('new sdk'), names)

    def test_invalid_stamp(self):
        stamp = self.root / 'stamp'
        stamp.write_text('{')
        self.assertEqual(cache.read(stamp), {})
        cache.publish(stamp, {'fd': ['inputs', 'bad hash']})
        self.assertFalse(cache.matches(cache.read(stamp)['fd'], 'inputs', stamp))


if __name__ == '__main__':
    unittest.main()
