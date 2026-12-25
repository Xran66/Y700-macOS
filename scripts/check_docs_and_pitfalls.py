#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Executable Structured-Spec & Pitfall-to-Guard Consistency Gate.

Validates the lean single-source-of-truth layout:
- config/experiments.jsonl (machine-readable bring-up ledger)
- config/pitfall_registry.toml (100% mapped to executable code guards/tests)
- boards/elden/board.toml, config/elden_config.toml, tools/EldenKeyboard version parity
- User-facing README.md / README.en.md + docs/DEVELOPERS.md links, active milestone, and bloat budget
- Strict privacy redline scan (zero personal paths, serials, SSIDs, or LAN IPs)
- Optional --workspace checks: elden_state.toml, lean AGENTS.md bloat cap, KNOWN_GOOD symlink, and dual-repo parity.

Usage:
  python3 scripts/check_docs_and_pitfalls.py                 # public repo checks (CI)
  python3 scripts/check_docs_and_pitfalls.py --workspace ..  # also audit parent workspace state & sync
"""
from __future__ import annotations

import argparse
import ast
import hashlib
import json
import re
import sys
import tomllib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
REGISTRY_PATH = REPO_ROOT / "config/pitfall_registry.toml"
EXPERIMENTS_PATH = REPO_ROOT / "config/experiments.jsonl"

# Anti-bloat caps so prose never silently grows back into multi-10KB context bloat
MAX_README_ZH_BYTES = 10_000
MAX_README_EN_BYTES = 10_000
MAX_DEVELOPERS_MD_BYTES = 6_000
MAX_AGENTS_MD_BYTES = 4_000

STALE_STATUS_PHRASES = (
    "当前 P0 阻塞",
    "尚未合入",
    "内核待合入",
    "唤醒待追踪",
    "待验候选",
    "待验收候选",
    "剖析冷开机 4–5 分钟",
    "剖析冷开机 4-5 分钟",
    "冷开机 4–5 分钟耗时剖析",
    "冷开机 4-5 分钟耗时剖析",
)

# Generic privacy redline patterns (zero personal plaintext stored in public repo)
PRIVACY_GENERIC_PATTERNS = (
    (re.compile(r"/Users/(?!Shared\b|<)[A-Za-z0-9._-]+"), "personal macOS home path '/Users/<user>'"),
    (re.compile(r"\b192\.168\.\d{1,3}\.\d{1,3}\b"), "private LAN IPv4 '192.168.x.x'"),
    (re.compile(r"\b(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}\b"), "hardware MAC address"),
)

# One-way SHA-256[:16] token redlines (prevents leaking personal paths/serials/SSIDs/IPs without storing plaintext)
PRIVACY_TOKEN_SHA256_PREFIXES = frozenset({
    "3f72dd5fd465acf5",
    "543149e757b700e3",
    "504b4a8826906b08",
    "95a16753db1366bf",
    "032592ba89cd18ab",
    "6eb0e395a2eb11c2",
})
MAC_ALLOWLIST = frozenset({"00:00:00:00:00:00", "ff:ff:ff:ff:ff:ff", "02:50:49:41:4e:01", "aa:aa:03:00:00:00"})


def parse_ast_symbols(py_path: Path) -> tuple[set[str], set[str]]:
    """Return (top_level_and_method_names, dbg3_chunk_keys) from a Python file."""
    tree = ast.parse(py_path.read_text(errors="replace"))
    names: set[str] = set()
    chunks: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            names.add(node.name)
        elif isinstance(node, ast.Assign):
            for t in node.targets:
                if isinstance(t, ast.Name) and t.id == "chunks" and isinstance(node.value, ast.List):
                    for elt in node.value.elts:
                        if isinstance(elt, ast.Tuple) and len(elt.elts) == 2:
                            k = elt.elts[0]
                            if isinstance(k, ast.Constant) and isinstance(k.value, str):
                                chunks.add(k.value)
    return names, chunks


def parse_experiments_jsonl(path: Path) -> tuple[int, str, list[str]]:
    """Validate config/experiments.jsonl and return (latest_id, latest_known_good_sha8, schema_errors)."""
    errs: list[str] = []
    if not path.is_file():
        return 0, "", [f"Missing structured experiment ledger: {path}"]
    rows: list[dict] = []
    valid_statuses = {"known_good", "prior_known_good", "pass", "warn", "fail"}
    for lineno, raw in enumerate(path.read_text(errors="replace").splitlines(), 1):
        if not raw.strip():
            continue
        try:
            rec = json.loads(raw)
        except json.JSONDecodeError as exc:
            errs.append(f"experiments.jsonl:{lineno}: invalid JSON: {exc}")
            continue
        for req in ("id", "date", "artifact", "sha8", "status", "title", "result"):
            if req not in rec:
                errs.append(f"experiments.jsonl:{lineno}: missing required key '{req}'")
        if rec.get("status") not in valid_statuses:
            errs.append(f"experiments.jsonl:{lineno}: invalid status '{rec.get('status')}'")
        if not re.fullmatch(r"[0-9a-f]{8}", str(rec.get("sha8", ""))):
            errs.append(f"experiments.jsonl:{lineno}: invalid 8-hex sha8 '{rec.get('sha8')}'")
        if str(rec.get("result", "")).endswith("..."):
            errs.append(f"experiments.jsonl:{lineno}: truncated result ending with '...'")
        t = str(rec.get("title", ""))
        if t.count("(") != t.count(")") or t.count("（") != t.count("）"):
            errs.append(f"experiments.jsonl:{lineno}: unclosed parenthesis in title '{t}'")
        rows.append(rec)

    if not rows:
        return 0, "", errs + ["experiments.jsonl: empty ledger"]

    ids = [int(r["id"]) for r in rows]
    expected_ids = list(range(1, len(rows) + 1))
    if ids != expected_ids:
        errs.append(f"experiments.jsonl: non-contiguous ids (got {ids[:3]}..{ids[-3:]}, expected 1..{len(rows)})")

    kg_rows = [r for r in rows if r.get("status") == "known_good"]
    if len(kg_rows) != 1:
        errs.append(f"experiments.jsonl: expected exactly 1 status='known_good' row, found {len(kg_rows)}")
    latest_kg = kg_rows[-1]["sha8"] if kg_rows else ""
    return max(ids), latest_kg, errs


def check_guard_ref(ref: str, repo_root: Path, sym_cache: dict[Path, tuple[set[str], set[str]]]) -> str | None:
    """Validate a guard reference like 'verify_release.py::check_boot_bin' or 'tablet_selfcheck.py::chunk:THERM'."""
    if "::" not in ref:
        return f"malformed guard ref '{ref}' (expected '<file>::<symbol|chunk:KEY|token:TEXT>')"
    file_part, target = ref.split("::", 1)
    candidates = [
        repo_root / file_part,
        repo_root / "scripts" / file_part,
        repo_root / "tests" / file_part,
    ]
    fpath = next((p for p in candidates if p.is_file()), None)
    if not fpath:
        return f"guard ref '{ref}' points to missing file '{file_part}'"
    if target.startswith("token:"):
        tok = target[len("token:") :]
        if tok not in fpath.read_text(errors="replace"):
            return f"guard ref '{ref}' token '{tok}' not found in {fpath.relative_to(repo_root)}"
        return None
    if fpath not in sym_cache:
        sym_cache[fpath] = parse_ast_symbols(fpath)
    names, chunks = sym_cache[fpath]
    if target.startswith("chunk:"):
        key = target[len("chunk:") :]
        if key not in chunks:
            return f"guard ref '{ref}' live DBG3 chunk '{key}' not found in {fpath.relative_to(repo_root)}"
        return None
    if target not in names:
        return f"guard ref '{ref}' symbol '{target}' not found in {fpath.relative_to(repo_root)}"
    return None


def check_markdown_links(md_path: Path, repo_root: Path) -> list[str]:
    errors: list[str] = []
    txt = md_path.read_text(errors="replace")
    stripped = re.sub(r"```[\s\S]*?```", "", txt)
    patterns = (
        re.compile(r"\[[^\]]+\]\(([^)#]+)(?:#[^)]*)?\)"),
        re.compile(r'(?:src|href)="([^"#]+)(?:#[^"]*)?"'),
    )
    for pat in patterns:
        for m in pat.finditer(stripped):
            href = m.group(1).strip()
            if not href or href.startswith(("http://", "https://", "mailto:", "file://", "conversation://")):
                continue
            target = (md_path.parent / href).resolve()
            if not target.exists():
                errors.append(f"{md_path.relative_to(repo_root)}: broken relative link/asset '{href}'")
    return errors


def collect_script_cli_flags(repo_root: Path) -> dict[str, set[str]]:
    """Extract real CLI --flags from scripts/*.py (argparse) and scripts/*.sh (case options)."""
    flags_map: dict[str, set[str]] = {}
    scripts_dir = repo_root / "scripts"
    if not scripts_dir.is_dir():
        return flags_map
    for p in scripts_dir.rglob("*"):
        if not p.is_file() or p.suffix not in (".py", ".sh"):
            continue
        rel = str(p.relative_to(repo_root))
        txt = p.read_text(errors="replace")
        py_flags = set(re.findall(r'add_argument\([^)]*?["\'](--[a-zA-Z0-9_-]+)["\']', txt))
        sh_flags = set(re.findall(r'(?:^|\||\s)(--[a-zA-Z0-9_-]+)\)', txt, re.M))
        flags_map[rel] = py_flags | sh_flags | {"--help"}
    return flags_map


def check_markdown_cli_flags(md_path: Path, repo_root: Path, script_flags: dict[str, set[str]]) -> list[str]:
    """Ensure every CLI --flag referenced for scripts/*.{py,sh} in docs actually exists in that script."""
    errors: list[str] = []
    txt = md_path.read_text(errors="replace")
    for lineno, line in enumerate(txt.splitlines(), 1):
        for m in re.finditer(r'(?:\./)?(scripts/[A-Za-z0-9_./-]+\.(?:py|sh))([^\n`|;&]*)', line):
            sc, rest = m.group(1), m.group(2)
            if sc not in script_flags:
                errors.append(f"{md_path.relative_to(repo_root)}:{lineno}: references missing script '{sc}'")
                continue
            used = re.findall(r'--[a-zA-Z0-9_-]+', rest)
            unknown = [f for f in used if f not in script_flags[sc]]
            if unknown:
                errors.append(
                    f"{md_path.relative_to(repo_root)}:{lineno}: invalid CLI flag(s) {unknown} for {sc} "
                    f"(valid: {sorted(script_flags[sc])})"
                )
    return errors


def run_checks(repo_root: Path, workspace_root: Path | None = None) -> tuple[list[str], dict]:
    errors: list[str] = []
    stats: dict = {}

    reg_path = repo_root / "config/pitfall_registry.toml"
    if not reg_path.is_file():
        return [f"Missing pitfall registry: {reg_path}"], stats
    reg = tomllib.loads(reg_path.read_text())
    meta = reg.get("meta", {})
    pitfalls = reg.get("pitfalls", [])

    # 1. Structured experiment ledger (config/experiments.jsonl)
    exp_num, latest_kg, exp_errs = parse_experiments_jsonl(repo_root / "config/experiments.jsonl")
    errors.extend(exp_errs)

    test_names, _ = parse_ast_symbols(repo_root / "tests/test_verify_release.py")
    test_count = len([n for n in test_names if n.startswith("test_")])

    # 2. Pitfall registry: contiguous IDs + 100% executable guard resolution
    reg_ids = [int(p["id"]) for p in pitfalls]
    if reg_ids != list(range(1, len(pitfalls) + 1)):
        errors.append(f"pitfall_registry.toml: non-contiguous pitfall IDs ({reg_ids[:3]}..{reg_ids[-3:]})")

    sym_cache: dict[Path, tuple[set[str], set[str]]] = {}
    code_guarded = 0
    for p in pitfalls:
        enf = p.get("enforcement")
        guards = p.get("guards", [])
        if enf not in ("automated_guard", "script_and_live", "operational_manual"):
            errors.append(f"pitfall #{p['id']}: invalid enforcement '{enf}'")
        if enf in ("automated_guard", "script_and_live"):
            if not guards:
                errors.append(f"pitfall #{p['id']}: enforcement='{enf}' requires at least one executable guard ref")
            else:
                code_guarded += 1
        for g in guards:
            err = check_guard_ref(g, repo_root, sym_cache)
            if err:
                errors.append(f"pitfall #{p['id']}: {err}")

    stats.update({
        "experiments": exp_num,
        "latest_known_good": latest_kg,
        "registered_pitfalls": len(pitfalls),
        "code_guarded_pitfalls": code_guarded,
        "public_unit_tests": test_count,
    })

    # 2b. Structured roadmap spec (config/roadmap.toml)
    roadmap_path = repo_root / "config/roadmap.toml"
    if not roadmap_path.is_file():
        errors.append(f"Missing structured roadmap spec: {roadmap_path}")
        roadmap_ids: set[str] = set()
    else:
        rm = tomllib.loads(roadmap_path.read_text())
        rm_meta = rm.get("meta", {})
        if latest_kg and rm_meta.get("baseline_sha8") != latest_kg:
            errors.append(
                f"config/roadmap.toml baseline_sha8='{rm_meta.get('baseline_sha8')}' != experiments.jsonl '{latest_kg}'"
            )
        if rm_meta.get("baseline_profile") != meta.get("active_profile", ""):
            errors.append(
                f"config/roadmap.toml baseline_profile='{rm_meta.get('baseline_profile')}' != pitfall_registry.toml '{meta.get('active_profile', '')}'"
            )
        tracks = rm.get("tracks", [])
        if not tracks:
            errors.append("config/roadmap.toml: empty [[tracks]] list")
        valid_tiers = {"T1_near", "T2_mid", "T3_long"}
        valid_priorities = {"P0", "P1", "P2", "P3"}
        valid_statuses = {"planned", "in_progress", "blocked", "done", "deferred"}
        valid_risks = {"low", "medium", "high"}
        roadmap_ids = set()
        for idx, tr in enumerate(tracks, 1):
            tid = tr.get("id", "")
            if not tid or not re.fullmatch(r"[a-z0-9_]+", str(tid)):
                errors.append(f"config/roadmap.toml track #{idx}: invalid id '{tid}'")
            elif tid in roadmap_ids:
                errors.append(f"config/roadmap.toml: duplicate track id '{tid}'")
            else:
                roadmap_ids.add(tid)
            if tr.get("tier") not in valid_tiers:
                errors.append(f"config/roadmap.toml track '{tid}': invalid tier '{tr.get('tier')}'")
            if tr.get("priority") not in valid_priorities:
                errors.append(f"config/roadmap.toml track '{tid}': invalid priority '{tr.get('priority')}'")
            if tr.get("status") not in valid_statuses:
                errors.append(f"config/roadmap.toml track '{tid}': invalid status '{tr.get('status')}'")
            if tr.get("risk") not in valid_risks:
                errors.append(f"config/roadmap.toml track '{tid}': invalid risk '{tr.get('risk')}'")
            for req_field in ("title", "summary", "references", "safety_gates", "acceptance"):
                if not tr.get(req_field):
                    errors.append(f"config/roadmap.toml track '{tid}': missing/empty '{req_field}'")
        stats["roadmap_tracks"] = len(tracks)

    # 3. Single Source of Truth for EldenKeyboard version, active profile & board.toml SIP
    kb_ver = meta.get("keyboard_version", "")
    kb_swift = (repo_root / "tools/EldenKeyboard/EldenFullKeyboard.swift").read_text(errors="replace")
    kb_sh = (repo_root / "tools/EldenKeyboard/build_elden_keyboard.sh").read_text(errors="replace")
    if f'kEldenKeyboardVersion = "{kb_ver}"' not in kb_swift:
        errors.append(f"tools/EldenKeyboard/EldenFullKeyboard.swift missing kEldenKeyboardVersion = \"{kb_ver}\"")
    if f"<string>{kb_ver}</string>" not in kb_sh:
        errors.append(f"tools/EldenKeyboard/build_elden_keyboard.sh Info.plist version != {kb_ver}")

    # 3b. Companion tool build scripts exist
    for rel_build in (
        "tools/EldenOta/build_elden_ota.sh",
        "tools/EldenHaptics/build_elden_haptic.sh",
    ):
        if not (repo_root / rel_build).is_file():
            errors.append(f"Missing required companion tool build script: {rel_build}")

    cfg = tomllib.loads((repo_root / "config/elden_config.toml").read_text())
    active_prof = meta.get("active_profile", "")
    if active_prof not in cfg.get("profiles", {}):
        errors.append(f"pitfall_registry.toml active_profile '{active_prof}' not found in config/elden_config.toml")

    board_toml = (repo_root / "boards/elden/board.toml").read_text(errors="replace")
    sip_hex = meta.get("sip_expected_hex", "0x6f")
    if f"lp-sip0 = {sip_hex}" not in board_toml:
        errors.append(f"boards/elden/board.toml missing expected lp-sip0 = {sip_hex}")
    for asmb_key in ("lp-sip1 = 1", "lp-sip2 = 1", "lp-sip3 = 1", "lp-smb1 = 1"):
        if asmb_key not in board_toml:
            errors.append(f"boards/elden/board.toml missing expected [adt.chosen.asmb.u32] {asmb_key} (Pitfall #41)")
    if "# DRAFT board contract" in board_toml or "TODO(stage1)" in board_toml or "TODO(stage2)" in board_toml:
        errors.append("boards/elden/board.toml still contains obsolete Stage 1/2 DRAFT/TODO markers")

    # 3c. v0.15.0 boards/elden/gop.toml exact TB322FC panel geometry invariant (Pitfall #47)
    gop_path = repo_root / "boards/elden/gop.toml"
    if not gop_path.is_file():
        errors.append("Missing required v0.15.0 panel descriptor: boards/elden/gop.toml (Pitfall #47)")
    else:
        gop_cfg = tomllib.loads(gop_path.read_text())
        gop_u32 = gop_cfg.get("arm-io", {}).get("gop-display", {}).get("u32", {})
        gop_u64 = gop_cfg.get("arm-io", {}).get("gop-display", {}).get("u64", {})
        expected_u32 = {
            "native-gop-display": 1,
            "framebuffer-width": 1904,
            "framebuffer-height": 3040,
            "framebuffer-stride": 7616,
            "panel-width-mm": 118,
            "panel-height-mm": 189,
        }
        for k, v in expected_u32.items():
            if gop_u32.get(k) != v:
                errors.append(f"boards/elden/gop.toml u32.{k}={gop_u32.get(k)!r} != {v!r} (Pitfall #47)")
        if gop_u64.get("framebuffer-base") != 0xFC800000 or gop_u64.get("framebuffer-size") != 0x2B00000:
            errors.append("boards/elden/gop.toml u64 framebuffer-base/size mismatch (expected 0xfc800000 / 0x2b00000)")

    # 4. Lean user-facing READMEs & DEVELOPERS.md: links, HTML assets, CLI flags, milestone sync, bloat caps
    script_flags = collect_script_cli_flags(repo_root)
    size_caps = (
        ("README.md", MAX_README_ZH_BYTES),
        ("README.en.md", MAX_README_EN_BYTES),
        ("docs/DEVELOPERS.md", MAX_DEVELOPERS_MD_BYTES),
    )
    for rel, cap in size_caps:
        p = repo_root / rel
        if not p.is_file():
            errors.append(f"Missing required doc: {rel}")
            continue
        errors.extend(check_markdown_links(p, repo_root))
        errors.extend(check_markdown_cli_flags(p, repo_root, script_flags))
        sz = p.stat().st_size
        if sz > cap:
            errors.append(f"BLOAT CAP: {rel} is {sz:,} B (cap {cap:,} B); move technical prose to structured configs/tests")
        txt = p.read_text(errors="replace")
        for phrase in STALE_STATUS_PHRASES:
            if phrase in txt:
                errors.append(f"{rel}: stale status marker '{phrase}'")

    for extra_md in ("SECURITY.md", "CONTRIBUTING.md", "docs/PERFORMANCE_OPTIMIZATION_SPEC.md"):
        ep = repo_root / extra_md
        if ep.is_file():
            errors.extend(check_markdown_links(ep, repo_root))
            errors.extend(check_markdown_cli_flags(ep, repo_root, script_flags))
            if extra_md == "docs/PERFORMANCE_OPTIMIZATION_SPEC.md":
                ep_txt = ep.read_text(errors="replace")
                for stale_perf in ("pending physical s2idle check", "Pending user physical power-key"):
                    if stale_perf in ep_txt:
                        errors.append(f"{extra_md}: stale status marker '{stale_perf}'")

    for label in ("README.md", "README.en.md"):
        txt = (repo_root / label).read_text(errors="replace")
        if active_prof not in txt:
            errors.append(f"{label}: missing active profile '{active_prof}'")
        if f"--profile {active_prof}" not in txt:
            errors.append(f"{label}: Quick Start CLI commands must reference active profile '--profile {active_prof}'")
        if latest_kg and latest_kg not in txt:
            errors.append(f"{label}: missing latest KNOWN_GOOD '{latest_kg}'")
        if f"v{kb_ver}" not in txt:
            errors.append(f"{label}: missing current EldenKeyboard version 'v{kb_ver}'")
        for old_v in ("v3.1", "v3.2"):
            if old_v in txt:
                errors.append(f"{label}: stale EldenKeyboard version '{old_v}' (expected v{kb_ver})")

    # 4b. Verify DEVELOPERS.md pitfall count parity and builder script ELDEN_HIDPI_PORTRAIT invariant
    dev_md = (repo_root / "docs/DEVELOPERS.md").read_text(errors="replace")
    m_pcount = re.search(r"\ball\s+(\d+)\s+real-hardware pitfalls\b", dev_md)
    if m_pcount and int(m_pcount.group(1)) != len(pitfalls):
        errors.append(
            f"docs/DEVELOPERS.md claims 'all {m_pcount.group(1)} real-hardware pitfalls', "
            f"but pitfall_registry.toml has {len(pitfalls)}"
        )
    pack_sh = repo_root / "scripts/builder/elden-pack-boot.sh"
    if pack_sh.is_file():
        ptxt = pack_sh.read_text(errors="replace")
        if "ELDEN_HIDPI_PORTRAIT" not in ptxt:
            errors.append("scripts/builder/elden-pack-boot.sh missing ELDEN_HIDPI_PORTRAIT derivation/forwarding")

    # 5. Public repo privacy scan (includes this script itself; zero personal paths/serials/SSIDs/IPs/MACs)
    tok_re = re.compile(r"[A-Za-z0-9._/-]{4,}")
    # The merged tree also carries the unchanged upstream v0.15.0 source tree,
    # whose comments/test vectors hold sample MACs, RFC1918 test IPs and
    # generic builder user paths.  This gate owns only the files the elden patch set
    # adds/changes: docs/MERGE_OWNED_FILES.txt is the provenance manifest.
    _owned_file = repo_root / "docs/MERGE_OWNED_FILES.txt"
    _owned_rel = set(_owned_file.read_text().split()) if _owned_file.is_file() else None
    for fpath in repo_root.rglob("*"):
        if ".git" in fpath.parts or "__pycache__" in fpath.parts or not fpath.is_file():
            continue
        if _owned_rel is not None and fpath.relative_to(repo_root).as_posix() not in _owned_rel:
            continue
        if fpath.suffix.lower() in {".png", ".jpg", ".jpeg", ".gif", ".webp", ".ico", ".pdf"}:
            continue
        txt = fpath.read_text(errors="replace")
        rel_f = fpath.relative_to(repo_root)
        for pat, desc in PRIVACY_GENERIC_PATTERNS:
            for m in pat.finditer(txt):
                val = m.group(0)
                if desc == "hardware MAC address" and val.lower() in MAC_ALLOWLIST:
                    continue
                errors.append(f"PRIVACY REDLINE in {rel_f}: found {desc} ('{val}')")
                break
        for tok in set(tok_re.findall(txt)):
            if hashlib.sha256(tok.encode()).hexdigest()[:16] in PRIVACY_TOKEN_SHA256_PREFIXES:
                errors.append(f"PRIVACY REDLINE in {rel_f}: matched redacted personal identifier hash")
                break

    # 6. Optional parent workspace checks (elden_state.toml, lean AGENTS.md, KNOWN_GOOD symlink, dual-repo parity)
    if workspace_root is not None:
        ws_root = workspace_root.resolve()

        state_path = ws_root / "elden_state.toml"
        if not state_path.is_file():
            errors.append(f"Missing structured workspace state: {state_path}")
        else:
            st = tomllib.loads(state_path.read_text())
            ms = st.get("milestone", {})
            if latest_kg and ms.get("known_good_sha8") != latest_kg:
                errors.append(
                    f"elden_state.toml known_good_sha8='{ms.get('known_good_sha8')}' != experiments.jsonl '{latest_kg}'"
                )
            if ms.get("active_profile") != active_prof:
                errors.append(
                    f"elden_state.toml active_profile='{ms.get('active_profile')}' != pitfall_registry.toml '{active_prof}'"
                )
            if roadmap_ids:
                ws_rm_ids = {
                    r.get("id")
                    for r in st.get("roadmap", [])
                    if r.get("tier") != "workspace_only"
                }
                missing_in_ws = sorted(roadmap_ids - ws_rm_ids)
                extra_in_ws = sorted(ws_rm_ids - roadmap_ids)
                if missing_in_ws:
                    errors.append(f"elden_state.toml missing roadmap track(s): {missing_in_ws}")
                if extra_in_ws:
                    errors.append(f"elden_state.toml has unknown roadmap track(s) not in config/roadmap.toml: {extra_in_ws}")

        agents_path = ws_root / "AGENTS.md"
        if agents_path.is_file() and agents_path.stat().st_size > MAX_AGENTS_MD_BYTES:
            errors.append(
                f"BLOAT CAP: AGENTS.md is {agents_path.stat().st_size:,} B (cap {MAX_AGENTS_MD_BYTES:,} B)"
            )

        kg_link = ws_root / "elden-9008/stage2b/releases/KNOWN_GOOD.BOOT.BIN"
        if kg_link.is_file():
            target_name = kg_link.resolve().parent.name
            if latest_kg and latest_kg not in target_name:
                errors.append(f"KNOWN_GOOD.BOOT.BIN symlink ({target_name}) != experiments.jsonl latest KNOWN_GOOD ({latest_kg})")

        # Dual-repo patch & tool parity (subsystem patch series vs monolithic z2 snapshot)
        ws_patch = ws_root / "elden-9008/patches/z2_elden_v0.15.0.patch"
        pub_patch_dir = repo_root / "patches/v0.15.0-elden"
        if ws_patch.is_file() and pub_patch_dir.is_dir():
            import importlib.util
            _sp_path = repo_root / "scripts/split_elden_patch.py"
            _sp_spec = importlib.util.spec_from_file_location("split_elden_patch", _sp_path)
            assert _sp_spec and _sp_spec.loader
            _sp = importlib.util.module_from_spec(_sp_spec)
            _sp_spec.loader.exec_module(_sp)
            try:
                _sp.check_parity(ws_patch, pub_patch_dir)
            except (AssertionError, ValueError, FileNotFoundError) as exc:
                errors.append(f"DRIFT: elden-9008/patches/z2_elden_v0.15.0.patch != public patches/v0.15.0-elden/: {exc}")
        elif ws_patch.is_file():
            errors.append("DRIFT: missing public subsystem patch directory patches/v0.15.0-elden/")

        for rel_ws, rel_pub in (
            ("elden-9008/scripts/verify_release.py", "scripts/verify_release.py"),
            ("elden-9008/scripts/elden_identity.py", "scripts/elden_identity.py"),
            ("elden-9008/watch_qdl.py", "scripts/watch_qdl.py"),
            ("elden-9008/tools/EldenKeyboard/EldenFullKeyboard.swift", "tools/EldenKeyboard/EldenFullKeyboard.swift"),
            ("elden-9008/tools/EldenKeyboard/build_elden_keyboard.sh", "tools/EldenKeyboard/build_elden_keyboard.sh"),
            ("elden-9008/tools/EldenStatus/EldenStatus.swift", "tools/EldenStatus/EldenStatus.swift"),
            ("elden-9008/tools/EldenStatus/elden-refreshd.swift", "tools/EldenStatus/elden-refreshd.swift"),
            ("elden-9008/tools/EldenStatus/build_elden_status.sh", "tools/EldenStatus/build_elden_status.sh"),
            ("elden-9008/scripts/elden_powerkey_sleep.c", "scripts/elden_powerkey_sleep.c"),
        ):
            pw, pp = ws_root / rel_ws, repo_root / rel_pub
            if not pw.is_file() or not pp.is_file():
                errors.append(f"DRIFT: missing pair {rel_ws} <-> {rel_pub}")
            elif pw.read_text(errors="replace") != pp.read_text(errors="replace"):
                errors.append(f"DRIFT: {rel_ws} differs from public {rel_pub}")

    return errors, stats


def main() -> int:
    ap = argparse.ArgumentParser(description="Structured-Spec & Pitfall-to-Guard Consistency Gate")
    ap.add_argument("--repo", type=Path, default=REPO_ROOT, help="Path to public repo root")
    ap.add_argument("--workspace", type=Path, default=None, help="Optional parent workspace root for dual-repo checks")
    args = ap.parse_args()

    errors, stats = run_checks(args.repo.resolve(), args.workspace)
    print(
        f"=== STRUCTURED SPEC & PITFALL GUARD GATE ===\n"
        f"  Experiments: #{stats.get('experiments')} | Latest KNOWN_GOOD: {stats.get('latest_known_good')}\n"
        f"  Pitfalls   : {stats.get('code_guarded_pitfalls')}/{stats.get('registered_pitfalls')} code-guarded | Roadmap tracks: {stats.get('roadmap_tracks', 0)} | Unit tests: {stats.get('public_unit_tests')}"
    )
    if errors:
        for e in errors:
            print(f"  [FAIL] {e}")
        print(f"RESULT: FAIL ❌ ({len(errors)} violation(s))")
        return 1
    print("RESULT: PASS ✅ (all structured specs, code guards, bloat caps, links, and privacy checks verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
