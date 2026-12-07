"""Repository documentation hygiene: working relative links and core README sections."""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_all_relative_markdown_links_resolve():
    bad = []
    checked = 0
    for md in sorted(ROOT.rglob("*.md")):
        rel_md = md.relative_to(ROOT)
        if any(part in {".git", ".venv", "venv", "node_modules", "output"} for part in rel_md.parts):
            continue
        for m in re.finditer(r"\[[^\]]*\]\(([^)\s]+)\)", md.read_text(encoding="utf-8")):
            url = m.group(1).split("#")[0]
            if not url or "://" in url or url.startswith("mailto:"):
                continue
            checked += 1
            if not (md.parent / url).resolve().exists():
                bad.append(f"{rel_md}: {m.group(1)}")
    assert checked >= 25, f"expected to check docs links, only found {checked}"
    assert not bad, "Broken relative Markdown links:\n" + "\n".join(bad)


def test_root_readme_keeps_four_pillars_and_format_tables():
    text = (ROOT / "README.md").read_text(encoding="utf-8")
    for heading in (
        "## The Four Mathematical Pillars of AGM",
        "### Pillar I: Continuous-Angle Riemannian Structure-Tensor Geodesic Ray-Tracing",
        "### Pillar II: Non-Causal Target-Aware Bilateral Cross-Fiber Lifting (The Key Breakthrough)",
        "### Pillar III: Multi-PDE Expert Ensemble + Preconditioned Diagonal-Kalman RLS",
        "### Pillar IV: Heteroscedastic Scale-Conditioned Range Coding & Orthonormal Wavelet Cones",
        "Magic bytes: \"AGML\"",
        "Magic bytes: \"AGMP\"",
        "Magic bytes: \"AGM2\"",
        "## Repository Layout",
    ):
        assert heading in text, f"README.md is missing {heading!r}"


def test_release_directories_contain_only_components_and_readme():
    for release in (ROOT / "versions" / "v1", ROOT / "versions" / "v2"):
        entries = {p.name for p in release.iterdir() if not p.name.startswith(".")}
        expected = {"README.md", "unified", "agm-p", "agm-t"} if release.name == "v1" else {"README.md", "agm-l", "agm-p"}
        assert entries == expected, f"unexpected entries in {release}: {entries ^ expected}"


def test_agmt_has_no_transfer_only_lite_nametag():
    """'Lite' was only used to slim down the transfer zip; product name is AGM-T."""
    import subprocess

    files = subprocess.check_output(["git", "ls-files"], cwd=ROOT, text=True).splitlines()
    files += subprocess.check_output(
        ["git", "ls-files", "--others", "--exclude-standard"], cwd=ROOT, text=True
    ).splitlines()
    old_mod = "agmt_" + "lite"
    needles = (old_mod, "AGM-T " + "Lite", "AGM-T-" + "Lite")
    historical_citations = ("`AGM-T-" + "Lite-V1/`", "`versions/v1/agm-t/" + old_mod + ".py`")
    offenders = []
    for rel in sorted(set(files)):
        p = ROOT / rel
        assert old_mod not in rel, f"stale transfer filename: {rel}"
        if p.suffix not in {".py", ".md", ".sh", ".yml", ".c", ".h"} and p.name != "Makefile":
            continue
        for lineno, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
            if any(n in line for n in needles):
                if rel == "PROVENANCE.md" and any(c in line for c in historical_citations):
                    continue
                offenders.append(f"{rel}:{lineno}: {line.strip()}")
    assert not offenders, "Transfer-only 'Lite' nametag remains:\n" + "\n".join(offenders)
