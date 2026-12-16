#!/usr/bin/env python3
"""Read-only P21 evidence inventory; only --output writes the derived INDEX.md.

Never imports/executes the freeze tool, hashes artifacts, or creates evidence.
Only the rounds' immediate children and explicitly referenced paths are examined.
"""
import argparse
import ast
from collections import Counter
import json
import os
from pathlib import Path
import re
import stat
import sys

ROOT = Path(__file__).resolve().parents[1]
ROUNDS = Path('out/p21/gpu-cp/rounds')
MAX_BYTES = 4 * 1024 * 1024
MAX_DEPTH = 64
MAX_NODES = 100000
MAX_ROUNDS = 512
MAX_RECORDS = 256
SHA256 = re.compile(r'^[0-9a-fA-F]{64}$')
CLEANUPS = (
    'out/old-log-window-cleanup-20261113.json',
    'out/old-log-decoded-cleanup-20261113.json',
)
# Standalone references, not new frozen rounds or new validation receipts.
STANDALONE = (
    ('clean-verify', 'out/p21/p21-clean-verify-20261107',
     'out/p21/p21-clean-verify-20261107/gate-20261107T151309Z.json',
     'out/p21/persistent-logs/20261107T151747Z/retrieval.json'),
    ('repro-check11', 'out/repro-check-20261111',
     'out/repro-check-20261111/preboot.log', None),
    ('repro-check13', 'out/repro-check-20261113',
     'out/repro-check-20261113/preboot.log', None),
)


class InventoryError(ValueError):
    pass


class Reader:
    """Bounded, regular-file reads and non-following, root-confined stat probes."""
    def __init__(self, root):
        self.root = Path(root).resolve()

    def path(self, value):
        if not isinstance(value, (str, Path)) or not str(value):
            raise InventoryError('missing/invalid path')
        p = Path(value)
        if '..' in p.parts:
            raise InventoryError('parent traversal refused')
        if p.is_absolute():
            try:
                p = p.relative_to(self.root)
            except ValueError as exc:
                raise InventoryError('path outside repository refused') from exc
        return self.root / p

    def safe_path(self, value):
        p = self.path(value)
        current = self.root
        for part in p.relative_to(self.root).parts:
            current /= part
            try:
                mode = current.lstat().st_mode
            except FileNotFoundError:
                break
            if stat.S_ISLNK(mode):
                raise InventoryError('symlink refused')
        return p

    def probe(self, value, expected=None, directory=False):
        try:
            p = self.safe_path(value)
            s = p.lstat()
            if directory:
                return {'state': 'present-dir' if stat.S_ISDIR(s.st_mode)
                        else 'not-directory'}
            if not stat.S_ISREG(s.st_mode):
                return {'state': 'not-regular'}
            if expected is None:
                state = 'present-size-unknown'
            elif isinstance(expected, bool) or not isinstance(expected, int) or expected < 0:
                state = 'present-size-invalid'
            else:
                state = 'present-size-match' if s.st_size == expected else 'size-mismatch'
            return {'state': state, 'bytes': s.st_size}
        except FileNotFoundError:
            return {'state': 'missing'}
        except (InventoryError, OSError) as exc:
            return {'state': 'unavailable', 'error': str(exc)}

    def text(self, value, limit=MAX_BYTES):
        p = self.safe_path(value)
        flags = os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW
        fd = os.open(p, flags)
        with os.fdopen(fd, 'rb') as f:
            s = os.fstat(f.fileno())
            if not stat.S_ISREG(s.st_mode):
                raise InventoryError('not a regular file')
            if s.st_size > limit:
                raise InventoryError(f'file exceeds {limit} bytes')
            data = f.read(limit + 1)
        if len(data) > limit:
            raise InventoryError(f'file exceeds {limit} bytes')
        try:
            return data.decode('utf-8')
        except UnicodeError as exc:
            raise InventoryError('file is not UTF-8') from exc

    def json(self, value):
        def pairs(items):
            result = {}
            for key, item in items:
                if key in result:
                    raise InventoryError(f'duplicate JSON key: {key}')
                result[key] = item
            return result

        def constant(value):
            raise InventoryError(f'non-finite JSON value: {value}')

        try:
            result = json.loads(self.text(value), object_pairs_hook=pairs,
                                parse_constant=constant)
            pending = [(result, 0)]
            count = 0
            while pending:
                item, depth = pending.pop()
                count += 1
                if count > MAX_NODES or depth > MAX_DEPTH:
                    raise InventoryError('JSON structure limit exceeded')
                if isinstance(item, dict):
                    pending.extend((v, depth + 1) for v in item.values())
                elif isinstance(item, list):
                    pending.extend((v, depth + 1) for v in item)
                elif isinstance(item, float) and not (-float('inf') < item < float('inf')):
                    raise InventoryError('non-finite JSON number')
            if not isinstance(result, dict):
                raise InventoryError('JSON root must be an object')
            return result
        except (OSError, UnicodeError, ValueError, RecursionError) as exc:
            raise InventoryError(str(exc)) from exc


