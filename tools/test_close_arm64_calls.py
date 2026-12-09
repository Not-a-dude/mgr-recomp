#!/usr/bin/env python3
"""Synthetic closure snapshots; no game files or executable tools required."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from close_arm64_calls import snapshot


class ClosureSnapshotTest(unittest.TestCase):
    def test_marker_changed_during_read_is_excluded(self):
        with tempfile.TemporaryDirectory(prefix='mgr-call-closure-race-') as directory:
            root=Path(directory)
            batch=root/'batch-extra-runtime-00000'
            batch.mkdir()
            marker=batch/'complete.json'
            marker.write_text('["old",[]]')
            metadata=batch/'game.tsv'
            metadata.write_text('kind\taddress\ntrace\t00401000\n')
            (batch/'game.bc').write_bytes(b'fixture')
            original=Path.read_bytes
            def read_while_rebuilding(path):
                result=original(path)
                if path==metadata:
                    marker.unlink()
                    marker.write_text('["replacement",[]]')
                return result
            with patch.object(Path,'read_bytes',read_while_rebuilding):
                actual=snapshot(root,(0x400000,0x410000,[(0x401000,0x404000)]))
            self.assertEqual(actual['trace_count'],0)
            self.assertEqual(actual['sources'],[])
            self.assertEqual(actual['skipped_incomplete'],[batch.name])

    def test_completed_direct_calls_and_executable_filter(self):
        with tempfile.TemporaryDirectory(prefix='mgr-call-closure-test-') as directory:
            root=Path(directory)
            fixtures=[('batch-00000',[
                ('trace',0x401000),('external',0x402000),('external',0x403000),
                ('external',0x405000),('external',0x500000)],True),
                ('batch-00001',[('trace',0x402000)],True),
                ('batch-pending',[('trace',0x403000)],False)]
            for name,rows,completed in fixtures:
                batch=root/name
                batch.mkdir()
                (batch/'game.tsv').write_text('kind\taddress\tname\tdetail\n'+
                    ''.join(f'{kind}\t{pc:08x}\tsub_{pc:x}\t0\n' for kind,pc in rows))
                (batch/'game.bc').write_bytes(b'fixture')
                if completed: (batch/'complete.json').write_text(json.dumps(['fixture',[]]))
            malformed=root/'batch-malformed'
            malformed.mkdir()
            (malformed/'complete.json').write_text('[')
            actual=snapshot(root,(0x400000,0x410000,[(0x401000,0x404000)]))
            self.assertEqual(actual['missing_executable'],['00403000'])
            self.assertEqual(actual['out_of_image'],['00500000'])
            self.assertEqual(actual['nonexecutable_in_image'],['00405000'])
            self.assertEqual(actual['trace_count'],2)
            self.assertEqual(len(actual['sources']),2)
            self.assertEqual(set(actual['skipped_incomplete']),{'batch-pending','batch-malformed'})


if __name__=='__main__': unittest.main()
