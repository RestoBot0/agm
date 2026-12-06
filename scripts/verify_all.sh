#!/bin/sh
# One-shot build + smoke verification for all components in the repository.
# Adapted from AGMCONTEXT's VERIFY_ALL.sh to the versions/v1/* and versions/v2/* layout.
# Usage: PYTHON=/path/to/python3 sh scripts/verify_all.sh
set -eu
ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
PYTHON=${PYTHON:-python3}

echo "== AGM V1 unified (AGM-L + AGM-P) =="
( cd "$ROOT/versions/v1/unified" && make -s && "$PYTHON" -c "
import agm_codec, numpy as np
a = (np.random.RandomState(0).rand(48, 48, 3) * 255).astype('uint8')
assert np.array_equal(a, agm_codec.decode(agm_codec.encode(a, 100)))
b = agm_codec.decode(agm_codec.encode(a, 85))
assert b.shape == a.shape
print('  V1 lossless exact + lossy RGB ok')
" )

echo "== AGM-P V1 standalone =="
( cd "$ROOT/versions/v1/agm-p" && make -s && "$PYTHON" -c "
import agm_p, numpy as np
a = (np.random.RandomState(1).rand(48, 48, 3) * 255).astype('uint8')
b = agm_p.decode(agm_p.encode(a, 70)); assert b.shape == a.shape; print('  lossy RGB ok')
" )

echo "== AGM-T Lite V1 (general file compressor) =="
( cd "$ROOT/versions/v1/agm-t" && make -s test PYTHON="$PYTHON" )

echo "== AGM-L V2 (implementation 2.3ex) =="
( cd "$ROOT/versions/v2/agm-l" && make -s && PYTHONPATH="$ROOT" "$PYTHON" -m unittest discover -s "$ROOT/tests/agm_l2" )

echo "== AGM-P V2 (AGM-P2) =="
( cd "$ROOT/versions/v2/agm-p" && make -s && "$PYTHON" -c "
import agm_codec, numpy as np
a = (np.random.RandomState(0).rand(64, 64, 3) * 255).astype('uint8')
s = agm_codec.encode(a, 60); b = agm_codec.decode(s)
assert b.shape == a.shape; print('  lossy RGB ok', len(s), 'B')
g = (np.arange(128 * 128) % 256).astype('uint8').reshape(128, 128)
assert np.array_equal(g, agm_codec.decode(agm_codec.encode(g, 100))); print('  q100 gray exact')
" )

echo "== Python namespace (import agm) =="
( cd "$ROOT" && "$PYTHON" -c "
import numpy as np
from agm.v1 import unified, agm_p, agm_t
from agm.v2 import agm_l, agm_p as p2
x = np.arange(48, dtype=np.uint8).reshape(4, 4, 3)
assert np.array_equal(agm_l.decode(agm_l.encode_reftile(x, threads=1)), x)
assert agm_t.decode(agm_t.encode(b'ok')) == b'ok'
print('  agm.v1 + agm.v2 namespace ok')
" )

echo "ALL DONE"