def artifact_mapping(reader):
    """Use precisely freeze's name + candidate-relative suffix convention."""
    try:
        tree = ast.parse(reader.text('scripts/p21-freeze-round.py', 128 * 1024))
        assignments = [node.value for node in tree.body
                       if isinstance(node, ast.Assign) and any(
                           isinstance(t, ast.Name) and t.id == 'ARTIFACTS'
                           for t in node.targets)]
        if len(assignments) != 1 or not isinstance(assignments[0], ast.Dict):
            raise InventoryError('exactly one literal ARTIFACTS dict required')
        keys = [ast.literal_eval(k) for k in assignments[0].keys]
        if len(set(keys)) != len(keys):
            raise InventoryError('duplicate ARTIFACTS key')
        mapping = ast.literal_eval(assignments[0])
        if not mapping or len(mapping) > MAX_RECORDS:
            raise InventoryError('ARTIFACTS size invalid')
        for name, rel in mapping.items():
            if (not isinstance(name, str) or not re.fullmatch(r'[a-z_]+', name)
                    or not isinstance(rel, str) or Path(rel).is_absolute()
                    or '..' in Path(rel).parts):
                raise InventoryError('ARTIFACTS name/path invalid')
        return mapping
    except (SyntaxError, TypeError, ValueError, RecursionError) as exc:
        raise InventoryError(f'freeze ARTIFACTS: {exc}') from exc


def has_hash(entry):
    return isinstance(entry, dict) and isinstance(entry.get('sha256'), str) and bool(
        SHA256.fullmatch(entry['sha256']))


def records(value, label):
    if not isinstance(value, dict) or len(value) > MAX_RECORDS:
        raise InventoryError(f'{label} must be a bounded object')
    return value


def copy_reference(reader, entry, frozen=None):
    entry = entry if isinstance(entry, dict) else {}
    original = reader.probe(entry.get('path'), entry.get('bytes'))
    copy = reader.probe(frozen, entry.get('bytes')) if frozen else {'state': 'unmapped'}
    return {'path': entry.get('path'), 'hash': entry.get('sha256'),
            'original': original, 'frozen': copy}


def read_cleanups(reader):
    result = []
    for path in CLEANUPS:
        info = {'path': path, 'deleted': set()}
        try:
            data = reader.json(path)
            deleted = data.get('deleted')
            if not isinstance(deleted, list) or len(deleted) > 10000:
                raise InventoryError('cleanup deleted must be a bounded list')
            for entry in deleted:
                if not isinstance(entry, dict):
                    raise InventoryError('invalid cleanup entry')
                # Validate only listed paths; do not scan/probe the deleted tree.
                p = reader.path(entry.get('path'))
                info['deleted'].add(str(p.relative_to(reader.root)))
            info['state'] = 'read'
            info['declared_status'] = data.get('status')
        except InventoryError as exc:
            info.update(state='unavailable', error=str(exc))
            info['deleted'].clear()
        result.append(info)
    return result


def cleanup_status(path, cleanups):
    listed = [c['path'] for c in cleanups if path in c['deleted']]
    if listed:
        return 'listed: ' + ', '.join(listed)
    if any(c['state'] != 'read' for c in cleanups):
        return 'unknown (cleanup list unavailable)'
    return 'not-listed'


