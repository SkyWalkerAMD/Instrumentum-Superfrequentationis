#!/usr/bin/env python3
"""Automated upstream producer-chain and scale/conversion classifier for Granite Ridge PM words.

Consumes the deterministic static sweep JSON emitted by
`analysis/tools/firmware-granite-pm241-sweep.py` (`octool.r9.granite.pm241.sweep.v1`)
and classifies every `verified_producer` unnamed common PM word (224 words on
pinned BIOS 2503 SMU 98.84.0) across five orthogonal, algorithmically derived
dimensions:

  1. Producer function clusters (exact producer-signature partition, raw
     bipartite connected components, and bridge-aware domain-refined clusters
     with cross-links to the 60 named baseline words and downstream SMU readers).
  2. SVI3, SMN, remote-target, and peripheral MMIO source register & helper
     chains (including automated contiguous/strided MMIO register-window collapse
     and explicit stratification of direct SVI3 helpers vs exact source aliases
     vs shared-producer siblings vs downstream consumer chains).
  3. Post-normalization multipliers and algebraic scale/conversion classes
     (exact `100.0f`, `1000.0f`, `0x58635fa9` ~`1e15f`, `u8 -> float32`,
     `bits[31:24] -> float32`, `1:1` source aliases, and unscaled `1.0x` copies).
  4. DPM domain pairings (reconstructing domains 0..8 + auxiliary table by
     pairing formatted policy tables, 4-state sample-share quads, and averaged
     current-value words via non-bridge producer overlap and RAM locality).
  5. Exact shared-source aliases (calibrated-baseline aliases, dual-unnamed
     aliases, 4-state DPM selector quads, and baseline mean/max pairs).

STRICT HONESTY INVARIANTS (unconditionally enforced on input and output):
  - `hardware_execution = False`, `hardware_accessed = False`
  - `same_boot_verified = False`, `mp5_commit_verified = False`
  - `physical_core_binding_verified = False`, `physical_unit_verified = False`
  - `runtime_write_enabled = False`, `new_physical_units = {}`
  - Algebraically derived ratios, multipliers (`*100.0f`, `*1000.0f`, `*1e15f`),
    integer-to-float casts, and `1:1` source aliases NEVER promote an unnamed
    word to a physical unit (`W`, `A`, `V`, `MHz`, `deg C`, `%`).
"""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import re
import sys
import tempfile

EXPECTED_SWEEP_SCHEMA = "octool.r9.granite.pm241.sweep.v1"
OUTPUT_SCHEMA = "octool.r10.granite.unit_chains.v1"
OUTPUT_SCHEMA_VERSION = 1

SVI3_DIRECT_HELPER_NAMES = frozenset({
    "smu_svi3_reg_read",
    "smu_svi3_reg_write",
    "smu_svi3_vid_write",
})

_DPM_NOTE_RE = re.compile(
    r"^DPM domain (\d+|auxiliary)\s+(.*?)\s+\(written in reverse slot order at (0x[0-9a-fA-F]+)\)$"
)
_DPM_SHARE_RE = re.compile(r"^state (\d+) sample share$")
_DPM_TABLE_RE = re.compile(r"^(.*?)\s*entry (\d+)$")
_POLICY_LIMIT_HELPERS = frozenset({"0x0001c928", "0x0001c914", "0x0001c8d0"})


def _hex_int(value):
    if value is None:
        return None
    if isinstance(value, int):
        return value
    return int(str(value), 16)


def _fmt_hex(value, width=8):
    return f"0x{value:0{width}x}"


def _helper_short_name(helper_entry):
    if "(" in helper_entry and helper_entry.endswith(")"):
        return helper_entry.split("(", 1)[1][:-1].strip()
    return helper_entry.strip()


def _helper_va(helper_entry):
    return helper_entry.split(" ", 1)[0].strip().lower()


def _classify_mmio_bank(addr_int):
    if 0x01000000 <= addr_int < 0x03000000:
        return "smn_01xx_02xx_strided_array"
    if 0x03000000 <= addr_int < 0x04000000:
        return "smn_03xx_rsmu_timer_or_ctrl"
    if 0x13000000 <= addr_int < 0x14000000:
        return "smn_13xx_per_target_reg"
    if 0x40000000 <= addr_int < 0x50000000:
        return "remote_target_40xx_reg"
    if 0xF8600000 <= addr_int < 0xF8700000:
        return "mmio_f86x_peripheral_bank"
    if 0xF8700000 <= addr_int < 0xF8800000:
        return "mmio_f87x_telemetry_bank"
    if 0xF8800000 <= addr_int < 0xF8900000:
        return "mmio_f88x_status_svi_dpm_bank"
    if 0xF8900000 <= addr_int < 0xF8A00000:
        return "mmio_f89x_misc_ctrl_bank"
    if 0xF8B00000 <= addr_int < 0xF8C00000:
        return "mmio_f8bx_aux_dpm_bank"
    return f"mmio_other_0x{(addr_int >> 20):03x}xxxxx"


def _detect_register_windows(addr_list):
    """Collapse sorted hex register addresses into exact constant-stride windows."""
    if not addr_list:
        return []
    vals = sorted({_hex_int(a) for a in addr_list})
    windows = []
    i = 0
    n = len(vals)
    while i < n:
        if i + 2 < n:
            stride = vals[i + 1] - vals[i]
            if stride in (4, 8, 16, 0x100000) and vals[i + 2] - vals[i + 1] == stride:
                j = i + 2
                while j + 1 < n and vals[j + 1] - vals[j] == stride:
                    j += 1
                windows.append({
                    "start": _fmt_hex(vals[i]),
                    "end": _fmt_hex(vals[j]),
                    "stride": _fmt_hex(stride, 1),
                    "count": j - i + 1,
                    "bank": _classify_mmio_bank(vals[i]),
                })
                i = j + 1
                continue
        if i + 1 < n and (vals[i + 1] - vals[i]) in (4, 8, 16, 0x100000):
            stride = vals[i + 1] - vals[i]
            windows.append({
                "start": _fmt_hex(vals[i]),
                "end": _fmt_hex(vals[i + 1]),
                "stride": _fmt_hex(stride, 1),
                "count": 2,
                "bank": _classify_mmio_bank(vals[i]),
            })
            i += 2
            continue
        windows.append({
            "start": _fmt_hex(vals[i]),
            "end": _fmt_hex(vals[i]),
            "stride": "0x0",
            "count": 1,
            "bank": _classify_mmio_bank(vals[i]),
        })
        i += 1
    return windows


def validate_sweep_input(sweep):
    """Validate input sweep JSON structure and non-negotiable honesty invariants."""
    if not isinstance(sweep, dict):
        raise ValueError("Sweep JSON root must be an object")
    if sweep.get("schema") != EXPECTED_SWEEP_SCHEMA:
        raise ValueError(
            f"Unsupported sweep schema {sweep.get('schema')!r}; expected {EXPECTED_SWEEP_SCHEMA!r}"
        )
    for flag in (
        "hardware_execution",
        "hardware_accessed",
        "same_boot_verified",
        "mp5_commit_verified",
        "physical_core_binding_verified",
        "physical_unit_verified",
        "runtime_write_enabled",
    ):
        if sweep.get(flag) is not False:
            raise ValueError(f"Input honesty invariant violated: {flag}={sweep.get(flag)!r} (must be False)")
    if sweep.get("new_physical_units") != {}:
        raise ValueError("Input honesty invariant violated: new_physical_units must be empty {}")

    words = sweep.get("words")
    if not isinstance(words, list) or not words:
        raise ValueError("Sweep JSON 'words' must be a non-empty list")

    seen_indices = set()
    for w in words:
        idx = w.get("index")
        if not isinstance(idx, int) or idx < 0 or idx in seen_indices:
            raise ValueError(f"Invalid or duplicate PM word index: {idx!r}")
        seen_indices.add(idx)
        if w.get("physical_unit_verified") is not False:
            raise ValueError(f"Word {idx}: physical_unit_verified must be False")
        grade = w.get("evidence_grade")
        if grade not in ("verified_producer", "unreferenced_or_opaque"):
            raise ValueError(f"Word {idx}: invalid evidence_grade {grade!r}")
        if w.get("baseline_status") == "unnamed_r9_target":
            if w.get("baseline_unit") != "unverified":
                raise ValueError(
                    f"Word {idx}: unnamed word must keep baseline_unit='unverified', got {w.get('baseline_unit')!r}"
                )
        if grade == "verified_producer" and not w.get("producer_functions"):
            raise ValueError(f"Word {idx}: verified_producer word has empty producer_functions")


def _extract_word_helpers(word):
    out = set()
    for pf in word.get("producer_functions", []):
        for h in pf.get("helper_calls", []):
            out.add(h)
    return sorted(out)


def _extract_word_helper_names(word):
    return sorted({_helper_short_name(h) for h in _extract_word_helpers(word)})


def _extract_word_producers(word):
    return sorted({pf["function_va"].lower() for pf in word.get("producer_functions", [])})


def _extract_word_via_callers(word):
    out = set()
    for pf in word.get("producer_functions", []):
        for c in pf.get("via_callers", []):
            out.add(c.lower())
    return sorted(out)


def _extract_word_resolutions(word):
    return sorted({pf.get("resolution", "direct") for pf in word.get("producer_functions", [])})


def _extract_word_dispatch_routes(word):
    seen = set()
    routes = []
    for pf in word.get("producer_functions", []):
        for dr in pf.get("dispatch_routes", []):
            key = (
                tuple(dr.get("routes", [])),
                str(dr.get("selector", "")).lower(),
                int(dr.get("hop", 0)),
                (dr.get("via_handler") or "").lower() or None,
                pf["function_va"].lower(),
            )
            if key not in seen:
                seen.add(key)
                routes.append({
                    "routes": list(key[0]),
                    "selector": key[1],
                    "hop": key[2],
                    "via_handler": key[3],
                    "producer_function": key[4],
                })
    routes.sort(key=lambda r: (r["routes"], r["selector"], r["hop"], r["via_handler"] or "", r["producer_function"]))
    return routes


def _extract_word_smu_readers(word):
    return sorted({
        c["function_va"].lower()
        for c in word.get("consumer_and_formatter_xrefs", [])
        if c.get("role") == "smu_reader"
    })


