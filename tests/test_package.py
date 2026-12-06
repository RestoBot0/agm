"""Public `agm` Python namespace: lazy loading, no collisions, no sys.path pollution."""

import importlib
import subprocess
import sys
from pathlib import Path

import numpy as np
import pytest

_REPO_ROOT = Path(__file__).resolve().parents[1]


def test_lazy_import_does_not_load_components():
    code = (
        "import sys, agm; "
        "assert 'agm.v1' not in sys.modules and 'agm.v2' not in sys.modules; "
        "assert not any(k.startswith('agm._components.') for k in sys.modules)"
    )
    subprocess.run([sys.executable, "-c", code], check=True, cwd=_REPO_ROOT)


def test_all_components_coexist_without_collisions():
    import agm
    from agm import v1, v2
    from agm.v1 import agm_p as p1, agm_t, unified
    from agm.v2 import agm_l as l2, agm_p as p2

    assert agm.v1 is v1 and agm.v2 is v2
    # Same-named upstream files are distinct modules in sys.modules.
    assert unified is not p2 and unified is not l2 and p2 is not l2
    assert len({unified.__name__, l2.__name__, p2.__name__, p1.__name__, agm_t.__name__}) == 5

    img = np.arange(48, dtype=np.uint8).reshape(4, 4, 3)
    assert np.array_equal(unified.decode(v1.encode(img, quality=100)), img)
    assert np.array_equal(l2.decode(l2.encode_reftile(img, tile=(4, 4), threads=1)), img)
    assert v1.get_info(v1.encode(img, quality=100))["magic"] == "AGML"
    assert agm_t.decode(agm_t.encode(b"namespace test")) == b"namespace test"


def test_agmt_does_not_clobber_generic_backend_module():
    code = (
        "import sys, types; "
        "sentinel = types.ModuleType('backend'); sentinel.tag = 'user-app'; "
        "sys.modules['backend'] = sentinel; "
        "before = list(sys.path); "
        "from agm.v1 import agm_t; "
        "assert agm_t.decode(agm_t.encode(b'abc' * 500)) == b'abc' * 500; "
        "assert sys.modules['backend'] is sentinel; "
        "assert sys.path == before"
    )
    subprocess.run([sys.executable, "-c", code], check=True, cwd=_REPO_ROOT)


def test_unknown_attribute_raises_attribute_error():
    import agm.v2 as v2
    with pytest.raises(AttributeError):
        _ = v2.does_not_exist
    with pytest.raises(ImportError):
        importlib.import_module("agm.v3")