def log_inventory(reader, entry, frozen, cleanups):
    ref = copy_reference(reader, entry, frozen)
    ref['metadata'] = 'not-read'
    # Prefer original metadata, otherwise use the frozen metadata, never raw/decoded.
    source = entry.get('path') if isinstance(entry, dict) else None
    if not ref['original']['state'].startswith('present-'):
        source = frozen if ref['frozen']['state'].startswith('present-') else None
    if source:
        try:
            data = reader.json(source)
            ref['metadata'] = 'read (declared boot_id=' + str(data.get('boot_id')) + ')'
        except InventoryError as exc:
            ref['metadata'] = 'invalid: ' + str(exc)
    try:
        p = reader.path(entry.get('path'))
        rel = p.relative_to(reader.root)
        if (len(rel.parts) != 5 or rel.parts[:3] != ('out', 'p21', 'persistent-logs')
                or rel.name != 'retrieval.json'):
            raise InventoryError('not a standard persistent-log retrieval path')
        base = rel.parent
    except (InventoryError, AttributeError, ValueError) as exc:
        ref['log_error'] = str(exc)
        return ref
    raw, decoded = str(base / 'window.bin'), str(base / 'decoded')
    ref.update(raw=reader.probe(raw), decoded=reader.probe(decoded, directory=True),
               raw_cleanup=cleanup_status(raw, cleanups),
               decoded_cleanup=cleanup_status(decoded, cleanups),
               summaries={name: reader.probe(base / name) for name in
                          ('EFFECTIVE_EVIDENCE.json', 'EFFECTIVE_EVIDENCE.md',
                           'DIAGNOSTIC_OVERVIEW.md')})
    return ref


def round_inventory(reader, directory, mapping, cleanups):
    row = {'directory': directory.name, 'artifacts': {}, 'evidence': {}, 'logs': {},
           'status': 'missing', 'manifest': 'missing'}
    path = directory / 'manifest.json'
    if reader.probe(path)['state'] == 'missing':
        # Preserve incomplete freeze attempts: no manifest invented from receipts.
        row['loose'] = {name: reader.probe(directory / name) for name in
                        ('boot.json', 'boot.log', 'monitor.json', 'monitor.log', 'retrieval.json')}
        return row
    try:
        manifest = reader.json(path)
        row.update(manifest='read', declaration=manifest)
        artifacts = records(manifest.get('artifacts', {}), 'artifacts')
        evidence = records(manifest.get('evidence', {}), 'evidence')
        if any(not isinstance(entry, dict) for entry in artifacts.values()):
            raise InventoryError('artifact entries must be objects')
        for name in sorted(set(mapping) | set(artifacts)):
            frozen = directory / (name + Path(mapping[name]).suffix) if name in mapping else None
            row['artifacts'][name] = copy_reference(reader, artifacts.get(name), frozen)
        copies = [row['artifacts'][name]['frozen']['state'] for name in mapping]
        present = sum(s.startswith('present-') or s == 'size-mismatch' for s in copies)
        row['copy_count'] = present
        if all(s == 'present-size-match' for s in copies):
            row['status'] = 'complete-size-only'
        elif present:
            row['status'] = 'partial'
        elif any(has_hash(entry) for entry in artifacts.values()):
            row['status'] = 'hash-only'
        else:
            row['status'] = 'missing'
        for key, entry in evidence.items():
            if key == 'retrieval_summary':
                continue
            if not isinstance(entry, dict):
                row['evidence'][key] = {'error': 'invalid evidence entry'}
                continue
            base = {'boot_log': 'boot', 'monitor_log': 'monitor', 'retrieval': 'retrieval'}.get(key)
            src = entry.get('path')
            suffix = Path(src).suffix if isinstance(src, str) else ''
            frozen = directory / (base + suffix) if base else None
            ref = copy_reference(reader, entry, frozen)
            row['evidence'][key] = ref
            if key == 'retrieval' or key.startswith('retrieval_'):
                row['logs'][key] = log_inventory(reader, entry, frozen, cleanups)
        # Only gate file existence, not gate success or its image binding.
        gates = sorted(p.name for p in directory.iterdir()
                       if re.fullmatch(r'gate-\d{8}T\d{6}Z\.json', p.name))
        row['gates'] = {name: reader.probe(directory / name) for name in gates}
        row['pins'] = reader.probe(directory / 'check-firmware-pins.log')
    except (InventoryError, OSError) as exc:
        row.update(manifest='invalid', status='missing', error=str(exc))
    return row