def _classify_shared_aliases(words_by_idx, raw_aliases):
    """Classify every shared-source alias group across all common PM words."""
    # Recompute directly from words_by_idx as source of truth, cross-checked against summary
    src_to_indices = defaultdict(list)
    for idx, w in sorted(words_by_idx.items()):
        src = w.get("source_smu_address")
        if src:
            src_to_indices[src.lower()].append(idx)

    computed_groups = {src: sorted(idxs) for src, idxs in src_to_indices.items() if len(idxs) > 1}
    if raw_aliases is not None:
        summary_groups = {
            a["source_smu_address"].lower(): sorted(a["pm_indices"])
            for a in raw_aliases
        }
        if computed_groups != summary_groups:
            raise ValueError("Sweep summary.shared_source_aliases diverges from per-word source_smu_address")

    alias_records = []
    word_alias_role = {}
    for src, idxs in sorted(computed_groups.items()):
        members = [words_by_idx[i] for i in idxs]
        unnamed_idxs = [m["index"] for m in members if m["baseline_status"] == "unnamed_r9_target"]
        named_members = [m for m in members if m["baseline_status"] != "unnamed_r9_target"]
        calibrated_members = [m for m in named_members if m["baseline_status"] == "calibrated_firmware_unit"]
        mechs = sorted({m["export_mechanism"] for m in members})
        post_scales = sorted({
            (
                m["post_scale"]["factor_hex"].lower(),
                m["post_scale"]["kind"],
            )
            if m.get("post_scale")
            else None
            for m in members
        }, key=lambda x: ("", "") if x is None else x)

        if mechs == ["direct_formatter_dpm_share"]:
            if unnamed_idxs:
                alias_kind = "unnamed_dpm_selector_quad"
            else:
                alias_kind = "baseline_dpm_selector_quad"
            algebraic_relation = "shared_u8_state_selector_4way_partition_sum_le_100"
            same_pipeline = False
            boundary_note = (
                "Shared u8 selector byte fans out into 4 disjoint per-state sample-share counters "
                "(sum of 4 states <= 100.0f); shares are sampling counts, not elapsed-time residency "
                "or verified hardware rail/clock identity."
            )
        elif unnamed_idxs and calibrated_members:
            alias_kind = "unnamed_aliases_calibrated_baseline"
            same_pipeline = (len(mechs) == 1 and len(post_scales) == 1)
            algebraic_relation = (
                "exact_1to1_identical_pipeline_mirror"
                if same_pipeline
                else "shared_source_different_aggregation_pipeline"
            )
            boundary_note = (
                "Exact same SMU source address and pipeline as calibrated baseline word(s), proving "
                "algebraic 1:1 numeric identity in static firmware; unnamed word intentionally stays "
                "baseline_unit='unverified' and physical_unit_verified=False until explicitly promoted."
            )
        elif unnamed_idxs and not named_members:
            alias_kind = "unnamed_dual_alias"
            same_pipeline = (len(mechs) == 1 and len(post_scales) == 1)
            algebraic_relation = (
                "exact_1to1_identical_pipeline_mirror"
                if same_pipeline
                else "shared_source_different_aggregation_pipeline"
            )
            boundary_note = (
                "Both PM indices read the exact same SMU RAM source address with identical aggregation; "
                "proves exact pairwise equality between PM slots without establishing physical unit."
            )
        elif set(mechs) == {"b100_averaged", "b330_sample_max"}:
            alias_kind = "baseline_mean_vs_sample_max_pair"
            same_pipeline = False
            algebraic_relation = "sample_max_ge_sample_mean_over_same_source"
            boundary_note = (
                "Both baseline slots read the same SMU float: one averages over N ticks (b100), "
                "one retains interval maximum (b330), so max >= mean algebraically."
            )
        else:
            alias_kind = "other_shared_source_alias"
            same_pipeline = (len(mechs) == 1 and len(post_scales) == 1)
            algebraic_relation = (
                "exact_1to1_identical_pipeline_mirror"
                if same_pipeline
                else "shared_source_mixed_pipeline"
            )
            boundary_note = "Shared SMU RAM source address; physical unit remains unverified."

        rec = {
            "source_smu_address": src,
            "alias_kind": alias_kind,
            "pm_indices": idxs,
            "unnamed_pm_indices": unnamed_idxs,
            "named_baseline_peers": [
                {
                    "index": m["index"],
                    "baseline_status": m["baseline_status"],
                    "baseline_unit": m["baseline_unit"],
                    "baseline_label": m.get("baseline_label"),
                    "export_mechanism": m["export_mechanism"],
                }
                for m in named_members
            ],
            "export_mechanisms": mechs,
            "same_aggregation_pipeline": same_pipeline,
            "algebraic_relation": algebraic_relation,
            "producer_functions": sorted({
                fn for m in members for fn in _extract_word_producers(m)
            }),
            "physical_unit_verified": False,
            "unit_boundary_note": boundary_note,
        }
        alias_records.append(rec)
        for i in idxs:
            word_alias_role[i] = {
                "alias_kind": alias_kind,
                "source_smu_address": src,
                "peer_indices": [p for p in idxs if p != i],
                "calibrated_baseline_peers": [
                    {
                        "index": m["index"],
                        "baseline_unit_reference": m["baseline_unit"],
                        "baseline_label": m.get("baseline_label"),
                    }
                    for m in calibrated_members
                    if m["index"] != i
                ],
                "algebraic_relation": algebraic_relation,
                "same_aggregation_pipeline": same_pipeline,
            }

    return alias_records, word_alias_role


def _build_dpm_domain_pairings(words_by_idx):
    """Reconstruct DPM domains 0..N and auxiliary table from formatter notes + producer/RAM pairing."""
    # Step 1: parse all formatted DPM policy and share words across all 301 words
    domains = {}

    def _ensure_dom(dom_key):
        if dom_key not in domains:
            domains[dom_key] = {
                "domain_id": dom_key,
                "policy_words": [],
                "share_words": [],
                "current_words": [],
                "policy_tables": defaultdict(list),
                "formatter_pcs": set(),
            }
        return domains[dom_key]

    # Map domain -> producers appearing in its formatted share/policy words
    dom_formatted_prods = defaultdict(set)
    word_dpm_role = {}

    for idx, w in sorted(words_by_idx.items()):
        mech = w.get("export_mechanism")
        if mech not in ("direct_formatter_dpm_policy", "direct_formatter_dpm_share"):
            continue
        note = w.get("formatter_note") or ""
        m = _DPM_NOTE_RE.match(note)
        if m:
            dom_raw = m.group(1)
            body = m.group(2).strip()
            fmt_pc = m.group(3).lower()
            dom_key = "auxiliary" if dom_raw == "auxiliary" else f"domain_{int(dom_raw)}"
            reverse_order = True
        else:
            # Named DPM domain 0 words (67..86) have no reverse-slot formatter_note
            dom_key = "domain_0"
            body = (w.get("baseline_label") or "").strip()
            fmt_pc = "0x0002d035"
            reverse_order = False

        dom = _ensure_dom(dom_key)
        dom["formatter_pcs"].add(fmt_pc)
        prods = _extract_word_producers(w)
        dom_formatted_prods[dom_key].update(prods)

        if mech == "direct_formatter_dpm_share":
            sm = _DPM_SHARE_RE.match(body)
            state = int(sm.group(1)) if sm else None
            if state is None:
                m_st = re.search(r"state (\d+)", body)
                state = int(m_st.group(1)) if m_st else None
            dom["share_words"].append({
                "index": idx,
                "state": state,
                "evidence_grade": w["evidence_grade"],
                "baseline_status": w["baseline_status"],
                "source_smu_address": w.get("source_smu_address"),
                "reverse_slot_order": reverse_order,
                "producer_functions": prods,
            })
            word_dpm_role[idx] = {
                "domain_id": dom_key,
                "role": "dpm_sample_share",
                "state": state,
                "table_name": "sample_share",
                "reverse_slot_order": reverse_order,
            }
        else:
            tm = _DPM_TABLE_RE.match(body)
            if tm:
                tname = tm.group(1).strip() or "table"
                state = int(tm.group(2))
            else:
                m_st = re.search(r"DPM state (\d+)\s+(.*)", body)
                if m_st:
                    state = int(m_st.group(1))
                    tname = m_st.group(2).strip()
                else:
                    state = None
                    tname = body or "policy_table"
            entry = {
                "index": idx,
                "state": state,
                "table_name": tname,
                "evidence_grade": w["evidence_grade"],
                "baseline_status": w["baseline_status"],
                "source_smu_address": w.get("source_smu_address"),
                "reverse_slot_order": reverse_order,
                "producer_functions": prods,
            }
            dom["policy_words"].append(entry)
            dom["policy_tables"][tname].append(entry)
            word_dpm_role[idx] = {
                "domain_id": dom_key,
                "role": "dpm_policy_entry",
                "state": state,
                "table_name": tname,
                "reverse_slot_order": reverse_order,
            }

    # Step 2: identify multi-domain bridge functions (touching >= 2 distinct DPM domains)
    fn_to_doms = defaultdict(set)
    for dk, fns in dom_formatted_prods.items():
        for fn in fns:
            fn_to_doms[fn].add(dk)
    bridge_fns = sorted(fn for fn, dks in fn_to_doms.items() if len(dks) >= 2)
    bridge_fn_set = set(bridge_fns)

    dom_exclusive_prods = {
        dk: {fn for fn in fns if fn not in bridge_fn_set}
        for dk, fns in dom_formatted_prods.items()
    }
    dom_selector_addrs = {}
    for dk, dom in domains.items():
        sels = sorted({sw["source_smu_address"].lower() for sw in dom["share_words"] if sw.get("source_smu_address")})
        dom_selector_addrs[dk] = _hex_int(sels[0]) if sels else None

    # Step 3: automatically pair b100_averaged current-value words to each DPM domain
    # Rule: shares >=1 domain-exclusive producer VA AND source_smu_address within +-0x40 of selector byte
    for idx, w in sorted(words_by_idx.items()):
        if idx in word_dpm_role:
            continue
        if w.get("evidence_grade") != "verified_producer":
            continue
        if w.get("export_mechanism") != "b100_averaged":
            continue
        src_int = _hex_int(w.get("source_smu_address"))
        if src_int is None:
            continue
        w_prods = set(_extract_word_producers(w))
        candidates = []
        for dk in sorted(domains):
            sel_int = dom_selector_addrs.get(dk)
            if sel_int is None:
                continue
            overlap = sorted(w_prods & dom_exclusive_prods.get(dk, set()))
            if not overlap:
                continue
            delta = abs(src_int - sel_int)
            if delta <= 0x40:
                candidates.append((delta, dk, overlap))
        if candidates:
            candidates.sort(key=lambda item: (item[0], item[1]))
            best_delta, best_dom, best_overlap = candidates[0]
            domains[best_dom]["current_words"].append({
                "index": idx,
                "baseline_status": w["baseline_status"],
                "source_smu_address": w["source_smu_address"],
                "selector_byte_delta_bytes": src_int - dom_selector_addrs[best_dom],
                "shared_domain_producers": best_overlap,
                "shared_source_with_indices": list(w.get("shared_source_with_indices", [])),
            })
            word_dpm_role[idx] = {
                "domain_id": best_dom,
                "role": "dpm_current_averaged",
                "state": None,
                "table_name": "current_averaged",
                "reverse_slot_order": False,
                "selector_byte_delta_bytes": src_int - dom_selector_addrs[best_dom],
                "shared_domain_producers": best_overlap,
            }

    # Format final ordered domain summaries
    def _dom_sort_key(dk):
        if dk == "auxiliary":
            return (1, 999)
        return (0, int(dk.split("_", 1)[1]))

    domain_list = []
    for dk in sorted(domains, key=_dom_sort_key):
        dom = domains[dk]
        all_members = (
            [x["index"] for x in dom["current_words"]]
            + [x["index"] for x in dom["policy_words"]]
            + [x["index"] for x in dom["share_words"]]
        )
        unnamed_verified = sorted(
            i for i in all_members
            if words_by_idx[i]["baseline_status"] == "unnamed_r9_target"
            and words_by_idx[i]["evidence_grade"] == "verified_producer"
        )
        unnamed_opaque = sorted(
            i for i in all_members
            if words_by_idx[i]["baseline_status"] == "unnamed_r9_target"
            and words_by_idx[i]["evidence_grade"] != "verified_producer"
        )
        named_all = sorted(
            i for i in all_members
            if words_by_idx[i]["baseline_status"] != "unnamed_r9_target"
        )
        all_prods = sorted({
            fn for i in all_members for fn in _extract_word_producers(words_by_idx[i])
        })
        all_mmio = sorted({
            m for i in all_members for m in words_by_idx[i].get("source_mmio_or_registers", [])
        })
        all_helpers = sorted({
            h for i in all_members for h in _extract_word_helpers(words_by_idx[i])
        })
        all_routes = []
        seen_r = set()
        for i in all_members:
            for dr in _extract_word_dispatch_routes(words_by_idx[i]):
                key = (tuple(dr["routes"]), dr["selector"], dr["hop"], dr["via_handler"], dr["producer_function"])
                if key not in seen_r:
                    seen_r.add(key)
                    all_routes.append(dr)

        tables_out = {}
        for tname in sorted(dom["policy_tables"]):
            entries = sorted(dom["policy_tables"][tname], key=lambda e: (e["index"], e["state"] if e["state"] is not None else -1))
            tables_out[tname] = {
                "pm_indices": [e["index"] for e in entries],
                "verified_indices": [e["index"] for e in entries if e["evidence_grade"] == "verified_producer"],
                "opaque_indices": [e["index"] for e in entries if e["evidence_grade"] != "verified_producer"],
                "source_smu_addresses": [e["source_smu_address"] for e in entries],
                "states_in_pm_order": [e["state"] for e in entries],
                "reverse_slot_order": any(e["reverse_slot_order"] for e in entries),
            }

        shares_sorted = sorted(dom["share_words"], key=lambda e: e["index"])
        cur_sorted = sorted(dom["current_words"], key=lambda e: e["index"])
        domain_list.append({
            "domain_id": dk,
            "selector_smu_address": _fmt_hex(dom_selector_addrs[dk]) if dom_selector_addrs[dk] is not None else None,
            "current_averaged_words": cur_sorted,
            "policy_table_count": len(tables_out),
            "policy_tables": tables_out,
            "share_quad": {
                "pm_indices": [e["index"] for e in shares_sorted],
                "states_in_pm_order": [e["state"] for e in shares_sorted],
                "reverse_slot_order": any(e["reverse_slot_order"] for e in shares_sorted),
                "post_scale_factor_f32": 100.0 if shares_sorted else None,
                "algebraic_sum_bound": "sum(4 states) <= 100.0f (sample-count share, not elapsed time)" if shares_sorted else None,
            },
            "unnamed_verified_count": len(unnamed_verified),
            "unnamed_verified_indices": unnamed_verified,
            "unnamed_opaque_count": len(unnamed_opaque),
            "unnamed_opaque_indices": unnamed_opaque,
            "named_baseline_count": len(named_all),
            "named_baseline_indices": named_all,
            "exclusive_producer_functions": sorted(dom_exclusive_prods.get(dk, set())),
            "bridge_producer_functions": sorted(set(all_prods) & bridge_fn_set),
            "all_producer_functions": all_prods,
            "mmio_registers": all_mmio,
            "helper_calls": all_helpers,
            "dispatch_routes": all_routes,
            "physical_clock_or_rail_identity_verified": False,
            "physical_unit_verified": False,
        })

    return domain_list, word_dpm_role, bridge_fns


