#!/usr/bin/env python3
"""Boundary regressions: forced ignored files, exact index, symlinks, export."""
import io
from pathlib import Path
import subprocess
import tarfile
import tempfile
import unittest

from check_source_boundary import check, export_source, problem
from private_outputs import require_private_output


class BoundaryTests(unittest.TestCase):
    def test_payload_and_path_rules(self):
        for name, data, mode in [
            ('analysis/extracted.c', b'code', '100644'),
            ('docs-private/notes.md', b'notes', '100644'),
            ('tools/__pycache__/x.pyc', b'cache', '100644'),
            ('runtime/payload.cpp', b'\x7fELF\0', '100644'),
            ('docs/picture.png', b'png', '100644'),
            ('tools/link.py', b'', '120000'),
            ('../escape.py', b'code', '100644'),
        ]:
            self.assertIsNotNone(problem(name, data, mode), name)
        self.assertIsNone(problem('runtime/test.frag', b'// invented synthetic shader\n'))
        self.assertIsNone(problem('patches/compiler.patch', b'--- upstream\n+++ patched\n'))

    def test_exact_index_and_history_free_export(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            def git(*args):
                return subprocess.check_output(['git', *args], cwd=root, stderr=subprocess.STDOUT)
            git('init', '-q')
            (root/'.gitignore').write_text('/docs-private/\n')
            (root/'README.md').write_text('Our tools\n')
            (root/'docs-private').mkdir()
            (root/'docs-private/leak.md').write_text('private\n')
            git('add', '.gitignore', 'README.md')
            files, errors = check(root, staged=True)
            self.assertEqual(errors, [])
            # A staged asset cannot hide behind an apparently clean working file.
            (root/'README.md').write_bytes(b'\x7fELF\0')
            self.assertEqual(check(root, staged=True)[1], [])
            self.assertTrue(check(root)[1])
            (root/'README.md').write_text('Our tools\n')
            git('add', '-f', 'docs-private/leak.md')
            self.assertTrue(check(root, staged=True)[1])
            git('rm', '--cached', 'docs-private/leak.md')
            (root/'README.md').write_bytes(b'\x7fELF\0')
            git('add', 'README.md')
            (root/'README.md').write_text('Our tools\n')
            self.assertTrue(check(root, staged=True)[1])
            self.assertEqual(check(root)[1], [])
            output = root/'export.tar'
            export_source(files, output)
            with tarfile.open(output) as archive:
                names = archive.getnames()
                self.assertEqual(set(names), {'mgr-recomp/.gitignore', 'mgr-recomp/README.md',
                                             'mgr-recomp/SOURCE-MANIFEST.json'})
            with self.assertRaises(FileExistsError):
                export_source(files, output)

    def test_unpacked_source_does_not_read_parent_index(self):
        with tempfile.TemporaryDirectory() as temp:
            parent = Path(temp)
            subprocess.run(['git', 'init', '-q'], cwd=parent, check=True)
            source = parent/'unpacked'; source.mkdir()
            (source/'README.md').write_text('source\n')
            files, errors = check(source)
            self.assertEqual(errors, [])
            self.assertEqual([name for name, _, _ in files], ['README.md'])
            with self.assertRaises(ValueError):
                check(source, staged=True)

    def test_output_guard_checks_symlinks(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root/'docs').mkdir(); (root/'analysis').mkdir()
            (root/'analysis/escape').symlink_to(root/'docs', target_is_directory=True)
            for name in ('docs/generated', 'analysis/escape/generated', '.git/object'):
                with self.assertRaises(ValueError):
                    require_private_output(root/name, root)
            require_private_output(root/'analysis/generated', root)
            require_private_output(root/'docs-private/notes.md', root)


if __name__ == '__main__':
    unittest.main()