def standalone_inventory(reader, name, base, receipt, retrieval, mapping, cleanups):
    row = {'name': name, 'base': base, 'directory': reader.probe(base, directory=True),
           'receipt': receipt, 'receipt_state': reader.probe(receipt), 'artifacts': {}}
    try:
        data = reader.json(receipt)
        row['declared_result'] = data.get('result')
        row['declared_hashes'] = {k: v for k, v in data.items()
                                  if k.endswith('_sha256') and isinstance(v, str)}
        # Repro receipt points to a separately cleaned candidate, NOT the log directory.
        candidate = base if name == 'clean-verify' else data.get('candidate')
        if isinstance(candidate, str):
            for key in ('image', 'kernel', 'firmware'):
                value = str(Path(candidate) / mapping[key])
                row['artifacts'][key] = {'path': value, 'state': reader.probe(value)}
    except InventoryError as exc:
        row['error'] = str(exc)
    if name == 'clean-verify':
        boot = Path(base) / 'logs/boot-once-20261107T151327Z'
        row['boot_refs'] = {str(boot / file): reader.probe(boot / file) for file in
                            ('boot-attempt.json', 'monitor.json', 'result.json')}
    else:
        row['build_refs'] = {str(Path(base) / file): reader.probe(Path(base) / file)
                             for file in ('kernel-source-build.json', 'packaging.json',
                                          'check-firmware-pins.log')}
    if retrieval:
        row['log'] = log_inventory(reader, {'path': retrieval}, None, cleanups)
    return row


def inventory(root):
    reader = Reader(root)
    mapping = artifact_mapping(reader)
    rounds = reader.safe_path(ROUNDS)
    if reader.probe(ROUNDS, directory=True)['state'] != 'present-dir':
        raise InventoryError('rounds directory unavailable')
    # No recursive walk, candidate scan, log-tree scan, or backup scan.
    directories = []
    for child in rounds.iterdir():
        mode = child.lstat().st_mode
        if stat.S_ISLNK(mode):
            raise InventoryError(f'symlink in rounds refused: {child.name}')
        if stat.S_ISDIR(mode):
            directories.append(child)
            if len(directories) > MAX_ROUNDS:
                raise InventoryError('round directory limit exceeded')
    cleanups = read_cleanups(reader)
    return {'mapping': mapping, 'cleanups': cleanups,
            'rounds': [round_inventory(reader, p, mapping, cleanups)
                       for p in sorted(directories, key=lambda p: p.name)],
            'standalone': [standalone_inventory(reader, *ref, mapping, cleanups)
                           for ref in STANDALONE]}


def cell(value):
    text = str(value) if value is not None else '-'
    return text.replace('&', '&amp;').replace('<', '&lt;').replace('>', '&gt;').replace(
        '|', '&#124;').replace('`', '&#96;').replace('\n', ' ').replace('\r', ' ')


def state(probe):
    text = probe['state']
    if 'bytes' in probe:
        text += f" ({probe['bytes']} B)"
    if 'error' in probe:
        text += ': ' + probe['error']
    return text


def ref_text(ref):
    if 'error' in ref:
        return ref['error']
    return ('original=' + state(ref['original']) + '; frozen=' + state(ref['frozen']))


def log_lines(ref):
    lines = ['- retrieval: ' + cell(ref_text(ref)) + '; metadata=' + cell(ref['metadata'])]
    if 'log_error' in ref:
        return lines + ['- raw/decoded/summary: unknown; ' + cell(ref['log_error'])]
    lines += ['- raw: ' + cell(state(ref['raw'])) + '; cleanup=' + cell(ref['raw_cleanup']),
              '- decoded: ' + cell(state(ref['decoded'])) + '; cleanup=' + cell(ref['decoded_cleanup']),
              '- summary: ' + '; '.join(cell(n) + '=' + cell(state(s))
                                        for n, s in ref['summaries'].items())]
    return lines