def _classify_algebraic_scale(word, alias_info):
    """Assign exactly one mutually exclusive algebraic scale/conversion class.

    Strictly distinguishes firmware algebraic transformations from unverified
    physical units: NEVER emits a physical unit claim (W, A, V, MHz, deg C, %).
    """
    mech = word["export_mechanism"]
    ps = word.get("post_scale")

    if ps is not None:
        factor_hex = ps["factor_hex"].lower()
        factor_f32 = ps["factor_f32"]
        kind = ps["kind"]
        if kind == "sample_share_pct" and factor_hex == "0x42c80000":
            return (
                "algebraic_dpm_sample_share_x100",
                "float32(u32_state_count) * (100.0f / float32(N_samples))",
                "Dimensionless 4-state sample-count share on [0, 100] scale; sampling count only, "
                "not elapsed-time residency and not verified physical clock/rail identity.",
            )
        if mech == "acc_ext_u8_pct" and factor_hex == "0x42c80000":
            return (
                "algebraic_u8_sample_mean_x100",
                "(sum(ufloat(u8_src)) / float32(N_samples)) * 100.0f",
                "Mean of u8 status byte multiplied by 100.0f (dimensionless [0, 100] only if producer "
                "writes {0, 1}); underlying hardware event/status semantics remain unverified.",
            )
        if mech == "acc_ext_u32sum_pct" and factor_hex == "0x42c80000":
            return (
                "algebraic_u8_u32sum_share_x100",
                "ufloat(sum_u32(u8_src)) * (100.0f / float32(N_samples))",
                "Exact 100.0f / N_samples scaling over uint32-summed u8 samples; underlying event "
                "semantics and physical meaning remain unverified.",
            )
        if factor_hex == "0x42c80000":
            return (
                "algebraic_f32_avg_post_scale_x100",
                "(sum(f32_src) / float32(N_samples)) * 100.0f",
                "Exact 100.0f post-average float32 multiplier in publisher 0x2ce2c; proves ratio-to-100 "
                "rescaling only, NOT physical unit or event identity.",
            )
        if factor_hex == "0x447a0000":
            return (
                "algebraic_f32_avg_post_scale_x1000",
                "(sum(f32_src) / float32(N_samples)) * 1000.0f",
                "Exact 1000.0f post-average float32 multiplier in publisher 0x2ce2c; proves 10^3 prefix "
                "rescaling only, NOT the base physical unit (e.g. W/mW, A/mA, V/mV, GHz/MHz).",
            )
        if factor_hex == "0x58635fa9":
            return (
                "algebraic_f32_avg_post_scale_1e15",
                "(sum(f32_src) / float32(N_samples)) * float32(0x58635fa9) [~1e15f]",
                "Exact 0x58635fa9 (~1e15f) post-average float32 multiplier in publisher 0x2ce2c; "
                "algebraic constant verified in firmware, physical dimension unverified.",
            )
        return (
            f"algebraic_post_scale_{factor_hex}",
            f"(normalized_value) * float32({factor_hex}) [{factor_f32}]",
            "Verified static post-normalization float32 multiplier; physical unit unverified.",
        )

    # No post-normalization multiplier (1.0x export path)
    if alias_info and alias_info["alias_kind"] == "unnamed_aliases_calibrated_baseline":
        peers = [str(p["index"]) for p in alias_info["calibrated_baseline_peers"]]
        return (
            "algebraic_exact_alias_of_calibrated_source",
            f"1.0x exact same SMU source address as calibrated baseline word(s) [{', '.join(peers)}]",
            "Algebraic 1:1 identical SMU RAM source and b100 sample-mean pipeline as calibrated "
            "baseline word(s); intentionally kept baseline_unit='unverified' and "
            "physical_unit_verified=False until independently promoted.",
        )
    if mech == "acc_ext_u8_mean":
        return (
            "algebraic_u8_to_f32_sample_mean_x1",
            "sum(ufloat(u8_src)) / float32(N_samples)",
            "Unscaled (1.0x) uint8-to-float32 sample mean on [0.0, 255.0] numeric domain; "
            "physical quantity unverified.",
        )
    if mech == "direct_formatter_smn_byte":
        return (
            "algebraic_smn_or_remote_top_byte_u8_to_f32_gated",
            "ufloat((reg32 >> 24) & 0xff) if target_present else retain_stale_slot",
            "Top-byte (bits[31:24]) unsigned integer cast to float32 on [0.0, 255.0], gated by "
            "target presence bit; physical register semantics unverified.",
        )
    if mech == "direct_formatter_dpm_policy":
        return (
            "algebraic_unscaled_dpm_policy_table_f32",
            "1.0x direct float32 policy-table snapshot (reverse slot order)",
            "Unscaled firmware policy table float32 copied directly into PM output (not averaged, "
            "not measured); physical clock/voltage domain identity unverified.",
        )
    if mech == "acc_ext_target_mean":
        return (
            "algebraic_unscaled_target_mean_f32",
            "sum(f32_src[target]) / float32(N_samples)",
            "Unscaled (1.0x) per-target float32 sample mean; physical dimension and physical "
            "target-to-CCD silicon binding remain unverified.",
        )
    if mech == "b100_averaged":
        return (
            "algebraic_unscaled_b100_mean_f32",
            "sum(f32_src) / float32(N_samples)",
            "Unscaled (1.0x) b100 float32 sample mean; producer-internal calibration constants and "
            "physical unit remain unverified.",
        )
    if mech == "direct_ram_copy":
        return (
            "algebraic_unscaled_direct_ram_copy",
            "1.0x verbatim non-averaged 32-bit SMU RAM snapshot",
            "Instantaneous non-averaged 32-bit RAM word copy; physical unit unverified.",
        )
    return (
        f"algebraic_other_{mech}",
        f"1.0x {mech}",
        "Unscaled static export path; physical unit unverified.",
    )


