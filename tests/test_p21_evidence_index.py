#!/usr/bin/env python3
"""Self-contained stdlib tests; synthetic fixtures only, no compiler/process/network."""
import contextlib
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

# Do not write a pycache into the checkout when loading the new tool.
sys.dont_write_bytecode = True
SCRIPT = Path(__file__).resolve().parents[1] / 'scripts/p21-index-evidence.py'
SPEC = importlib.util.spec_from_file_location('p21_evidence_index', SCRIPT)
index = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(index)
HASH = 'a' * 64


class EvidenceIndexTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='p21-evidence-index-')
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name).resolve()
        self.rounds = self.root / index.ROUNDS
        self.rounds.mkdir(parents=True)
        # Deliberately differs from the real ARTIFACTS mapping. The raise must
        # never run; literal AST extraction must handle freeze's .suffix rule.
        self.put('scripts/p21-freeze-round.py',
                 "raise RuntimeError('freeze executed')\nARTIFACTS = {\n"
                 " 'image': 'uefi/new-image.img',\n"
                 " 'kernel': 'kernel/kernel.macho',\n"
                 " 'firmware': 'uefi/changed.fd',\n"
                 " 'kernel_validation': 'kernel/validation.json',\n}\n")
        self.mapping = index.artifact_mapping(index.Reader(self.root))
        for path in index.CLEANUPS:
            self.json(path, {'status': 'deleted', 'deleted': []})

    def put(self, path, content):
        p = self.root / path
        p.parent.mkdir(parents=True, exist_ok=True)
        if isinstance(content, bytes):
            p.write_bytes(content)
        else:
            p.write_text(content, encoding='utf-8')
        return p

    def json(self, path, content):
        return self.put(path, json.dumps(content))

    def manifest(self, name='20261101T000000Z-test', reconstructed=False,
                 declared=True, copy=True):
        base = index.ROUNDS / name
        (self.root / base).mkdir(exist_ok=True)
        artifacts = {}
        for key, rel in self.mapping.items():
            artifacts[key] = {'path': 'out/p21/candidate/' + rel,
                              'sha256': HASH, 'bytes': 3}
            if copy:
                self.put(base / (key + Path(rel).suffix), b'xyz')
        data = {'result': 'ROUND_RECONSTRUCTED' if reconstructed else 'ROUND_FROZEN',
                'reconstructed': reconstructed, 'artifacts_present': declared,
                'artifacts': artifacts, 'evidence': {}, 'boot_ids': []}
        self.json(base / 'manifest.json', data)
        return base, data

    def row(self, name=None):
        result = index.inventory(self.root)
        return result['rounds'][0] if name is None else next(
            r for r in result['rounds'] if r['directory'] == name)

    def snapshot(self):
        # Only synthetic fixture content; do not inspect the repository or raw device logs.
        return {str(p.relative_to(self.root)): hashlib.sha256(p.read_bytes()).hexdigest()
                for p in self.root.rglob('*') if p.is_file() and not p.is_symlink()}

    def test_mapping_is_literal_not_execution_or_copied_constants(self):
        self.assertEqual(self.mapping['image'], 'uefi/new-image.img')
        base, _ = self.manifest()
        self.assertEqual(self.row()['status'], 'complete-size-only')
        self.assertTrue((self.root / base / 'kernel_validation.json').is_file())

    def test_bad_mapping_refused(self):
        for text in ("ARTIFACTS = dict(image='x')", "ARTIFACTS = {'x': '../bad'}",
                     "ARTIFACTS = {'x': '/outside'}", "ARTIFACTS = {'x': 'a', 'x': 'b'}",
                     "ARTIFACTS = {'x': 'a'}\nARTIFACTS = {'y': 'b'}"):
            with self.subTest(text=text):
                self.put('scripts/p21-freeze-round.py', text)
                with self.assertRaises(index.InventoryError):
                    index.artifact_mapping(index.Reader(self.root))

    def test_manifest_claim_is_not_current_copy_or_hash_verification(self):
        _, _ = self.manifest(declared=False)
        row = self.row()
        self.assertFalse(row['declaration']['artifacts_present'])
        self.assertEqual(row['status'], 'complete-size-only')
        self.assertEqual(row['artifacts']['image']['original']['state'], 'missing')
        self.assertEqual(row['artifacts']['image']['frozen']['state'], 'present-size-match')
        rendered = index.render(index.inventory(self.root))
        self.assertIn('没有重新计算或验证任何', rendered)
        self.assertIn('boot IDs=-', rendered)
        self.assertNotIn('hash-verified', rendered)

    def test_partial_deleted_and_wrong_size(self):
        base, data = self.manifest()
        (self.root / base / 'image.img').unlink()
        self.put(base / 'firmware.fd', b'longer')
        row = self.row()
        self.assertEqual(row['status'], 'partial')
        self.assertEqual(row['copy_count'], 3)
        self.assertTrue(row['declaration']['artifacts_present'])
        self.assertEqual(row['artifacts']['firmware']['frozen']['state'], 'size-mismatch')
        # An existing overwritten candidate is never used to restore a missing frozen copy.
        self.put(data['artifacts']['image']['path'], b'xyz')
        row = self.row()
        self.assertEqual(row['artifacts']['image']['original']['state'], 'present-size-match')
        self.assertEqual(row['artifacts']['image']['frozen']['state'], 'missing')
        self.assertEqual(row['status'], 'partial')

    def test_reconstructed_hash_only_and_missing(self):
        base, data = self.manifest(reconstructed=True, declared=False, copy=False)
        row = self.row()
        self.assertTrue(row['declaration']['reconstructed'])
        self.assertEqual(row['status'], 'hash-only')
        data['artifacts'] = {}
        self.json(base / 'manifest.json', data)
        self.assertEqual(self.row()['status'], 'missing')

    def test_unknown_artifact_not_guessed_and_unknown_sizes_not_complete(self):
        base, data = self.manifest()
        data['artifacts']['kernel']['bytes'] = None
        data['artifacts']['payload_expanded'] = {'sha256': HASH}
        self.put(base / 'payload_expanded.bin', b'xyz')
        self.json(base / 'manifest.json', data)
        row = self.row()
        self.assertEqual(row['status'], 'partial')
        self.assertEqual(row['artifacts']['payload_expanded']['frozen']['state'], 'unmapped')
        self.assertEqual(row['artifacts']['kernel']['frozen']['state'], 'present-size-unknown')

    def test_111_directories_including_three_without_manifest(self):
        for i in range(108):
            self.manifest(name=f'20261101T{i:06d}Z-fixture', copy=False)
        for i in range(3):
            self.put(index.ROUNDS / f'no-manifest-{i}' / 'boot.json', '{}')
        self.put(index.ROUNDS / 'descriptor.json', '{}')
        data = index.inventory(self.root)
        self.assertEqual(len(data['rounds']), 111)
        missing = [r for r in data['rounds'] if r['manifest'] == 'missing']
        self.assertEqual(len(missing), 3)
        self.assertEqual(missing[0]['loose']['boot.json']['state'], 'present-size-unknown')
        self.assertIn('missing=3', index.render(data))
        self.assertIn('目录数 **111**', index.render(data))

    def test_duplicate_json_keys_and_malformed_rounds_are_visible(self):
        bad = index.ROUNDS / 'bad' / 'manifest.json'
        for value in ('{"artifacts":{},"artifacts":{}}', '{', '[]',
                      '{"artifacts":{"image":false}}', '{"evidence":[]}'):
            with self.subTest(value=value):
                self.put(bad, value)
                row = self.row()
                self.assertEqual(row['manifest'], 'invalid')
                self.assertEqual(row['status'], 'missing')
                self.assertIn('manifest invalid', index.render(index.inventory(self.root)))
        self.put(bad, '{"nested":{"a":1,"a":2}}')
        with self.assertRaisesRegex(index.InventoryError, 'duplicate JSON key'):
            index.Reader(self.root).json(bad)

    def test_json_bounds_utf8_depth_nodes_and_nonfinite(self):
        p = 'bounded.json'
        reader = index.Reader(self.root)
        self.put(p, b'x' * (index.MAX_BYTES + 1))
        with self.assertRaisesRegex(index.InventoryError, 'exceeds'):
            reader.json(p)
        self.put(p, b'\xff')
        with self.assertRaises(index.InventoryError):
            reader.json(p)
        self.put(p, '{"a":' + '[' * 70 + '0' + ']' * 70 + '}')
        with self.assertRaisesRegex(index.InventoryError, 'structure limit'):
            reader.json(p)
        self.json(p, {'a': [0] * 10})
        with patch.object(index, 'MAX_NODES', 5):
            with self.assertRaisesRegex(index.InventoryError, 'structure limit'):
                reader.json(p)
        for bad in ('NaN', 'Infinity', '-Infinity', '1e99999'):
            self.put(p, '{"a":' + bad + '}')
            with self.assertRaises(index.InventoryError):
                reader.json(p)

    def test_root_confined_regular_non_following_inputs(self):
        reader = index.Reader(self.root)
        for path in ('../outside', '/outside-repository'):
            self.assertEqual(reader.probe(path)['state'], 'unavailable')
        self.put('real.json', '{}')
        (self.root / 'link.json').symlink_to(self.root / 'real.json')
        self.assertEqual(reader.probe('link.json')['state'], 'unavailable')
        with self.assertRaises(index.InventoryError):
            reader.json('link.json')
        os.mkfifo(self.root / 'fifo.json')
        with self.assertRaises(index.InventoryError):
            reader.json('fifo.json')
        (self.rounds / 'unsafe').symlink_to(self.root / 'elsewhere')
        with self.assertRaisesRegex(index.InventoryError, 'symlink in rounds'):
            index.inventory(self.root)

    def test_lost_original_receipt_frozen_preserved_and_deleted_log_detail(self):
        base, data = self.manifest()
        retrieval = 'out/p21/persistent-logs/20261101T000000Z/retrieval.json'
        entry = {'path': retrieval, 'sha256': HASH, 'bytes': 20}
        data['evidence'] = {'retrieval': entry, 'boot_log': {
            'path': 'out/p21/gone/boot-attempt.json', 'bytes': 2, 'sha256': HASH}}
        self.json(base / 'manifest.json', data)
        self.put(base / 'retrieval.json', '{"boot_id":"0x1234"}')
        self.put(base / 'boot.json', '{}')
        logbase = str(Path(retrieval).parent)
        self.put(logbase + '/EFFECTIVE_EVIDENCE.md', 'retained summary')
        self.json(index.CLEANUPS[0], {'status': 'deleted', 'deleted': [
            {'path': logbase + '/window.bin', 'recorded_sha256': HASH}]})
        self.json(index.CLEANUPS[1], {'status': 'deleted', 'deleted': [
            {'path': logbase + '/decoded'}]})
        row = self.row()
        self.assertEqual(row['evidence']['boot_log']['original']['state'], 'missing')
        self.assertEqual(row['evidence']['boot_log']['frozen']['state'], 'present-size-match')
        log = row['logs']['retrieval']
        self.assertEqual(log['original']['state'], 'missing')
        self.assertIn('read (declared boot_id=0x1234)', log['metadata'])
        self.assertEqual(log['raw']['state'], 'missing')
        self.assertEqual(log['decoded']['state'], 'missing')
        self.assertIn('listed:', log['raw_cleanup'])
        self.assertIn('listed:', log['decoded_cleanup'])
        self.assertEqual(log['summaries']['EFFECTIVE_EVIDENCE.md']['state'], 'present-size-unknown')

    def test_numbered_retrievals_and_cleanup_unavailable(self):
        base, data = self.manifest(reconstructed=True, copy=False)
        for i in (1, 2):
            path = f'out/p21/persistent-logs/20261101T00000{i}Z/retrieval.json'
            data['evidence'][f'retrieval_{i}'] = {'path': path, 'sha256': HASH}
            self.json(path, {'boot_id': f'0x{i}'})
        self.json(base / 'manifest.json', data)
        self.put(index.CLEANUPS[0], '{"deleted":[],"deleted":[]}')
        row = self.row()
        self.assertEqual(len(row['logs']), 2)
        self.assertEqual(row['logs']['retrieval_1']['frozen']['state'], 'unmapped')
        self.assertIn('unknown', row['logs']['retrieval_1']['raw_cleanup'])

    def test_raw_decoded_summary_contents_never_read_or_recursed(self):
        base, data = self.manifest()
        path = 'out/p21/persistent-logs/20261101T000000Z/retrieval.json'
        data['evidence']['retrieval'] = {'path': path}
        self.json(base / 'manifest.json', data)
        self.json(path, {'boot_id': '0x1'})
        logbase = str(Path(path).parent)
        self.put(logbase + '/window.bin', b'not JSON')
        self.put(logbase + '/decoded/fifo-looking.bin', 'ignore me')
        self.put(logbase + '/EFFECTIVE_EVIDENCE.json', 'not JSON: existence only')
        self.put('out/p21/unreferenced/manifest.json', 'do not read')
        original = index.Reader.text

        def guarded(reader, value, *args, **kwargs):
            text = str(value)
            self.assertNotIn('window.bin', text)
            self.assertNotIn('/decoded', text)
            self.assertNotIn('EFFECTIVE_EVIDENCE', text)
            self.assertNotIn('unreferenced', text)
            return original(reader, value, *args, **kwargs)

        with patch.object(index.Reader, 'text', guarded):
            log = self.row()['logs']['retrieval']
        self.assertEqual(log['raw']['state'], 'present-size-unknown')
        self.assertEqual(log['decoded']['state'], 'present-dir')
        self.assertEqual(log['raw_cleanup'], 'not-listed')

    def test_standalone_does_not_freeze_or_inherit_device_result(self):
        self.manifest()
        name, base, receipt, retrieval = index.STANDALONE[0]
        self.json(receipt, {'result': 'OLD_DECLARATION', 'image_sha256': HASH})
        self.json(retrieval, {'boot_id': '0x123'})
        _, repro, preboot, _ = index.STANDALONE[2]
        self.json(preboot, {'result': 'OLD_OFFLINE_RESULT', 'candidate': 'out/p21/deleted-repro',
                            'image_sha256': HASH})
        self.put(Path(repro) / 'packaging.json', '{}')
        before = self.snapshot()
        data = index.inventory(self.root)
        self.assertEqual(before, self.snapshot())
        self.assertEqual(len(data['rounds']), 1)
        self.assertEqual([r['name'] for r in data['standalone']],
                         ['clean-verify', 'repro-check11', 'repro-check13'])
        self.assertEqual(data['standalone'][1]['directory']['state'], 'missing')
        self.assertEqual(data['standalone'][2]['artifacts']['image']['state']['state'], 'missing')
        self.assertIn('不是新 freeze', index.render(data))

    def test_default_stdout_has_no_file_changes_and_is_deterministic(self):
        self.manifest()
        self.put(index.ROUNDS / 'INDEX.md', 'old target')
        before = self.snapshot()
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(index.main([], root=self.root), 0)
        self.assertIn('每轮证据索引', stdout.getvalue())
        self.assertEqual(before, self.snapshot())
        self.assertEqual(stdout.getvalue(), index.render(index.inventory(self.root)))

    def test_explicit_output_reads_existing_and_only_changes_index(self):
        self.manifest()
        target = index.ROUNDS / 'INDEX.md'
        self.put(target, 'old derived target')
        before = self.snapshot()
        read = []
        original = index.Reader.text

        def tracking(reader, value, *args, **kwargs):
            result = original(reader, value, *args, **kwargs)
            read.append(reader.path(value))
            return result

        with patch.object(index.Reader, 'text', tracking), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(index.main(['--output', str(target)], root=self.root), 0)
        self.assertIn(self.root / target, read)
        after = self.snapshot()
        changed = [p for p in set(before) | set(after) if before.get(p) != after.get(p)]
        self.assertEqual(changed, [str(target)])
        mtime = (self.root / target).stat().st_mtime_ns
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(index.main(['--output', str(target)], root=self.root), 0)
        self.assertEqual((self.root / target).stat().st_mtime_ns, mtime)

    def test_output_refuses_evidence_unread_targets_and_symlinks(self):
        self.manifest()
        before = self.snapshot()
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(index.main(['--output', str(index.ROUNDS / 'new/manifest.json')],
                                        root=self.root), 1)
        self.assertEqual(before, self.snapshot())
        target = index.ROUNDS / 'INDEX.md'
        self.put(target, b'\xff')
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(index.main(['--output', str(target)], root=self.root), 1)
        self.assertEqual((self.root / target).read_bytes(), b'\xff')
        (self.root / target).unlink()
        self.put('do-not-overwrite.md', 'protected')
        (self.root / target).symlink_to(self.root / 'do-not-overwrite.md')
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(index.main(['--output', str(target)], root=self.root), 1)
        self.assertEqual((self.root / 'do-not-overwrite.md').read_text(), 'protected')

    def test_new_explicit_index_and_markdown_escaping(self):
        base, data = self.manifest(name='round|with`markup')
        data['boot_ids'] = ['<bad>\nnew-line']
        self.json(base / 'manifest.json', data)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(index.main(['--output', str(index.ROUNDS / 'INDEX.md')],
                                        root=self.root), 0)
        output = (self.rounds / 'INDEX.md').read_text()
        self.assertIn('round&#124;with&#96;markup', output)
        self.assertIn('&lt;bad&gt; new-line', output)


if __name__ == '__main__':
    unittest.main()