def render(data):
    rows = data['rounds']
    counts = Counter(r['status'] for r in rows)
    manifests = Counter(r['manifest'] for r in rows)
    lines = ['# GPU/CP 每轮证据索引（派生）', '',
             '由 `scripts/p21-index-evidence.py` 生成；历史 manifest 与证据未修改。', '',
             '**仅存在性和 size 检查；没有重新计算或验证任何 artifact/日志 SHA-256。**',
             'manifest 的声明不等于当前副本状态；原候选路径即使存在，也可能已被替换。',
             '`complete-size-only` 仅表示 ARTIFACTS 全部冻结副本的大小匹配，不表示哈希、gate、启动或硬件验证通过。',
             '`partial` 表示部分副本存在、size 不匹配或 size 未知；`hash-only` 表示无映射副本但有合法格式的声明哈希；',
             '`missing` 表示没有可用副本/哈希或 manifest 不可读。`reconstructed` 独立保留为历史声明。',
             '`boot IDs=-` 仅表示 manifest 未声明 ID，不能推断未启动。decoded 只检查目录，不证明内容完整。',
             '清理清单是历史声明；摘要不能完整恢复已删除的 raw/decoded。索引不是新成功/gate/boot 记录。', '',
             f"目录数 **{len(rows)}**；manifest: " + ', '.join(f'{k}={v}' for k, v in sorted(manifests.items())) + '。',
             '当前副本分类: ' + ', '.join(f'{k}={v}' for k, v in sorted(counts.items())) + '。', '',
             '| 目录 | manifest 类型声明 / artifacts_present 声明 | 当前副本状态 | boot IDs（声明） | image / kernel / firmware SHA 前12位（未验证） | gate 副本数 |',
             '|---|---|---|---|---|---|']
    for row in rows:
        m = row.get('declaration', {}) if row['manifest'] == 'read' else {}
        hashes = [m.get('artifacts', {}).get(k, {}).get('sha256') for k in
                  ('image', 'kernel', 'firmware')]
        hashes = [h[:12] if isinstance(h, str) else '-' for h in hashes]
        ids = m.get('boot_ids')
        ids = ', '.join(str(i) for i in ids) if isinstance(ids, list) else '-'
        declaration = (str(m.get('result')) + ' / reconstructed=' + str(m.get('reconstructed'))
                       + ' / artifacts_present=' + str(m.get('artifacts_present'))
                       if row['manifest'] == 'read' else row['manifest'])
        current = row['status'] + f" ({row.get('copy_count', 0)}/{len(data['mapping'])})"
        lines.append('| ' + ' | '.join(cell(v) for v in
                     (row['directory'], declaration, current, ids or '-', ' / '.join(hashes),
                      sum(s['state'].startswith('present-') for s in row.get('gates', {}).values()))) + ' |')
    lines += ['', '## 独立引用（不是新 freeze）', '',
              'clean-verify 的设备结果以原回执、日志和用户报告为准；此处不重新宣告成功。',
              'repro-check11/13 是单独离线引用，不继承 clean-verify 的设备验证；不存在的路径不搜索替代。']
    for row in data['standalone']:
        lines += ['', '### ' + cell(row['name']), '',
                  '- 目录: ' + cell(row['base']) + ' — ' + cell(state(row['directory'])),
                  '- 原 receipt: ' + cell(row['receipt']) + ' — ' + cell(state(row['receipt_state']))]
        if 'declared_result' in row:
            lines.append('- receipt 历史 result（不重新验证）: ' + cell(row['declared_result']))
        if 'error' in row:
            lines.append('- receipt 未读取: ' + cell(row['error']))
        for key, value in row.get('declared_hashes', {}).items():
            lines.append('- 声明 ' + cell(key) + ': ' + cell(value) + '（未验证）')
        for key, value in row['artifacts'].items():
            lines.append('- ' + cell(key) + ': ' + cell(value['path']) + ' — ' + cell(state(value['state'])))
        for key in ('build_refs', 'boot_refs'):
            for path, probe in row.get(key, {}).items():
                lines.append('- 原引用: ' + cell(path) + ' — ' + cell(state(probe)))
        if 'log' in row:
            lines += log_lines(row['log'])
    lines += ['', '## 清理清单引用', '']
    for c in data['cleanups']:
        lines.append('- ' + cell(c['path']) + ': ' + cell(c['state'])
                     + f"; listed={len(c['deleted'])}; declared_status=" + cell(c.get('declared_status'))
                     + ('; ' + cell(c['error']) if 'error' in c else ''))
    lines += ['', '## 逐轮存在性明细', '',
              '下列 original 与 frozen 分列；原引用丢失但冻结副本保留不算证据全部丢失。',
              '未映射的历史 artifact/evidence 名称保留声明，不猜测副本文件名。']
    for row in rows:
        lines += ['', '### ' + cell(row['directory']), '']
        if 'error' in row:
            lines.append('- manifest invalid: ' + cell(row['error']))
        if row['manifest'] != 'read':
            lines.append('- manifest=' + cell(row['manifest']) + '；不从零散回执推造一轮。')
            for name, probe in row.get('loose', {}).items():
                lines.append('- ' + cell(name) + ': ' + cell(state(probe)))
            continue
        lines += ['| artifact | SHA-256 声明（未验证） | original ref | frozen copy |',
                  '|---|---|---|---|']
        for name, ref in row['artifacts'].items():
            lines.append('| ' + ' | '.join(cell(v) for v in
                         (name, ref['hash'], str(ref['path']) + ': ' + state(ref['original']),
                          state(ref['frozen']))) + ' |')
        for key, ref in row['evidence'].items():
            lines.append('- ' + cell(key) + ': ' + cell(ref.get('path')) + '; ' + cell(ref_text(ref)))
        lines.append('- gate copies（仅存在性）: ' + (', '.join(cell(n) + '=' + cell(state(s))
                     for n, s in row.get('gates', {}).items()) or 'none'))
        lines.append('- pins copy（不验证内容）: ' + cell(state(row['pins'])))
        for key, ref in row['logs'].items():
            lines.append('- log reference: ' + cell(key) + ' / ' + cell(ref['path']))
            lines += log_lines(ref)
    lines += ['', '## 范围与复现', '',
              '仅枚举 rounds 一级目录，读取有界 JSON、freeze 的 ARTIFACTS literal 与明确引用的清理/独立记录；',
              '不递归重扫其他目录，不读取 artifact/raw/decoded 内容，不调用 freeze、compiler、subprocess、网络或设备。',
              '默认 stdout；只有显式 `--output out/p21/gpu-cp/rounds/INDEX.md` 才更新此派生文档，已有目标先读。',
              '详情见 `docs/EVIDENCE_INDEX.md`。']
    return '\n'.join(lines) + '\n'