def _build_svi3_and_mmio_chains(words_by_idx, v_unnamed, word_alias_role):
    """Classify SVI3 upstream chains, MMIO/SMN register groups, and helper chains."""
    # Identify calibrated SVI baseline words & their producer functions
    calibrated_svi_words = [
        w for w in words_by_idx.values()
        if w["baseline_status"] == "calibrated_firmware_unit"
        and (w.get("baseline_label") or "").startswith("SVI channel ")
    ]
    svi_baseline_prods = defaultdict(list)
    svi_downstream_readers = defaultdict(list)
    for w in calibrated_svi_words:
        for fn in _extract_word_producers(w):
            svi_baseline_prods[fn].append(w["index"])
        for rdr in _extract_word_smu_readers(w):
            svi_downstream_readers[rdr].append(w["index"])

    svi_direct = []
    svi_exact_alias = []
    svi_shared_producer = []
    svi_consumer_outputs = []
    svi_consumer_feeders = []
    word_svi3_relation = {}

    for w in v_unnamed:
        idx = w["index"]
        prods = _extract_word_producers(w)
        hnames = set(_extract_word_helper_names(w))
        readers = _extract_word_smu_readers(w)
        alias_info = word_alias_role.get(idx)

        direct_svi_helpers = sorted(hnames & SVI3_DIRECT_HELPER_NAMES)
        shared_svi_fns = sorted(fn for fn in prods if fn in svi_baseline_prods)
        consumer_svi_fns = sorted(fn for fn in prods if fn in svi_downstream_readers)
        feeder_to_svi_consumers = sorted(r for r in readers if r in svi_downstream_readers)

        rel_tags = []
        if direct_svi_helpers:
            rel_tags.append("svi3_direct_reg_helper")
            svi_direct.append({
                "index": idx,
                "source_smu_address": w.get("source_smu_address"),
                "producer_functions": prods,
                "svi3_helpers": direct_svi_helpers,
                "mmio_registers": w.get("source_mmio_or_registers", []),
                "dispatch_routes": _extract_word_dispatch_routes(w),
                "physical_unit_verified": False,
            })
        if alias_info and alias_info["alias_kind"] == "unnamed_aliases_calibrated_baseline":
            rel_tags.append("svi3_exact_source_alias")
            svi_exact_alias.append({
                "index": idx,
                "source_smu_address": w.get("source_smu_address"),
                "calibrated_baseline_peers": alias_info["calibrated_baseline_peers"],
                "producer_functions": prods,
                "algebraic_relation": alias_info["algebraic_relation"],
                "physical_unit_verified": False,
            })
        elif shared_svi_fns:
            rel_tags.append("svi3_shared_producer_sibling")
            svi_shared_producer.append({
                "index": idx,
                "source_smu_address": w.get("source_smu_address"),
                "shared_producer_functions": shared_svi_fns,
                "svi_baseline_peer_indices": sorted({
                    bi for fn in shared_svi_fns for bi in svi_baseline_prods[fn]
                }),
                "physical_unit_verified": False,
            })
        if consumer_svi_fns:
            rel_tags.append("svi3_downstream_consumer_output")
            svi_consumer_outputs.append({
                "index": idx,
                "source_smu_address": w.get("source_smu_address"),
                "consumer_producer_functions": consumer_svi_fns,
                "svi_inputs_read_by_producer": sorted({
                    bi for fn in consumer_svi_fns for bi in svi_downstream_readers[fn]
                }),
                "mmio_registers": w.get("source_mmio_or_registers", []),
                "physical_unit_verified": False,
            })
        if feeder_to_svi_consumers and "svi3_exact_source_alias" not in rel_tags:
            rel_tags.append("feeds_svi3_downstream_consumer")
            svi_consumer_feeders.append({
                "index": idx,
                "source_smu_address": w.get("source_smu_address"),
                "producer_functions": prods,
                "downstream_svi_consumer_readers": feeder_to_svi_consumers,
                "physical_unit_verified": False,
            })

        word_svi3_relation[idx] = rel_tags if rel_tags else ["no_static_svi3_link"]

    # MMIO / SMN register groups (exact register + bank + strided windows)
    reg_to_words = defaultdict(list)
    bank_to_regs = defaultdict(set)
    bank_to_words = defaultdict(set)
    no_mmio_words = []

    for w in v_unnamed:
        idx = w["index"]
        mmio_list = sorted({m.lower() for m in w.get("source_mmio_or_registers", [])})
        if not mmio_list:
            no_mmio_words.append(idx)
            continue
        for m in mmio_list:
            reg_to_words[m].append(idx)
            bank = _classify_mmio_bank(_hex_int(m))
            bank_to_regs[bank].add(m)
            bank_to_words[bank].add(idx)

    register_banks = []
    for bank in sorted(bank_to_regs):
        regs = sorted(bank_to_regs[bank])
        w_idxs = sorted(bank_to_words[bank])
        register_banks.append({
            "bank_id": bank,
            "unique_register_count": len(regs),
            "word_count": len(w_idxs),
            "pm_indices": w_idxs,
            "register_windows": _detect_register_windows(regs),
            "registers": regs,
            "producer_functions": sorted({
                fn for i in w_idxs for fn in _extract_word_producers(words_by_idx[i])
            }),
            "physical_unit_verified": False,
        })

    exact_registers = [
        {
            "register": reg,
            "bank_id": _classify_mmio_bank(_hex_int(reg)),
            "word_count": len(idxs),
            "pm_indices": sorted(idxs),
            "producer_functions": sorted({
                fn for i in idxs for fn in _extract_word_producers(words_by_idx[i])
            }),
        }
        for reg, idxs in sorted(reg_to_words.items())
    ]

    # Helper call chains across 224 verified unnamed words
    helper_to_words = defaultdict(list)
    for w in v_unnamed:
        for h in _extract_word_helpers(w):
            helper_to_words[h].append(w["index"])
    helper_chains = [
        {
            "helper": h,
            "helper_va": _helper_va(h),
            "helper_name": _helper_short_name(h),
            "word_count": len(idxs),
            "pm_indices": sorted(idxs),
        }
        for h, idxs in sorted(helper_to_words.items())
    ]

    # Breakdown of words with no direct 1-hop MMIO address
    no_mmio_by_helper_tag = defaultdict(list)
    for idx in no_mmio_words:
        hnames = _extract_word_helper_names(words_by_idx[idx])
        interesting = [h for h in hnames if h not in ("smu_lock", "smu_unlock")]
        tag = "+".join(interesting) if interesting else "ram_or_internal_arithmetic_only"
        no_mmio_by_helper_tag[tag].append(idx)

    svi3_summary = {
        "direct_svi3_reg_helper_words": svi_direct,
        "exact_calibrated_svi_source_alias_words": svi_exact_alias,
        "shared_svi_producer_sibling_words": svi_shared_producer,
        "svi_downstream_consumer_output_words": svi_consumer_outputs,
        "feeds_svi_downstream_consumer_words": svi_consumer_feeders,
        "counts": {
            "direct_svi3_reg_helper": len(svi_direct),
            "exact_calibrated_svi_source_alias": len(svi_exact_alias),
            "shared_svi_producer_sibling": len(svi_shared_producer),
            "svi_downstream_consumer_output": len(svi_consumer_outputs),
            "feeds_svi_downstream_consumer": len(svi_consumer_feeders),
        },
        "physical_rail_identity_verified": False,
        "physical_unit_verified": False,
    }
    mmio_summary = {
        "unique_register_count": len(exact_registers),
        "words_with_mmio_or_smn_count": len(v_unnamed) - len(no_mmio_words),
        "words_without_direct_mmio_count": len(no_mmio_words),
        "register_banks": register_banks,
        "all_register_windows": _detect_register_windows(list(reg_to_words.keys())),
        "exact_registers": exact_registers,
        "no_direct_mmio_breakdown": {
            tag: sorted(idxs) for tag, idxs in sorted(no_mmio_by_helper_tag.items())
        },
        "upstream_helper_chains": helper_chains,
    }
    return svi3_summary, mmio_summary, word_svi3_relation


def _build_producer_clusters(words_by_idx, v_unnamed, word_dpm_role, dpm_bridge_fns):
    """Build exact-signature partition, raw connected components, and domain-refined clusters."""
    # Map every producer function VA to any named baseline words it also produces
    fn_to_named = defaultdict(list)
    for w in words_by_idx.values():
        if w["baseline_status"] != "unnamed_r9_target":
            for fn in _extract_word_producers(w):
                fn_to_named[fn].append({
                    "index": w["index"],
                    "baseline_status": w["baseline_status"],
                    "baseline_unit": w["baseline_unit"],
                    "baseline_label": w.get("baseline_label"),
                })
    for fn in fn_to_named:
        fn_to_named[fn].sort(key=lambda r: r["index"])

    # 1. Exact producer-function signature partition (every verified unnamed word in exactly 1 group)
    sig_groups = defaultdict(list)
    for w in v_unnamed:
        sig = tuple(_extract_word_producers(w))
        sig_groups[sig].append(w["index"])
    exact_signatures = []
    for sig, idxs in sorted(sig_groups.items(), key=lambda kv: (-len(kv[1]), kv[1][0], kv[0])):
        exact_signatures.append({
            "producer_signature": list(sig),
            "word_count": len(idxs),
            "pm_indices": sorted(idxs),
            "export_mechanisms": sorted({words_by_idx[i]["export_mechanism"] for i in idxs}),
        })

    # 2. Raw bipartite connected components (word <-> producer VA)
    def _connected_components(word_subset, excluded_edge_fns=frozenset()):
        adj_w = defaultdict(set)
        adj_f = defaultdict(set)
        for idx in word_subset:
            fns = [fn for fn in _extract_word_producers(words_by_idx[idx]) if fn not in excluded_edge_fns]
            if not fns:
                fns = _extract_word_producers(words_by_idx[idx])
            for fn in fns:
                adj_w[idx].add(fn)
                adj_f[fn].add(idx)
        seen = set()
        comps = []
        for idx in sorted(word_subset):
            if idx in seen:
                continue
            stack = [idx]
            cw = set()
            while stack:
                cur = stack.pop()
                if cur in seen:
                    continue
                seen.add(cur)
                cw.add(cur)
                for fn in adj_w[cur]:
                    for nxt in adj_f[fn]:
                        if nxt not in seen:
                            stack.append(nxt)
            all_fns = sorted({fn for i in cw for fn in _extract_word_producers(words_by_idx[i])})
            comps.append((sorted(cw), all_fns))
        comps.sort(key=lambda pair: (-len(pair[0]), pair[0][0]))
        return comps

    all_v_idxs = [w["index"] for w in v_unnamed]
    raw_comps = _connected_components(all_v_idxs)
    raw_comp_records = [
        {
            "component_id": f"cc_{i:02d}",
            "word_count": len(cw),
            "pm_indices": cw,
            "producer_functions": cf,
            "contains_dpm_bridge_functions": sorted(set(cf) & set(dpm_bridge_fns)),
        }
        for i, (cw, cf) in enumerate(raw_comps)
    ]

    # 3. Domain-refined producer clusters (strictly partitioning all 224 words without merging
    #    distinct DPM domains through global reset/init bridge functions).
    #    Step 3a: DPM-paired verified unnamed words group cleanly by their DPM domain_id.
    #    Step 3b: Non-DPM verified unnamed words group by connected components (excluding DPM bridge fns).
    refined_raw = []
    dpm_by_dom = defaultdict(list)
    non_dpm_idxs = []
    for idx in all_v_idxs:
        dpm_info = word_dpm_role.get(idx)
        if dpm_info is not None:
            dpm_by_dom[dpm_info["domain_id"]].append(idx)
        else:
            non_dpm_idxs.append(idx)

    for dk, idxs in sorted(dpm_by_dom.items()):
        fns = sorted({fn for i in idxs for fn in _extract_word_producers(words_by_idx[i])})
        refined_raw.append((f"dpm_{dk}", "dpm_domain_cluster", sorted(idxs), fns))

    non_dpm_comps = _connected_components(non_dpm_idxs, excluded_edge_fns=set(dpm_bridge_fns))
    bridge_set = set(dpm_bridge_fns)
    for cw, cf in non_dpm_comps:
        fn_cov = Counter(fn for i in cw for fn in _extract_word_producers(words_by_idx[i]))
        anchor_fn = min(cf, key=lambda fn: (fn in bridge_set, -fn_cov[fn], fn))
        refined_raw.append((f"prod_{anchor_fn}", "producer_component_cluster", cw, cf))

    refined_raw.sort(key=lambda item: (-len(item[2]), item[2][0], item[0]))

    # Disambiguate cluster IDs if two non-DPM components ever share an anchor_fn via bridge exclusion
    used_ids = Counter()
    clusters = []
    word_to_cluster = {}
    for base_id, ckind, cw, cf in refined_raw:
        used_ids[base_id] += 1
        cid = base_id if used_ids[base_id] == 1 else f"{base_id}_{used_ids[base_id]}"
        for i in cw:
            word_to_cluster[i] = cid

        src_addrs = sorted({
            words_by_idx[i]["source_smu_address"].lower()
            for i in cw
            if words_by_idx[i].get("source_smu_address")
        })
        mmio_regs = sorted({
            m.lower() for i in cw for m in words_by_idx[i].get("source_mmio_or_registers", [])
        })
        helpers = sorted({h for i in cw for h in _extract_word_helpers(words_by_idx[i])})
        readers = sorted({r for i in cw for r in _extract_word_smu_readers(words_by_idx[i])})
        via_callers = sorted({c for i in cw for c in _extract_word_via_callers(words_by_idx[i])})
        resolutions = sorted({r for i in cw for r in _extract_word_resolutions(words_by_idx[i])})
        mechs = dict(sorted(Counter(words_by_idx[i]["export_mechanism"] for i in cw).items()))
        post_scales = sorted({
            f"{words_by_idx[i]['post_scale']['factor_hex']} ({words_by_idx[i]['post_scale']['kind']})"
            for i in cw
            if words_by_idx[i].get("post_scale") is not None
        })
        dispatch = []
        seen_d = set()
        for i in cw:
            for dr in _extract_word_dispatch_routes(words_by_idx[i]):
                key = (tuple(dr["routes"]), dr["selector"], dr["hop"], dr["via_handler"], dr["producer_function"])
                if key not in seen_d:
                    seen_d.add(key)
                    dispatch.append(dr)

        baseline_overlap = {}
        for fn in cf:
            if fn in fn_to_named:
                baseline_overlap[fn] = fn_to_named[fn]

        clusters.append({
            "cluster_id": cid,
            "cluster_kind": ckind,
            "word_count": len(cw),
            "pm_indices": cw,
            "producer_functions": cf,
            "producer_resolutions": resolutions,
            "via_callers": via_callers,
            "export_mechanism_counts": mechs,
            "source_smu_address_range": [src_addrs[0], src_addrs[-1]] if src_addrs else None,
            "unique_source_smu_count": len(src_addrs),
            "mmio_register_count": len(mmio_regs),
            "mmio_register_windows": _detect_register_windows(mmio_regs),
            "helper_calls": helpers,
            "dispatch_routes": dispatch,
            "downstream_smu_readers": readers,
            "post_scale_variants": post_scales,
            "baseline_producer_overlaps": baseline_overlap,
            "physical_unit_verified": False,
        })

    return clusters, exact_signatures, raw_comp_records, word_to_cluster


