"""Rebuild the DKSH seed after a fragment codegen change: deko-training.py pack-dksh of the seed and an Eden
cold boot's dksh_local.bin, then drop the stage records that boot never looked up (stale WGSL keys)
and the shaders no record references. The boot preload looks up every recipe's stages, so its session
stages.bin (hits) plus dksh_local.bin (misses) is the live set.

  python builder/deko-seed-prune.py OUT.bin SEED.bin LOCAL.bin SESSION_STAGES.bin"""
import sys, struct, zlib, json, importlib.util
from pathlib import Path
spec = importlib.util.spec_from_file_location('dt', Path(__file__).with_name('deko-training.py'))
dt = importlib.util.module_from_spec(spec); spec.loader.exec_module(dt)
out, seed, local, session = sys.argv[1:5]
dt.pack_dksh(out, [seed, local])
compiler, records, _ = dt.read_dksh(out)
live = {k for path in (local, session) for k, kind, p in dt.read_dksh(path)[1] if k[0] == 'named'}
kept_named, refs = [], set()
for k, kind, p in records:
    if k[0] != 'named': continue
    if kind == dt.KIND_STAGE and k not in live: continue
    n = p[1]; kept_named.append((kind, p)); refs.add((p[0], p[2 + n:2 + n + 8]))
shaders = [(kind, p) for k, kind, p in records if k[0] == 'shader' and (k[1], k[2]) in refs]
modules = [(kind, p) for k, kind, p in records if k[0] == 'module']
body = bytearray(dt.HEADER.pack(b'SWDK', 1, compiler))
for kind, p in shaders + modules + kept_named:
    body += dt.RECORD.pack(kind, len(p), zlib.crc32(p, zlib.crc32(bytes([kind])))) + p
open(out, 'wb').write(body)
allsh = sum(1 for k, *_ in records if k[0] == 'shader'); alln = sum(1 for k, *_ in records if k[0] == 'named')
import hashlib
summary = {'compiler_id': f'{compiler:016x}', 'shaders': len(shaders), 'shaders_before_prune': allsh,
           'binding_records': len(kept_named), 'binding_records_before_prune': alln, 'live_keys': len(live),
           'bytes': len(body), 'sha256': hashlib.sha256(body).hexdigest(), 'inputs': [seed, local, session]}
Path(out).with_suffix('.json').write_text(json.dumps(summary, indent=2) + chr(10), encoding='utf-8')
print(json.dumps(summary))
