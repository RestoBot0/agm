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
    # Same-named component files are distinct modules in sys.modules.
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
        "sentinel = types.ModuleType('ppm_backend'); sentinel.tag = 'user-app'; "
        "sys.modules['ppm_backend'] = sentinel; "
        "before = list(sys.path); "
        "from agm.v1 import agm_t; "
        "assert agm_t.decode(agm_t.encode(b'abc' * 500)) == b'abc' * 500; "
        "assert sys.modules['ppm_backend'] is sentinel; "
        "assert sys.path == before"
    )
    subprocess.run([sys.executable, "-c", code], check=True, cwd=_REPO_ROOT)


def test_unknown_attribute_raises_attribute_error():
    import agm.v2 as v2
    with pytest.raises(AttributeError):
        _ = v2.does_not_exist
    with pytest.raises(ImportError):
        importlib.import_module("agm.v3")


@pytest.mark.parametrize(
    ("component", "code"),
    [
        (
            "versions/v1/unified",
            "import agm_codec, numpy as np; "
            "a = (np.random.RandomState(0).rand(48, 48, 3) * 255).astype('uint8'); "
            "assert np.array_equal(a, agm_codec.decode(agm_codec.encode(a, 100))); "
            "assert agm_codec.decode(agm_codec.encode(a, 85)).shape == a.shape",
        ),
        (
            "versions/v1/agm-p",
            "import agm_p, numpy as np; "
            "a = (np.random.RandomState(1).rand(48, 48, 3) * 255).astype('uint8'); "
            "assert agm_p.decode(agm_p.encode(a, 70)).shape == a.shape",
        ),
        (
            "versions/v2/agm-l",
            "import agm_codec, numpy as np; "
            "a = (np.random.RandomState(2).rand(32, 40, 4) * 255).astype('uint8'); "
            "assert np.array_equal(a, agm_codec.decode(agm_codec.encode_reftile(a, tile=(16, 16), threads=1)))",
        ),
        (
            "versions/v2/agm-p",
            "import agm_codec, numpy as np; "
            "a = (np.random.RandomState(0).rand(64, 64, 3) * 255).astype('uint8'); "
            "assert agm_codec.decode(agm_codec.encode(a, 60)).shape == a.shape; "
            "g = (np.arange(128 * 128) % 256).astype('uint8').reshape(128, 128); "
            "assert np.array_equal(g, agm_codec.decode(agm_codec.encode(g, 100)))",
        ),
    ],
)
def test_standalone_component_imports_without_repo_root_on_path(component, code):
    """Each component still imports and round-trips from its own directory alone."""
    import os

    env = {k: v for k, v in os.environ.items() if k != "PYTHONPATH"}
    subprocess.run([sys.executable, "-c", code], check=True, cwd=_REPO_ROOT / component, env=env)