def _detect_structural_pairings(words_by_idx, v_unnamed):
    """Detect algebraic structural pairings: +0xc policy/consumer pairs, dual-target pairs, odd/even interleaved series."""
    v_set = {w["index"] for w in v_unnamed}

    # 1. +0xc policy-min / consumer subrecord pairs (same 0x1c928 helper pattern as named words 2..11)
    policy_pairs = []
    for w in v_unnamed:
        idx = w["index"]
        nxt = words_by_idx.get(idx + 1)
        if nxt is None or (idx + 1) not in v_set:
            continue
        s0 = _hex_int(w.get("source_smu_address"))
        s1 = _hex_int(nxt.get("source_smu_address"))
        if s0 is None or s1 is None or (s1 - s0) != 0xC:
            continue
        p0 = set(_extract_word_producers(w))
        p1 = set(_extract_word_producers(nxt))
        if (p0 & p1) & _POLICY_LIMIT_HELPERS:
            policy_pairs.append({
                "limit_index": idx,
                "consumer_index": idx + 1,
                "limit_source": w["source_smu_address"],
                "consumer_source": nxt["source_smu_address"],
                "source_delta_bytes": 12,
                "shared_producers": sorted(p0 & p1),
                "post_scale_limit": w.get("post_scale"),
                "post_scale_consumer": nxt.get("post_scale"),
                "algebraic_note": "Adjacent PM pair targeting [rec+0x0] and [rec+0xc] via policy-min helper; physical unit unverified.",
            })

    # 2. Dual-target stride-0xc acc_ext_target_mean pairs
    target_mean_words = [w for w in v_unnamed if w["export_mechanism"] == "acc_ext_target_mean"]
    dual_target_pairs = []
    used_tm = set()
    for w in target_mean_words:
        idx = w["index"]
        if idx in used_tm:
            continue
        nxt = words_by_idx.get(idx + 1)
        if nxt and nxt["index"] in v_set and nxt["export_mechanism"] == "acc_ext_target_mean":
            s0 = _hex_int(w.get("source_smu_address"))
            s1 = _hex_int(nxt.get("source_smu_address"))
            if s0 is not None and s1 is not None:
                dual_target_pairs.append({
                    "target0_index": idx,
                    "target1_index": idx + 1,
                    "target0_source": w["source_smu_address"],
                    "target1_source": nxt["source_smu_address"],
                    "source_stride_bytes": s1 - s0,
                    "producers": sorted(set(_extract_word_producers(w)) | set(_extract_word_producers(nxt))),
                })
                used_tm.add(idx)
                used_tm.add(idx + 1)

    # 3. Presence-gated SMN/remote-reg 2-target pairs
    smn_byte_words = [w for w in v_unnamed if w["export_mechanism"] == "direct_formatter_smn_byte"]
    smn_target_pairs = []
    used_sb = set()
    for w in smn_byte_words:
        idx = w["index"]
        if idx in used_sb:
            continue
        nxt = words_by_idx.get(idx + 1)
        if nxt and nxt["index"] in v_set and nxt["export_mechanism"] == "direct_formatter_smn_byte":
            smn_target_pairs.append({
                "target0_index": idx,
                "target1_index": idx + 1,
                "target0_mmio": w.get("source_mmio_or_registers", []),
                "target1_mmio": nxt.get("source_mmio_or_registers", []),
                "helper_calls": sorted(set(_extract_word_helpers(w)) | set(_extract_word_helpers(nxt))),
                "presence_gated": True,
            })
            used_sb.add(idx)
            used_sb.add(idx + 1)

    # 4. Contiguous odd/even interleaved direct_ram_copy vs b100_averaged runs (length >= 6)
    interleaved_runs = []
    i = 0
    max_idx = max(words_by_idx)
    while i <= max_idx:
        if (
            i in v_set
            and (i + 1) in v_set
            and words_by_idx[i]["export_mechanism"] == "direct_ram_copy"
            and words_by_idx[i + 1]["export_mechanism"] == "b100_averaged"
        ):
            odd_idxs = []
            even_idxs = []
            j = i
            while (
                j in v_set
                and (j + 1) in v_set
                and words_by_idx[j]["export_mechanism"] == "direct_ram_copy"
                and words_by_idx[j + 1]["export_mechanism"] == "b100_averaged"
            ):
                odd_idxs.append(j)
                even_idxs.append(j + 1)
                j += 2
            if len(odd_idxs) >= 4:
                interleaved_runs.append({
                    "start_index": odd_idxs[0],
                    "end_index": even_idxs[-1],
                    "pair_count": len(odd_idxs),
                    "direct_copy_indices": odd_idxs,
                    "averaged_indices": even_idxs,
                    "direct_copy_producers": sorted({
                        fn for k in odd_idxs for fn in _extract_word_producers(words_by_idx[k])
                    }),
                    "averaged_producers": sorted({
                        fn for k in even_idxs for fn in _extract_word_producers(words_by_idx[k])
                    }),
                })
                i = j
                continue
        i += 1

    return {
        "policy_min_subrecord_pairs": policy_pairs,
        "dual_target_extended_acc_pairs": dual_target_pairs,
        "dual_target_presence_gated_smn_pairs": smn_target_pairs,
        "interleaved_direct_vs_averaged_series": interleaved_runs,
    }


