#!/usr/bin/env python3
"""tools/remote_build.py: which inputs go to the other machine, and its inputs file after that."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import remote_build as rb

THERE = '''# inputs
ios      /home/user/ios            tree:aa   # kept
firmware /home/user/my firmware    tree:bb
mu       /home/user/mu             git:cc
tool path /usr/lib/llvm/bin
'''


def ours(**checks):
    return {n: {'path': '/a/' + n, 'kind': c.split(':')[0], 'want': c.split(':')[1]} for n, c in checks.items()}


class Inputs(unittest.TestCase):
    def test_the_same(self):
        self.assertEqual(rb.differing(ours(ios='tree:aa', firmware='tree:bb', mu='git:cc'), THERE), ({}, THERE))

    def test_one_changed(self):
        other, text = rb.differing(ours(ios='tree:aa', firmware='tree:b2', mu='git:cc'), THERE)
        self.assertEqual(other, {'firmware': '/home/user/my firmware'})
        self.assertEqual(text, THERE.replace('tree:bb', 'tree:b2'))

    def test_what_is_not_copied(self):
        with self.assertRaises(rb.Unavailable):
            rb.differing(ours(ios='tree:aa', firmware='tree:bb', mu='git:c2'), THERE)

    def test_one_not_named_there(self):
        with self.assertRaises(rb.Unavailable):
            rb.differing(ours(ios='tree:aa', firmware='tree:bb', mu='git:cc', jb='tree:dd'), THERE)


if __name__ == '__main__':
    unittest.main()