def write_output(reader, output, content):
    target = reader.safe_path(output)
    if target != reader.root / ROUNDS / 'INDEX.md':
        raise InventoryError('--output may only update out/p21/gpu-cp/rounds/INDEX.md')
    encoded = content.encode('utf-8')
    if len(encoded) > MAX_BYTES:
        raise InventoryError('derived index exceeds output limit')
    try:
        # Read existing target before writing; never overwrite an unread target.
        old = reader.text(target)
    except FileNotFoundError:
        old = None
    if old == content:
        return
    flags = os.O_WRONLY | os.O_NOFOLLOW | os.O_NONBLOCK
    flags |= os.O_CREAT | os.O_EXCL if old is None else 0
    fd = os.open(target, flags, 0o644)
    with os.fdopen(fd, 'wb') as f:
        if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
            raise InventoryError('output must be a regular file')
        f.truncate(0)
        f.write(encoded)


def main(argv=None, root=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--output', help='explicit derived INDEX.md path; default: stdout')
    args = ap.parse_args(argv)
    root = ROOT if root is None else root
    try:
        data = inventory(root)
        content = render(data)
        if args.output:
            write_output(Reader(root), args.output, content)
            print(f"Derived index: {len(data['rounds'])} directories; "
                  'existence/size only, hashes NOT verified.', file=sys.stderr)
        else:
            sys.stdout.write(content)
        return 0
    except (InventoryError, OSError) as exc:
        print(f'evidence index: {exc}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