def classify_sweep(sweep, source_sweep_sha256=None):
    """Run full deterministic upstream producer-chain & scale classification on a validated sweep dict."""
    validate_sweep_input(sweep)

    words = sorted(sweep["words"], key=lambda w: w["index"])
    words_by_idx = {w["index"]: w for w in words}
    unnamed_all = [w for w in words if w["baseline_status"] == "unnamed_r9_target"]
    v_unnamed = [w for w in unnamed_all if w["evidence_grade"] == "verified_producer"]
    o_unnamed = [w for w in unnamed_all if w["evidence_grade"] != "verified_producer"]
    named_all = [w for w in words if w["baseline_status"] != "unnamed_r9_target"]

    # Dimension E: Exact shared-source aliases
    raw_aliases = sweep.get("summary", {}).get("shared_source_aliases")
    alias_records, word_alias_role = _classify_shared_aliases(words_by_idx, raw_aliases)

    # Dimension D: DPM domain pairings
    dpm_domains, word_dpm_role, dpm_bridge_fns = _build_dpm_domain_pairings(words_by_idx)

    # Dimension A: Producer function clusters
    producer_clusters, exact_signatures, raw_components, word_to_cluster = _build_producer_clusters(
        words_by_idx, v_unnamed, word_dpm_role, dpm_bridge_fns
    )

    # Dimension B: SVI3 / SMN / MMIO register & helper chains
    svi3_chains, mmio_chains, word_svi3_relation = _build_svi3_and_mmio_chains(
        words_by_idx, v_unnamed, word_alias_role
    )

    # Dimension C: Post-normalization multipliers & algebraic scale/conversion classes
    scale_groups = defaultdict(list)
    scale_meta = {}
    post_mult_groups = defaultdict(list)
    classified_words = []

    for w in v_unnamed:
        idx = w["index"]
        alias_info = word_alias_role.get(idx)
        dpm_info = word_dpm_role.get(idx)
        scale_cls, alg_formula, boundary_note = _classify_algebraic_scale(w, alias_info)

        scale_groups[scale_cls].append(idx)
        if scale_cls not in scale_meta:
            scale_meta[scale_cls] = (alg_formula, boundary_note)

        ps = w.get("post_scale")
        if ps is not None:
            mkey = (ps["factor_hex"].lower(), float(ps["factor_f32"]), ps["kind"])
            post_mult_groups[mkey].append(idx)

        mmio_regs = sorted({m.lower() for m in w.get("source_mmio_or_registers", [])})
        mmio_banks = sorted({_classify_mmio_bank(_hex_int(m)) for m in mmio_regs})

        classified_words.append({
            "index": idx,
            "byte_offset": w["byte_offset"],
            "output_ram_address": w["output_ram_address"],
            "source_smu_address": w.get("source_smu_address"),
            "export_mechanism": w["export_mechanism"],
            "store_format": w["store_format"],
            "store_width_bytes": w["store_width_bytes"],
            "producer_cluster_id": word_to_cluster[idx],
            "producer_functions": _extract_word_producers(w),
            "producer_resolutions": _extract_word_resolutions(w),
            "via_callers": _extract_word_via_callers(w),
            "dispatch_routes": _extract_word_dispatch_routes(w),
            "helper_calls": _extract_word_helpers(w),
            "downstream_smu_readers": _extract_word_smu_readers(w),
            "svi3_upstream_relations": word_svi3_relation[idx],
            "mmio_register_banks": mmio_banks,
            "mmio_registers": mmio_regs,
            "dpm_pairing": dpm_info,
            "shared_source_alias": alias_info,
            "post_scale": ps,
            "algebraic_scale_class": scale_cls,
            "algebraic_formula": alg_formula,
            "baseline_unit": "unverified",
            "promoted_physical_unit": None,
            "physical_unit_verified": False,
            "unit_boundary_note": boundary_note,
        })

    scale_class_records = []
    for cls_id, idxs in sorted(scale_groups.items(), key=lambda kv: (-len(kv[1]), kv[0])):
        formula, bnote = scale_meta[cls_id]
        scale_class_records.append({
            "algebraic_scale_class": cls_id,
            "word_count": len(idxs),
            "pm_indices": sorted(idxs),
            "algebraic_formula": formula,
            "has_post_normalization_multiplier": any(
                words_by_idx[i].get("post_scale") is not None for i in idxs
            ),
            "physical_unit_verified": False,
            "unit_boundary_note": bnote,
        })

    post_mult_records = []
    for (fhex, ff32, kind), idxs in sorted(post_mult_groups.items(), key=lambda kv: (-len(kv[1]), kv[0])):
        post_mult_records.append({
            "factor_hex": fhex,
            "factor_f32": ff32,
            "kind": kind,
            "word_count": len(idxs),
            "pm_indices": sorted(idxs),
            "publisher_pcs": sorted({
                words_by_idx[i]["post_scale"]["pc"].lower()
                for i in idxs
                if words_by_idx[i].get("post_scale") and words_by_idx[i]["post_scale"].get("pc")
            }),
            "export_mechanisms": sorted({words_by_idx[i]["export_mechanism"] for i in idxs}),
            "physical_unit_verified": False,
        })

    # Also summarize by unique factor_hex across unnamed verified words
    factor_rollup = defaultdict(list)
    for rec in post_mult_records:
        factor_rollup[(rec["factor_hex"], rec["factor_f32"])].extend(rec["pm_indices"])
    post_factor_rollup = [
        {
            "factor_hex": fhex,
            "factor_f32": ff32,
            "word_count": len(idxs),
            "pm_indices": sorted(idxs),
            "physical_unit_verified": False,
        }
        for (fhex, ff32), idxs in sorted(factor_rollup.items(), key=lambda kv: (-len(kv[1]), kv[0]))
    ]

    # Structural pairings (policy-min pairs, dual-target pairs, odd/even interleaved series)
    structural_pairings = _detect_structural_pairings(words_by_idx, v_unnamed)

    # Strictly separate opaque unnamed words (never promoted or misclassified)
    opaque_records = [
        {
            "index": w["index"],
            "byte_offset": w["byte_offset"],
            "source_smu_address": w.get("source_smu_address"),
            "export_mechanism": w["export_mechanism"],
            "source_image_initial_u32": w.get("source_image_initial_u32"),
            "source_image_initial_f32": w.get("source_image_initial_f32"),
            "opaque_reason": w.get("opaque_reason"),
            "formatter_note": w.get("formatter_note"),
            "dpm_pairing": word_dpm_role.get(w["index"]),
            "evidence_grade": w["evidence_grade"],
            "baseline_unit": "unverified",
            "physical_unit_verified": False,
        }
        for w in o_unnamed
    ]

    post_scaled_unnamed_count = sum(1 for w in v_unnamed if w.get("post_scale") is not None)
    unscaled_unnamed_count = len(v_unnamed) - post_scaled_unnamed_count
    dpm_unnamed_verified_count = sum(1 for w in v_unnamed if w["index"] in word_dpm_role)
    aliased_unnamed_verified_count = sum(1 for w in v_unnamed if w["index"] in word_alias_role)

    report = {
        "schema": OUTPUT_SCHEMA,
        "schema_version": OUTPUT_SCHEMA_VERSION,
        "source_sweep_schema": sweep["schema"],
        "source_sweep_sha256": source_sweep_sha256,
        "platform": sweep.get("platform"),
        "bios": sweep.get("bios"),
        "firmware_version": sweep.get("firmware_version"),
        "synthetic_test_input": bool(sweep.get("synthetic_test_input", False)),
        "hardware_execution": False,
        "hardware_accessed": False,
        "same_boot_verified": False,
        "mp5_commit_verified": False,
        "physical_core_binding_verified": False,
        "physical_unit_verified": False,
        "runtime_write_enabled": False,
        "new_physical_units": {},
        "summary": {
            "total_common_words": len(words),
            "named_baseline_words": len(named_all),
            "unnamed_target_words": len(unnamed_all),
            "verified_unnamed_classified_words": len(v_unnamed),
            "opaque_unnamed_excluded_words": len(o_unnamed),
            "producer_cluster_count": len(producer_clusters),
            "exact_producer_signature_count": len(exact_signatures),
            "raw_connected_component_count": len(raw_components),
            "dpm_domain_count": len(dpm_domains),
            "dpm_bridge_producer_functions": dpm_bridge_fns,
            "dpm_paired_unnamed_verified_words": dpm_unnamed_verified_count,
            "post_scaled_unnamed_verified_words": post_scaled_unnamed_count,
            "unscaled_unnamed_verified_words": unscaled_unnamed_count,
            "algebraic_scale_class_count": len(scale_class_records),
            "unique_mmio_or_smn_registers": mmio_chains["unique_register_count"],
            "words_with_mmio_or_smn": mmio_chains["words_with_mmio_or_smn_count"],
            "words_without_direct_mmio": mmio_chains["words_without_direct_mmio_count"],
            "shared_source_alias_groups_total": len(alias_records),
            "shared_source_aliased_unnamed_verified_words": aliased_unnamed_verified_count,
            "svi3_chain_counts": svi3_chains["counts"],
            "export_mechanism_counts_verified_unnamed": dict(
                sorted(Counter(w["export_mechanism"] for w in v_unnamed).items())
            ),
        },
        "producer_function_clusters": producer_clusters,
        "exact_producer_signature_groups": exact_signatures,
        "raw_producer_connected_components": raw_components,
        "svi3_upstream_chains": svi3_chains,
        "mmio_and_smn_register_chains": mmio_chains,
        "post_normalization_multipliers": {
            "by_factor_and_kind": post_mult_records,
            "by_factor": post_factor_rollup,
            "post_scaled_unnamed_verified_count": post_scaled_unnamed_count,
            "unscaled_unnamed_verified_count": unscaled_unnamed_count,
            "physical_unit_verified": False,
        },
        "algebraic_scale_classes": scale_class_records,
        "dpm_domain_pairings": {
            "domains": dpm_domains,
            "multi_domain_bridge_functions": dpm_bridge_fns,
            "total_unnamed_verified_paired": dpm_unnamed_verified_count,
            "physical_clock_or_rail_identity_verified": False,
            "physical_unit_verified": False,
        },
        "shared_source_aliases": alias_records,
        "structural_pairings": structural_pairings,
        "classified_unnamed_words": classified_words,
        "opaque_unnamed_words": opaque_records,
        "limitations": [
            "Purely static classification over granite-pm241-sweep.json; no firmware execution, peripheral emulation, or live hardware access.",
            "Algebraic ratios, post-normalization multipliers (*100.0f, *1000.0f, *0x58635fa9), integer-to-float casts, and 1:1 source aliases do NOT establish physical units.",
            "Shared producer function VAs between unnamed words and calibrated baseline words establish code-path proximity only, not equivalent physical units.",
            "DPM domain pairings establish structural correspondence between policy tables, sample-share quads, and current averaged slots, not physical clock/rail names.",
            "All honesty invariants remain strictly False: same_boot_verified=False, mp5_commit_verified=False, physical_core_binding_verified=False, physical_unit_verified=False, runtime_write_enabled=False.",
        ],
    }

    # Compute deterministic classification digest (excluding itself)
    canonical = json.dumps(report, sort_keys=True, separators=(",", ":")).encode("utf-8")
    report["classification_sha256"] = hashlib.sha256(canonical).hexdigest()

    # Post-emit strict invariant & partition assertions
    _assert_output_invariants(report)
    return report


def _assert_output_invariants(report):
    assert report["schema"] == OUTPUT_SCHEMA
    assert report["hardware_execution"] is False
    assert report["hardware_accessed"] is False
    assert report["same_boot_verified"] is False
    assert report["mp5_commit_verified"] is False
    assert report["physical_core_binding_verified"] is False
    assert report["physical_unit_verified"] is False
    assert report["runtime_write_enabled"] is False
    assert report["new_physical_units"] == {}

    v_words = report["classified_unnamed_words"]
    v_indices = [w["index"] for w in v_words]
    assert v_indices == sorted(v_indices) and len(set(v_indices)) == len(v_indices)
    v_set = set(v_indices)

    # Every classified unnamed word must strictly remain unverified with no promoted unit
    for w in v_words:
        assert w["baseline_unit"] == "unverified"
        assert w["promoted_physical_unit"] is None
        assert w["physical_unit_verified"] is False
        assert w["algebraic_scale_class"].startswith("algebraic_")

    # Exact partition check: producer_function_clusters covers v_set exactly once
    cluster_indices = [i for c in report["producer_function_clusters"] for i in c["pm_indices"]]
    assert len(cluster_indices) == len(v_indices) and set(cluster_indices) == v_set

    # Exact partition check: exact_producer_signature_groups covers v_set exactly once
    sig_indices = [i for g in report["exact_producer_signature_groups"] for i in g["pm_indices"]]
    assert len(sig_indices) == len(v_indices) and set(sig_indices) == v_set

    # Exact partition check: raw_producer_connected_components covers v_set exactly once
    cc_indices = [i for g in report["raw_producer_connected_components"] for i in g["pm_indices"]]
    assert len(cc_indices) == len(v_indices) and set(cc_indices) == v_set

    # Exact partition check: algebraic_scale_classes covers v_set exactly once
    sc_indices = [i for g in report["algebraic_scale_classes"] for i in g["pm_indices"]]
    assert len(sc_indices) == len(v_indices) and set(sc_indices) == v_set

    # Post-scaled + unscaled == verified unnamed count
    ps_sum = report["post_normalization_multipliers"]["post_scaled_unnamed_verified_count"]
    us_sum = report["post_normalization_multipliers"]["unscaled_unnamed_verified_count"]
    assert ps_sum + us_sum == len(v_indices)

    # Opaque words strictly disjoint from classified verified unnamed words
    o_set = {w["index"] for w in report["opaque_unnamed_words"]}
    assert not (o_set & v_set)
    for w in report["opaque_unnamed_words"]:
        assert w["physical_unit_verified"] is False
        assert w["baseline_unit"] == "unverified"


