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


def test_public_tree_has_no_internal_archive_or_local_paths():
    """Public repo: no root Makefile, no archive source IDs, no local sandbox paths."""
    import subprocess

    assert not (ROOT / "Makefile").exists(), "multi-component make targets live in agm/Makefile"
    assert (ROOT / "agm" / "Makefile").is_file()
    for gone in ("PROV" + "ENANCE.md", "scripts", "benchmarks/results/" + "unmodified" + "_baseline"):
        assert not (ROOT / gone).exists(), f"unexpected internal artifact: {gone}"

    needles = (
        "PROV" + "ENANCE",
        "AGM" + "CONTEXT",
        "AGM-" + "Combined",
        "Google " + "Drive",
        "drive." + "google",
        "12e3" + "mTaM",
        "0AF7" + "JEF",
        "f44a" + "2c10",
        "f204" + "7634",
        "agmt_" + "lite",
        "AGM-T " + "Lite",
        "AGM-T-" + "Lite",
        "pre-" + "hardening",
        "unmodified" + "_baseline",
        "/tmp/" + "agm_",
        "/home/" + "user",
        "09_V1_" + "FINAL",
        "VERIFY_" + "ALL",
        "native_" + "ppm_codec",
        "x" + "34.py",
    )
    files = subprocess.check_output(["git", "ls-files"], cwd=ROOT, text=True).splitlines()
    files += subprocess.check_output(
        ["git", "ls-files", "--others", "--exclude-standard"], cwd=ROOT, text=True
    ).splitlines()
    text_suffixes = {".py", ".md", ".sh", ".yml", ".yaml", ".json", ".csv", ".c", ".h", ".txt"}
    # Internal prototype code names, matched with a boundary so hexadecimal
    # literals (0x34f4...) are not false positives.
    code_names = [
        re.compile(r"(?<![0-9A-Za-z_])x" + "34", re.IGNORECASE),
        re.compile(r"(?<![0-9A-Za-z_])v" + "34", re.IGNORECASE),
        re.compile(r"(?<![0-9A-Za-z_])v" + "28", re.IGNORECASE),
        re.compile(r"(?<![0-9A-Za-z_])x" + "35", re.IGNORECASE),
    ]
    offenders = []
    for rel in sorted(set(files)):
        p = ROOT / rel
        for n in needles:
            if n.lower() in rel.lower():
                offenders.append(f"path {rel}: {n!r}")
        if p.suffix not in text_suffixes and p.name not in {"Makefile", ".gitignore"}:
            continue
        for lineno, line in enumerate(p.read_text(encoding="utf-8").splitlines(), 1):
            for n in needles:
                if n.lower() in line.lower():
                    offenders.append(f"{rel}:{lineno}: matched {n!r}")
            if any(c.search(line) for c in code_names):
                offenders.append(f"{rel}:{lineno}: matched an internal prototype code name")
    assert not offenders, "Internal archive IDs or local paths remain:\n" + "\n".join(offenders)
