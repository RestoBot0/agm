# AGM Releases (`versions/`)

Each release folder contains **only component subdirectories and a release README** —
no loose source files mixed with nested folders.

| Release | Components | Status |
|---|---|---|
| [`v1/`](v1/) | [`unified/`](v1/unified/) (AGM-L V1 `AGML` + AGM-P V1 `AGMP`), [`agm-p/`](v1/agm-p/) (standalone `AGMP`), [`agm-t/`](v1/agm-t/) (AGM-T Lite V1 file compressor) | Stable V1 baseline |
| [`v2/`](v2/) | [`agm-l/`](v2/agm-l/) (AGM-L V2 / AGM-L2, implementation **2.3ex**), [`agm-p/`](v2/agm-p/) (AGM-P V2 / AGM-P2) | **Current published image release (V2)** |

**Versioning note:** `2.3ex` is the development/implementation revision of AGM-L V2
(wire magic `AGM2`, format version field `2.3`). The release publishes as **V2**.

From the repository root, every component is importable without `sys.path` edits or
`agm_codec` name collisions:

```python
from agm.v1 import unified, agm_p, agm_t
from agm.v2 import agm_l, agm_p as agm_p2
```

See [`benchmarks/RESULTS_V2_VS_V1.md`](../benchmarks/RESULTS_V2_VS_V1.md) for measured
V2 vs V1 trade-offs and [`PROVENANCE.md`](../PROVENANCE.md) for source hashes and hardening notes.