def _make_synthetic_word(
    index,
    export_mechanism,
    source_smu_address,
    producers,
    baseline_status="unnamed_r9_target",
    baseline_group="granite-common-unlabelled",
    baseline_label=None,
    baseline_unit="unverified",
    post_scale=None,
    mmio=(),
    helpers=(),
    dispatch=(),
    via_callers=(),
    readers=(),
    shared_with=(),
    evidence_grade="verified_producer",
    opaque_reason=None,
    formatter_note=None,
    store_format="float32_avg",
    store_width_bytes=4,
    resolution="direct",
):
    pf_list = []
    for fn in producers:
        pf_list.append({
            "function_va": fn,
            "instruction_va": fn,
            "opcode": "ssi" if store_width_bytes == 4 else "s8i",
            "store_width_bytes": store_width_bytes,
            "store_format": "float32" if store_width_bytes == 4 else "u8",
            "resolution": resolution,
            "via_callers": list(via_callers),
            "dispatch_routes": list(dispatch),
            "mmio_addresses": list(mmio),
            "helper_calls": list(helpers),
        })
    xrefs = [{"function_va": r, "instruction_va": r, "opcode": "lsi", "role": "smu_reader"} for r in readers]
    rec = {
        "index": index,
        "byte_offset": _fmt_hex(index * 4, 3),
        "output_ram_address": _fmt_hex(0x00015B40 + index * 4),
        "baseline_status": baseline_status,
        "baseline_group": baseline_group,
        "baseline_label": baseline_label,
        "baseline_unit": baseline_unit,
        "physical_unit_verified": False,
        "b340_pointer": None if export_mechanism.startswith("direct_formatter_") else _fmt_hex(0x00015320 + index * 4),
        "export_mechanism": export_mechanism,
        "accumulator_address": None if export_mechanism in ("direct_ram_copy", "direct_formatter_smn_byte") else _fmt_hex(0x00015320 + index * 4),
        "b100_slot": index if export_mechanism == "b100_averaged" else None,
        "post_scale": post_scale,
        "store_format": store_format,
        "store_width_bytes": store_width_bytes,
        "source_smu_address": source_smu_address,
        "source_image_initial_u32": "0x00000000" if source_smu_address else None,
        "source_image_initial_f32": 0.0 if source_smu_address else None,
        "shared_source_with_indices": list(shared_with),
        "producer_functions": pf_list,
        "source_mmio_or_registers": list(mmio),
        "consumer_and_formatter_xrefs": xrefs,
        "evidence_grade": evidence_grade,
        "opaque_reason": opaque_reason,
    }
    if formatter_note is not None:
        rec["formatter_note"] = formatter_note
    return rec


def run_selftest():
    """Run deterministic self-tests + negative mutation guards without touching C:."""
    words = [
        # Policy-min +0xc pair scaled by 0x58635fa9 (~1e15f)
        _make_synthetic_word(
            16, "b100_averaged", "0x00009fb8", ["0x0001c928"],
            post_scale={"factor_hex": "0x58635fa9", "factor_f32": 999999986991104.0, "pc": "0x0002cf7f", "kind": "post_average_mul"},
            mmio=["0x03210064"], helpers=["0x0003f870 (smu_fp_reciprocal)"],
            store_format="float32_avg_scaled", resolution="callee_1hop", via_callers=["0x000268cc"],
        ),
        _make_synthetic_word(
            17, "b100_averaged", "0x00009fc4", ["0x0001c928", "0x0001c914"],
            post_scale={"factor_hex": "0x58635fa9", "factor_f32": 999999986991104.0, "pc": "0x0002cf7c", "kind": "post_average_mul"},
            mmio=["0x03210064"], helpers=["0x0003f870 (smu_fp_reciprocal)"],
            store_format="float32_avg_scaled", resolution="callee_1hop", via_callers=["0x000268cc"],
        ),
        # Unnamed word 20 exact 1:1 alias of calibrated SVI baseline word 51 (0x0000a62c)
        _make_synthetic_word(
            20, "b100_averaged", "0x0000a62c", ["0x00027d1c", "0x00027e2c"],
            shared_with=[51], readers=["0x00027ed4"],
        ),
        _make_synthetic_word(
            51, "b100_averaged", "0x0000a62c", ["0x00027d1c", "0x00027e2c"],
            baseline_status="calibrated_firmware_unit", baseline_group="granite-common-unit-anchored",
            baseline_label="SVI channel 0 power (averaged)", baseline_unit="W",
            shared_with=[20], readers=["0x00027ed4"],
        ),
        # SVI downstream consumer output (0x00027ed4 reads word 51)
        _make_synthetic_word(
            26, "b100_averaged", "0x0000a388", ["0x00027ed4"],
            mmio=["0xf8859800"],
        ),
        # Direct SVI3 register helper word (65)
        _make_synthetic_word(
            65, "direct_ram_copy", "0x0000a18c", ["0x00027468", "0x00027544"],
            mmio=["0xf885af1c"],
            helpers=["0x00032bf8 (smu_svi3_reg_read)", "0x00032cbc (smu_svi3_reg_write)"],
            dispatch=[{"routes": [1, 2], "table": "0x00006fa4", "selector": "0x25", "flags": "0x6", "hop": 1, "via_handler": "0x0002759c"}],
            store_format="float32_direct",
        ),
        # Status-byte u8 pct word (98)
        _make_synthetic_word(
            98, "acc_ext_u8_pct", "0x0000c6fc", ["0x00033fcc"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002cf5f", "kind": "post_average_mul"},
            mmio=["0xf881f804", "0xf881f8f0"], store_format="u8_to_f32_avg_pct", store_width_bytes=1,
        ),
        # Post-scale x1000 word (108)
        _make_synthetic_word(
            108, "b100_averaged", "0x0000a588", ["0x0002eab0"],
            post_scale={"factor_hex": "0x447a0000", "factor_f32": 1000.0, "pc": "0x0002cf82", "kind": "post_average_mul"},
            store_format="float32_avg_scaled",
        ),
        # Post-scale x100 b100 word (112)
        _make_synthetic_word(
            112, "b100_averaged", "0x0000c25c", ["0x0003b890"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002cf26", "kind": "post_average_mul"},
            helpers=["0x0003f870 (smu_fp_reciprocal)"], store_format="float32_avg_scaled",
        ),
        # Strided SMN array word (25) with 3-element stride-0x100000 window
        _make_synthetic_word(
            25, "b100_averaged", "0x0000a6fc", ["0x00028ad4"],
            mmio=["0x01050104", "0x01150104", "0x01250104"],
            helpers=["0x00002b70 (smu_smn_read)"], readers=["0x00027ed4"],
        ),
        # DPM domain 2 + domain 4 sharing global bridge function 0x00035900 (MUST stay separate!)
        _make_synthetic_word(118, "b100_averaged", "0x0000cf60", ["0x00036e3c", "0x00036f34"]),
        _make_synthetic_word(
            145, "direct_formatter_dpm_policy", "0x0000cf74", ["0x00036e3c"],
            store_format="float32_direct",
            formatter_note="DPM domain 2 table entry 3 (written in reverse slot order at 0x2d06f)",
        ),
        _make_synthetic_word(
            181, "direct_formatter_dpm_share", "0x0000cf5c", ["0x00035900", "0x00036e3c"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002d0e7", "kind": "sample_share_pct"},
            shared_with=[182], store_format="u32_count_to_f32_pct", store_width_bytes=1,
            formatter_note="DPM domain 2 state 3 sample share (written in reverse slot order at 0x2d06f)",
        ),
        _make_synthetic_word(
            182, "direct_formatter_dpm_share", "0x0000cf5c", ["0x00035900", "0x00036e3c"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002d0e7", "kind": "sample_share_pct"},
            shared_with=[181], store_format="u32_count_to_f32_pct", store_width_bytes=1,
            formatter_note="DPM domain 2 state 2 sample share (written in reverse slot order at 0x2d06f)",
        ),
        _make_synthetic_word(
            120, "b100_averaged", "0x0000cea4", ["0x00036bec", "0x00036d68"],
            mmio=["0xf8603c6c", "0xf8603c70", "0xf8603c74"],
        ),
        _make_synthetic_word(
            153, "direct_formatter_dpm_policy", "0x0000ceb8", ["0x00035900", "0x00036bec"],
            mmio=["0xf8603c6c", "0xf8603c70", "0xf8603c74"], store_format="float32_direct",
            formatter_note="DPM domain 4 table entry 3 (written in reverse slot order at 0x2d06f)",
        ),
        _make_synthetic_word(
            189, "direct_formatter_dpm_share", "0x0000ce9c", ["0x00036bec", "0x00036d68"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002d0fe", "kind": "sample_share_pct"},
            shared_with=[190], mmio=["0xf8603c6c", "0xf8603c70", "0xf8603c74"],
            store_format="u32_count_to_f32_pct", store_width_bytes=1,
            formatter_note="DPM domain 4 state 3 sample share (written in reverse slot order at 0x2d06f)",
        ),
        _make_synthetic_word(
            190, "direct_formatter_dpm_share", "0x0000ce9c", ["0x00036bec", "0x00036d68"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002d0fe", "kind": "sample_share_pct"},
            shared_with=[189], mmio=["0xf8603c6c", "0xf8603c70", "0xf8603c74"],
            store_format="u32_count_to_f32_pct", store_width_bytes=1,
            formatter_note="DPM domain 4 state 2 sample share (written in reverse slot order at 0x2d06f)",
        ),
        # Dual unnamed alias (216 & 267 -> 0x0000aad0)
        _make_synthetic_word(216, "b100_averaged", "0x0000aad0", ["0x0002868c"], shared_with=[267], mmio=["0xf87182fc", "0xf8718300"]),
        _make_synthetic_word(267, "b100_averaged", "0x0000aad0", ["0x0002868c"], shared_with=[216], mmio=["0xf87182fc", "0xf8718300"]),
        # Dual-target extended acc pair (245, 246)
        _make_synthetic_word(245, "acc_ext_target_mean", "0x0000aa74", ["0x0002868c"], mmio=["0xf87182fc", "0xf8718300"]),
        _make_synthetic_word(246, "acc_ext_target_mean", "0x0000aa80", ["0x0002868c"], mmio=["0xf87182fc", "0xf8718300"]),
        # Presence-gated SMN top-byte pair (251, 252)
        _make_synthetic_word(
            251, "direct_formatter_smn_byte", None, ["0x0002ce2c"],
            mmio=["0x13300200"], helpers=["0x00002b70 (smu_smn_read)"],
            store_format="smn_u8_to_f32", resolution="formatter_inline",
            formatter_note="Target 0 SMN 0x13300200 bits[31:24] -> ufloat.s; gated by presence bit 0",
        ),
        _make_synthetic_word(
            252, "direct_formatter_smn_byte", None, ["0x0002ce2c"],
            mmio=["0x13400200"], helpers=["0x00002b70 (smu_smn_read)"],
            store_format="smn_u8_to_f32", resolution="formatter_inline",
            formatter_note="Target 1 SMN 0x13400200 bits[31:24] -> ufloat.s; gated by presence bit 1",
        ),
        # u32sum_pct (280) + u8_mean (300)
        _make_synthetic_word(
            280, "acc_ext_u32sum_pct", "0x0000ac84", ["0x000289c4"],
            post_scale={"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": "0x0002cf9a", "kind": "u32_sum_pct"},
            mmio=["0xf872e7cc", "0xf872e7d0"], store_format="u8_sum_to_f32_pct", store_width_bytes=1,
        ),
        _make_synthetic_word(
            300, "acc_ext_u8_mean", "0x0000b8aa", ["0x0002df90"],
            store_format="u8_to_f32_avg", store_width_bytes=1,
        ),
        # Strictly opaque unnamed word (209) — MUST be excluded from classified_unnamed_words!
        _make_synthetic_word(
            209, "direct_ram_copy", "0x0000af54", [],
            evidence_grade="unreferenced_or_opaque", opaque_reason="image_initialized_no_static_store_resolved",
            store_format="float32_direct",
        ),
    ]
    sweep = {
        "schema": EXPECTED_SWEEP_SCHEMA,
        "schema_version": 1,
        "platform": "SYNTHETIC-GRANITE-TEST",
        "bios": "0000",
        "firmware_version": "0.0.0",
        "synthetic_test_input": True,
        "hardware_execution": False,
        "hardware_accessed": False,
        "same_boot_verified": False,
        "mp5_commit_verified": False,
        "physical_core_binding_verified": False,
        "physical_unit_verified": False,
        "runtime_write_enabled": False,
        "new_physical_units": {},
        "summary": {
            "shared_source_aliases": [
                {"source_smu_address": "0x0000a62c", "pm_indices": [20, 51]},
                {"source_smu_address": "0x0000aad0", "pm_indices": [216, 267]},
                {"source_smu_address": "0x0000ce9c", "pm_indices": [189, 190]},
                {"source_smu_address": "0x0000cf5c", "pm_indices": [181, 182]},
            ]
        },
        "words": words,
    }

    # Test file-based roundtrip in repository-local scratch directory (NEVER C:)
    scratch_root = Path(__file__).resolve().parents[2] / ".tmp-codex" / "tmp"
    scratch_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="r10-fw-unit-selftest-", dir=str(scratch_root)) as td:
        tdir = Path(td)
        sweep_path = tdir / "synthetic-sweep.json"
        raw_bytes = (json.dumps(sweep, indent=2) + "\n").encode("utf-8")
        sweep_path.write_bytes(raw_bytes)
        sweep_sha = hashlib.sha256(raw_bytes).hexdigest()

        rep1 = classify_sweep(json.loads(sweep_path.read_text(encoding="utf-8")), source_sweep_sha256=sweep_sha)
        rep2 = classify_sweep(json.loads(sweep_path.read_text(encoding="utf-8")), source_sweep_sha256=sweep_sha)
        assert rep1["classification_sha256"] == rep2["classification_sha256"]
        assert json.dumps(rep1, sort_keys=True) == json.dumps(rep2, sort_keys=True)

    by_idx = {w["index"]: w for w in rep1["classified_unnamed_words"]}
    assert rep1["summary"]["verified_unnamed_classified_words"] == 25
    assert rep1["summary"]["opaque_unnamed_excluded_words"] == 1
    assert 209 not in by_idx and [w["index"] for w in rep1["opaque_unnamed_words"]] == [209]

    # Verify DPM bridge separation (0x00035900 bridges dom2 and dom4, yet dom2 & dom4 stay separate!)
    assert rep1["dpm_domain_pairings"]["multi_domain_bridge_functions"] == ["0x00035900"]
    dom_map = {d["domain_id"]: d for d in rep1["dpm_domain_pairings"]["domains"]}
    assert dom_map["domain_2"]["unnamed_verified_indices"] == [118, 145, 181, 182]
    assert dom_map["domain_4"]["unnamed_verified_indices"] == [120, 153, 189, 190]
    assert by_idx[118]["dpm_pairing"]["role"] == "dpm_current_averaged"
    assert by_idx[120]["dpm_pairing"]["role"] == "dpm_current_averaged"

    # Verify SVI3 chain stratification
    assert "svi3_direct_reg_helper" in by_idx[65]["svi3_upstream_relations"]
    assert "svi3_exact_source_alias" in by_idx[20]["svi3_upstream_relations"]
    assert "svi3_downstream_consumer_output" in by_idx[26]["svi3_upstream_relations"]
    assert "feeds_svi3_downstream_consumer" in by_idx[25]["svi3_upstream_relations"]

    # Verify algebraic scale/conversion classes NEVER promote to physical units
    assert by_idx[16]["algebraic_scale_class"] == "algebraic_f32_avg_post_scale_1e15"
    assert by_idx[20]["algebraic_scale_class"] == "algebraic_exact_alias_of_calibrated_source"
    assert by_idx[20]["baseline_unit"] == "unverified" and by_idx[20]["physical_unit_verified"] is False
    assert by_idx[98]["algebraic_scale_class"] == "algebraic_u8_sample_mean_x100"
    assert by_idx[108]["algebraic_scale_class"] == "algebraic_f32_avg_post_scale_x1000"
    assert by_idx[112]["algebraic_scale_class"] == "algebraic_f32_avg_post_scale_x100"
    assert by_idx[181]["algebraic_scale_class"] == "algebraic_dpm_sample_share_x100"
    assert by_idx[251]["algebraic_scale_class"] == "algebraic_smn_or_remote_top_byte_u8_to_f32_gated"
    assert by_idx[280]["algebraic_scale_class"] == "algebraic_u8_u32sum_share_x100"
    assert by_idx[300]["algebraic_scale_class"] == "algebraic_u8_to_f32_sample_mean_x1"

    # Verify register window stride detection (0x01050104..0x01250104 stride 0x100000)
    win_starts = {(w["start"], w["end"], w["stride"], w["count"]) for w in rep1["mmio_and_smn_register_chains"]["all_register_windows"]}
    assert ("0x01050104", "0x01250104", "0x100000", 3) in win_starts
    assert ("0xf8603c6c", "0xf8603c74", "0x4", 3) in win_starts

    # Verify structural pairings (+0xc policy-min pair, dual-target pair, presence-gated SMN pair)
    assert len(rep1["structural_pairings"]["policy_min_subrecord_pairs"]) == 1
    assert len(rep1["structural_pairings"]["dual_target_extended_acc_pairs"]) == 1
    assert len(rep1["structural_pairings"]["dual_target_presence_gated_smn_pairs"]) == 1

    # Negative mutation guard 1: setting physical_unit_verified=True on input MUST fail
    bad_flag = json.loads(json.dumps(sweep))
    bad_flag["physical_unit_verified"] = True
    try:
        classify_sweep(bad_flag)
    except ValueError as err:
        assert "physical_unit_verified" in str(err)
    else:
        raise AssertionError("Mutation guard failed: physical_unit_verified=True was accepted")

    # Negative mutation guard 2: fabricating a physical unit on an unnamed word MUST fail
    bad_unit = json.loads(json.dumps(sweep))
    bad_unit["words"][2]["baseline_unit"] = "W"
    try:
        classify_sweep(bad_unit)
    except ValueError as err:
        assert "baseline_unit='unverified'" in str(err)
    else:
        raise AssertionError("Mutation guard failed: unnamed word physical unit was accepted")

    # Negative mutation guard 3: tampered same_boot_verified=True MUST fail
    bad_boot = json.loads(json.dumps(sweep))
    bad_boot["same_boot_verified"] = True
    try:
        classify_sweep(bad_boot)
    except ValueError as err:
        assert "same_boot_verified" in str(err)
    else:
        raise AssertionError("Mutation guard failed: same_boot_verified=True was accepted")

    # Negative mutation guard 4: diverged summary.shared_source_aliases MUST fail
    bad_alias = json.loads(json.dumps(sweep))
    bad_alias["summary"]["shared_source_aliases"] = []
    try:
        classify_sweep(bad_alias)
    except ValueError as err:
        assert "shared_source_aliases" in str(err)
    else:
        raise AssertionError("Mutation guard failed: diverged shared_source_aliases was accepted")

    print(
        "PASS: firmware-granite-unit-chains.py selftest verified "
        "(25 synthetic verified unnamed + 1 opaque, DPM bridge split, SVI3 chains, "
        "strided MMIO windows, all algebraic scale classes, determinism, and 4 mutation guards)"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selftest", action="store_true", help="Run built-in synthetic unit and mutation self-tests")
    parser.add_argument("--sweep-json", type=Path, help="Path to granite-pm241-sweep.json")
    parser.add_argument("--output", type=Path, help="Optional destination path for full JSON classification report")
    parser.add_argument("--print-full", action="store_true", help="Print full JSON report to stdout instead of compact summary")
    args = parser.parse_args()

    if args.selftest:
        run_selftest()
        if args.sweep_json is None:
            return

    if args.sweep_json is None:
        parser.error("Provide --sweep-json <path> and/or --selftest")

    raw_bytes = args.sweep_json.read_bytes()
    sweep_sha = hashlib.sha256(raw_bytes).hexdigest()
    sweep = json.loads(raw_bytes.decode("utf-8"))
    report = classify_sweep(sweep, source_sweep_sha256=sweep_sha)

    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        with args.output.open("w", encoding="utf-8", newline="\n") as fh:
            fh.write(json.dumps(report, indent=2) + "\n")

    if args.print_full:
        sys.stdout.write(json.dumps(report, indent=2) + "\n")
    else:
        compact = {
            "schema": report["schema"],
            "platform": report["platform"],
            "bios": report["bios"],
            "firmware_version": report["firmware_version"],
            "source_sweep_sha256": report["source_sweep_sha256"],
            "classification_sha256": report["classification_sha256"],
            "same_boot_verified": report["same_boot_verified"],
            "mp5_commit_verified": report["mp5_commit_verified"],
            "runtime_write_enabled": report["runtime_write_enabled"],
            "physical_unit_verified": report["physical_unit_verified"],
            "new_physical_units": report["new_physical_units"],
            "summary": report["summary"],
        }
        sys.stdout.write(json.dumps(compact, indent=2) + "\n")


if __name__ == "__main__":
    main()
