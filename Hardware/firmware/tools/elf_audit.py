#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 PiTrac contributors
"""Canonical ELF disassembly, RAM-headroom, and cyclic-CFG loop audit tool.

Closes V163-N1: enumerates loops in linked ARM functions (`emit_run`,
`strobe_live_measure_window`, `adc_ring_nb_copy`) using Tarjan strongly
connected components (SCCs) over the intra-function control-flow graph rather
than backward branch address ranges.  A backward branch `u -> v` whose target
`v` cannot reach `u` is reported as a non-cyclic backward branch, never as a
loop, and split-body loops report their exact cyclic instruction set and
contiguous PC spans (excluding skipped epilogue/return instructions).

Usage:
  python -B Hardware/firmware/tools/elf_audit.py <path/to/pitrac.elf>
  python -B Hardware/firmware/tools/elf_audit.py --self-test
"""

from __future__ import annotations

import argparse
import collections
import os
import re
import shutil
import subprocess
import sys
from typing import Dict, List, Optional, Sequence, Set, Tuple

SDK_BIN = os.path.join(
    os.environ.get("USERPROFILE", ""),
    ".pico-sdk",
    "toolchain",
    "15_2_Rel1",
    "bin",
)


def _find_tool(name: str) -> str:
    exe = name + (".exe" if os.name == "nt" else "")
    cand = os.path.join(SDK_BIN, exe)
    if os.path.isfile(cand):
        return cand
    found = shutil.which(name) or shutil.which(exe)
    if found:
        return found
    raise FileNotFoundError(f"Required ARM binutils tool not found: {name}")


def _run(cmd: Sequence[str]) -> str:
    p = subprocess.run(cmd, capture_output=True, text=True, check=True)
    return p.stdout


COND_SUFFIXES = (
    "eq", "ne", "cs", "hs", "cc", "lo", "mi", "pl",
    "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al",
)
COND_BRANCH_MNEMS = {"b" + c for c in COND_SUFFIXES if c != "al"}
DATA_MNEMS = {
    ".word", ".short", ".byte", ".hword", ".ascii", ".asciz",
    ".string", ".quad", ".2byte", ".4byte", ".8byte",
}
NORETURN_CALLEES = {
    "panic", "hard_assertion_failure", "__assert_func",
    "__panic_veneer", "__hard_assertion_failure_veneer",
    "rom_reset_usb_boot_extra", "rom_reboot", "rom_reboot.constprop.0.isra.0",
    "exit", "_exit", "abort",
}

INSN_RE = re.compile(
    r"^\s*([0-9a-fA-F]+):\s+((?:[0-9a-fA-F]{4}\s+)+|[0-9a-fA-F]{8}\s+)\s*(\S+)(?:\s+(.*))?$"
)
FUNC_HDR_RE = re.compile(r"^([0-9a-fA-F]+)\s+<([^>]+)>:\s*$")
TARGET_ADDR_RE = re.compile(r"\b([0-9a-fA-F]{4,8})\b")
CALL_TARGET_RE = re.compile(r"<([^>+]+)(?:\+0x[0-9a-fA-F]+)?>")
IT_MNEM_RE = re.compile(r"^it[te]{0,3}$")


def parse_disassembly_entries(
    disasm_text: str,
) -> List[Tuple[int, str, List[Tuple[int, str, str, str]]]]:
    """Parse `arm-none-eabi-objdump -d` output preserving duplicate static symbol names.

    Returns [(entry_addr, name, [(addr, mnem, ops, raw), ...]), ...].
    """
    entries: List[Tuple[int, str, List[Tuple[int, str, str, str]]]] = []
    cur_list: Optional[List[Tuple[int, str, str, str]]] = None
    for line in disasm_text.splitlines():
        mh = FUNC_HDR_RE.match(line)
        if mh:
            entry_addr = int(mh.group(1), 16)
            name = mh.group(2)
            cur_list = []
            entries.append((entry_addr, name, cur_list))
            continue
        if cur_list is None:
            continue
        mi = INSN_RE.match(line)
        if mi:
            addr = int(mi.group(1), 16)
            mnem = mi.group(3).lower()
            ops = (mi.group(4) or "").strip()
            cur_list.append((addr, mnem, ops, line.strip()))
    return entries


def clip_insns_to_symbol_size(
    insns: Sequence[Tuple[int, str, str, str]],
    entry_addr: int,
    sym_size: int,
) -> List[Tuple[int, str, str, str]]:
    """Clip disassembled instructions to ELF symbol bounds [entry_addr, entry_addr + sym_size).

    Closes V164-N2: excludes trailing inter-symbol alignment padding (e.g. `nop`s
    at or past `entry_addr + st_size`) that `objdump -d` attaches to the preceding
    symbol header.  Entries with `sym_size <= 0` (such as linker veneers) are
    returned unchanged.
    """
    if sym_size <= 0:
        return list(insns)
    end_addr = entry_addr + sym_size
    return [insn for insn in insns if entry_addr <= insn[0] < end_addr]


def parse_disassembly_by_symbol(disasm_text: str) -> Dict[str, List[Tuple[int, str, str, str]]]:
    """Compatibility helper mapping unique symbol name -> instruction list."""
    funcs: Dict[str, List[Tuple[int, str, str, str]]] = {}
    for _addr, name, insns in parse_disassembly_entries(disasm_text):
        funcs[name] = insns
    return funcs


def _base_mnem(mnem: str) -> str:
    return mnem.split(".")[0]


def _is_unconditional_return(mnem: str, ops: str, in_it: bool) -> bool:
    if in_it:
        return False
    base = _base_mnem(mnem)
    low_ops = ops.split("@")[0].split(";")[0].strip().lower()
    if base == "bx" and low_ops == "lr":
        return True
    if base in ("pop", "ldmia", "ldmfd", "ldm") and re.search(r"\bpc\b", low_ops):
        return True
    if base == "mov" and re.match(r"^pc\s*,\s*lr$", low_ops):
        return True
    if base == "ldr" and re.match(r"^pc\s*,", low_ops):
        return True
    return False


def _extract_branch_target(ops: str) -> Optional[int]:
    code_part = ops.split("@")[0].split(";")[0].strip()
    m = TARGET_ADDR_RE.search(code_part)
    if m:
        return int(m.group(1), 16)
    return None


def build_intra_cfg(
    insns: Sequence[Tuple[int, str, str, str]],
) -> Tuple[List[int], Dict[int, Set[int]], Dict[int, Tuple[str, str, str]], List[Tuple[int, int]]]:
    """Build exact intra-function instruction CFG.

    Returns (ordered_code_addrs, succ_map, info_map, all_intra_branches).
    """
    code_insns = [
        (addr, mnem, ops, raw)
        for (addr, mnem, ops, raw) in insns
        if mnem not in DATA_MNEMS and not mnem.startswith(".")
    ]
    addrs = [x[0] for x in code_insns]
    addr_set = set(addrs)
    info = {addr: (mnem, ops, raw) for (addr, mnem, ops, raw) in code_insns}
    succ: Dict[int, Set[int]] = {addr: set() for addr in addrs}
    branches: List[Tuple[int, int]] = []

    # Never create a fallthrough edge across a literal pool.
    following = {a[0]: b[0] for a, b in zip(insns, insns[1:])}
    it_rem = 0
    for addr, mnem, ops, _raw in code_insns:
        base = _base_mnem(mnem)
        in_it = it_rem > 0
        if it_rem > 0:
            it_rem -= 1
        elif IT_MNEM_RE.match(base):
            it_rem = len(base) - 1  # it=1, itt=2, ittt=3, itttt=4

        nxt = following.get(addr)
        fallthrough = True

        if base in ("b", "bal"):
            tgt = _extract_branch_target(ops)
            if tgt is not None and tgt in addr_set:
                succ[addr].add(tgt)
                branches.append((addr, tgt))
            if not in_it:
                fallthrough = False
        elif base in COND_BRANCH_MNEMS or base in ("cbz", "cbnz"):
            tgt = _extract_branch_target(ops)
            if tgt is not None and tgt in addr_set:
                succ[addr].add(tgt)
                branches.append((addr, tgt))
        elif base in ("bl", "blx"):
            m_call = CALL_TARGET_RE.search(ops)
            if m_call and m_call.group(1) in NORETURN_CALLEES and not in_it:
                fallthrough = False
        elif base in ("tbb", "tbh"):
            fallthrough = False
        elif _is_unconditional_return(mnem, ops, in_it):
            fallthrough = False

        if fallthrough and nxt is not None and nxt in addr_set:
            succ[addr].add(nxt)

    return addrs, succ, info, branches


def tarjan_sccs(nodes: Sequence[int], succ: Dict[int, Set[int]]) -> List[List[int]]:
    """Deterministic iterative Tarjan SCC decomposition."""
    index = 0
    indices: Dict[int, int] = {}
    lowlink: Dict[int, int] = {}
    on_stack: Set[int] = set()
    stack: List[int] = []
    sccs: List[List[int]] = []

    for start in nodes:
        if start in indices:
            continue
        call_stack: List[Tuple[int, List[int], int]] = [(start, sorted(succ.get(start, ())), 0)]
        indices[start] = lowlink[start] = index
        index += 1
        stack.append(start)
        on_stack.add(start)

        while call_stack:
            v, nbrs, pos = call_stack[-1]
            if pos < len(nbrs):
                call_stack[-1] = (v, nbrs, pos + 1)
                w = nbrs[pos]
                if w not in indices:
                    indices[w] = lowlink[w] = index
                    index += 1
                    stack.append(w)
                    on_stack.add(w)
                    call_stack.append((w, sorted(succ.get(w, ())), 0))
                elif w in on_stack:
                    if indices[w] < lowlink[v]:
                        lowlink[v] = indices[w]
            else:
                call_stack.pop()
                if call_stack:
                    parent = call_stack[-1][0]
                    if lowlink[v] < lowlink[parent]:
                        lowlink[parent] = lowlink[v]
                if lowlink[v] == indices[v]:
                    comp: List[int] = []
                    while True:
                        w = stack.pop()
                        on_stack.remove(w)
                        comp.append(w)
                        if w == v:
                            break
                    comp.sort()
                    sccs.append(comp)
    sccs.sort(key=lambda c: c[0])
    return sccs


def _contiguous_spans(comp: Sequence[int], all_addrs: Sequence[int]) -> List[Tuple[int, int, int]]:
    """Group sorted instruction addresses in `comp` into contiguous runs in `all_addrs`."""
    idx_map = {a: i for i, a in enumerate(all_addrs)}
    spans: List[Tuple[int, int, int]] = []
    s_start = comp[0]
    s_prev = comp[0]
    s_cnt = 1
    for a in comp[1:]:
        if idx_map[a] == idx_map[s_prev] + 1:
            s_prev = a
            s_cnt += 1
        else:
            spans.append((s_start, s_prev, s_cnt))
            s_start = a
            s_prev = a
            s_cnt = 1
    spans.append((s_start, s_prev, s_cnt))
    return spans


def _has_nested_cycle(comp: Sequence[int], succ: Dict[int, Set[int]], entry_nodes: Set[int]) -> bool:
    """Check whether removing incoming edges to SCC entry headers still leaves a cycle."""
    comp_set = set(comp)
    headers = entry_nodes if entry_nodes else {comp[0]}
    sub_succ: Dict[int, Set[int]] = {}
    for u in comp:
        sub_succ[u] = {v for v in succ[u] if v in comp_set and v not in headers}
    sub_sccs = tarjan_sccs(comp, sub_succ)
    for sc in sub_sccs:
        if len(sc) > 1 or (len(sc) == 1 and sc[0] in sub_succ[sc[0]]):
            return True
    return False


def analyze_function_loops(insns: Sequence[Tuple[int, str, str, str]]) -> Dict[str, object]:
    """Identify all cyclic control-flow components and non-cyclic backward branches."""
    addrs, succ, info, branches = build_intra_cfg(insns)
    # Dead padding/code cannot execute or supply a second entry to a loop.
    todo = addrs[:1]
    seen: Set[int] = set()
    while todo:
        u = todo.pop()
        if u not in seen:
            if _base_mnem(info[u][0]) in ("tbb", "tbh"):
                raise ValueError(f"unresolved table branch in loop audit at 0x{u:x}")
            seen.add(u)
            todo.extend(succ[u] - seen)
    reachable = [a for a in addrs if a in seen]
    sccs = tarjan_sccs(reachable, succ)

    cyclic_regions: List[Dict[str, object]] = []
    cyclic_node_to_region: Dict[int, int] = {}

    for comp in sccs:
        is_cyclic = len(comp) > 1 or (len(comp) == 1 and comp[0] in succ[comp[0]])
        if not is_cyclic:
            continue
        reg_idx = len(cyclic_regions)
        comp_set = set(comp)
        for u in comp:
            cyclic_node_to_region[u] = reg_idx

        # Entry nodes: nodes in comp with an incoming edge from outside comp (or func entry)
        entries: Set[int] = set()
        if addrs and addrs[0] in comp_set:
            entries.add(addrs[0])
        for u in reachable:
            if u in comp_set:
                continue
            for v in succ[u]:
                if v in comp_set:
                    entries.add(v)

        internal_backedges = [
            (u, v) for (u, v) in branches if u in comp_set and v in comp_set and v <= u
        ]
        spans = _contiguous_spans(comp, [i[0] for i in insns])
        nested = _has_nested_cycle(comp, succ, entries)
        cyclic_regions.append({
            "nodes": comp,
            "insn_count": len(comp),
            "spans": spans,
            "entries": sorted(entries),
            "backedges": internal_backedges,
            "nested": nested,
            "split": len(spans) > 1,
        })

    non_cyclic_backbranches = [
        (u, v)
        for (u, v) in branches
        if u in seen and v <= u
        and (
            u not in cyclic_node_to_region
            or v not in cyclic_node_to_region
            or cyclic_node_to_region[u] != cyclic_node_to_region[v]
        )
    ]

    return {
        "total_insns": len(addrs),
        "cyclic_regions": cyclic_regions,
        "non_cyclic_backbranches": non_cyclic_backbranches,
    }


def format_spans(spans: Sequence[Tuple[int, int, int]]) -> str:
    return " + ".join(f"0x{a:08x}..0x{b:08x}" for (a, b, _c) in spans)


def check_tight_ready_spins(insns: Sequence[Tuple[int, str, str, str]]) -> int:
    """Count tight <= 6-insn cyclic loops that poll hardware status with no timer/counter/ptr exit."""
    res = analyze_function_loops(insns)
    _, _, info, _ = build_intra_cfg(insns)
    tight = 0
    for reg in res["cyclic_regions"]:
        if reg["insn_count"] <= 6:
            mnems = [_base_mnem(info[u][0]) for u in reg["nodes"]]
            ops_list = [info[u][1] for u in reg["nodes"]]
            # Bounded loop has an explicit counter/call OR post-/pre-indexed buffer walk
            has_counter = any(m in ("adds", "add", "subs", "sub", "bl", "blx") for m in mnems)
            has_ptr_step = any("], #" in o or "]!" in o for o in ops_list)
            has_load = any(m.startswith("ldr") for m in mnems)
            has_bit_test = any(m in ("tst", "lsls", "lsrs", "ands", "ubfx") for m in mnems)
            if has_load and has_bit_test and not has_counter and not has_ptr_step:
                tight += 1
    return tight


def check_transitive_reachability(
    entries: Sequence[Tuple[int, str, List[Tuple[int, str, str, str]]]],
    start_sym: str,
    target_syms: Sequence[str],
) -> Dict[str, bool]:
    """Address-keyed direct call/branch reachability from `start_sym` (V145-F1 safe)."""
    addr_to_entry: Dict[int, Tuple[int, str]] = {}
    insn_to_entry: Dict[int, int] = {}
    name_to_addrs: Dict[str, List[int]] = collections.defaultdict(list)
    for entry_addr, name, insns in entries:
        addr_to_entry[entry_addr] = (entry_addr, name)
        name_to_addrs[name].append(entry_addr)
        for a, m, _o, _r in insns:
            if not m.startswith("."):
                insn_to_entry[a] = entry_addr

    adj: Dict[int, Set[int]] = collections.defaultdict(set)
    for entry_addr, _name, insns in entries:
        # A Thumb linker veneer is a direct tail edge even though its target
        # is a PC-relative literal. Resolve the encoding, not the symbol name.
        if len(insns) == 2:
            (pc, m, ops, _), (pool, dm, word, _) = insns
            literal = re.fullmatch(r"pc,\s*\[pc(?:,\s*#(\d+))?\]", ops.partition("@")[0].strip())
            if (_base_mnem(m) == "ldr" and literal and dm == ".word"
                    and pool == ((pc + 4) & ~3) + int(literal[1] or 0)):
                dest = int(word.split()[0], 16)
                if dest & 1 and (dest & ~1) in insn_to_entry:
                    adj[entry_addr].add(insn_to_entry[dest & ~1])
        for _a, mnem, ops, _raw in insns:
            base = _base_mnem(mnem)
            if base in ("bl", "blx", "b", "bal", "cbz", "cbnz") or base in COND_BRANCH_MNEMS:
                tgt = _extract_branch_target(ops)
                if tgt is None:
                    continue
                tgt_entry = insn_to_entry.get(tgt)
                if tgt_entry is None and tgt in addr_to_entry:
                    tgt_entry = tgt
                if tgt_entry is not None and tgt_entry != entry_addr:
                    adj[entry_addr].add(tgt_entry)

    seen: Set[int] = set()
    q = collections.deque(name_to_addrs.get(start_sym, ()))
    while q:
        u = q.popleft()
        if u in seen:
            continue
        seen.add(u)
        for v in adj.get(u, ()):
            if v not in seen:
                q.append(v)

    reached_names = {addr_to_entry[a][1] for a in seen if a in addr_to_entry}
    return {t: (t in reached_names) for t in target_syms}


def parse_map_ram(map_path: str) -> Optional[Dict[str, int]]:
    if not os.path.isfile(map_path):
        return None
    with open(map_path, encoding="utf-8", errors="replace") as mapping:
        txt = mapping.read()
    end_m = re.search(r"0x([0-9a-fA-F]+)\s+__end__\s*=", txt)
    lim_m = re.search(r"0x([0-9a-fA-F]+)\s+__HeapLimit\s*=", txt)
    heap_m = re.search(r"^\.heap\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)", txt, re.M)
    if not end_m or not lim_m or not heap_m:
        return None
    end_addr = int(end_m.group(1), 16)
    lim_addr = int(lim_m.group(1), 16)
    heap_addr, heap_sz = (int(field, 16) for field in heap_m.groups())
    return {
        "end": end_addr,
        "heap_size": heap_sz,
        "heap_addr": heap_addr,
        "heap_limit": lim_addr,
        "free_above_end": lim_addr - end_addr,
        "free_above_heap": lim_addr - (heap_addr + heap_sz),
    }


PIO0_BASE = 0x50200000
PIO0_CTRL_CLR = 0x50203000  # RP2350 atomic bit-clear alias for PIO0->ctrl


def _parse_imm(tok: str) -> Optional[int]:
    m = re.match(r"^#(-?(?:0x[0-9a-fA-F]+|\d+))$", tok.strip())
    return int(m.group(1), 0) if m else None


def check_strobe_safe_off_pio_ctrl(
    insns: Sequence[Tuple[int, str, str, str]],
) -> Tuple[Optional[int], Optional[int], bool]:
    """W1-16: Verify strobe_safe_off() actually clears SM0_ENABLE in PIO0->ctrl
    (0x50200000) or writes bit 0 to its atomic CLR alias (0x50203000) strictly
    BEFORE calling gpio_set_function() -- NOT merely any arbitrary `str`."""
    pool: Dict[int, int] = {}
    for a, m, o, _r in insns:
        if m.lower() == ".word":
            wm = re.match(r"^(?:0x)?([0-9a-fA-F]+)", o.strip())
            if wm:
                pool[a] = int(wm.group(1), 16)

    reg_const: Dict[str, int] = {}
    reg_pio_ctrl: Set[str] = set()
    reg_ctrl_sm0_cleared: Set[str] = set()
    ctrl_idx: Optional[int] = None
    gpio_idx: Optional[int] = None

    def kill(r: str) -> None:
        reg_const.pop(r, None)
        reg_pio_ctrl.discard(r)
        reg_ctrl_sm0_cleared.discard(r)

    for idx, (_a, m, o, _r) in enumerate(insns):
        bm = _base_mnem(m)
        if bm in DATA_MNEMS:
            continue
        if bm == "bl":
            if gpio_idx is None and "gpio_set_function" in o:
                gpio_idx = idx
                break
            for cr in ("r0", "r1", "r2", "r3", "r12", "ip"):
                kill(cr)
            continue

        # Strip objdump trailing `@ ...` comment while preserving pool address hint
        comment = ""
        code_o = o
        if "@" in o:
            code_o, comment = o.split("@", 1)
        elif ";" in o:
            code_o, comment = o.split(";", 1)
        code_o = code_o.strip()

        if bm == "ldr":
            lm = re.match(r"^(r\d+|sl|fp|ip),\s*\[([^\]]+)\]", code_o)
            if lm:
                dst, mem = lm.group(1), lm.group(2).strip()
                kill(dst)
                if mem.startswith("pc"):
                    pm = re.search(r"([0-9a-fA-F]{4,8})", comment)
                    if pm:
                        pa = int(pm.group(1), 16)
                        if pa in pool:
                            reg_const[dst] = pool[pa]
                else:
                    mm = re.match(r"^(r\d+|sl|fp|ip)(?:\s*,\s*#0)?$", mem)
                    if mm and reg_const.get(mm.group(1)) == PIO0_BASE:
                        reg_pio_ctrl.add(dst)
        elif bm in ("mov", "movs"):
            parts = [p.strip() for p in code_o.split(",")]
            if len(parts) == 2:
                dst, src = parts
                src_const = reg_const.get(src)
                src_ctrl = src in reg_pio_ctrl
                src_clr = src in reg_ctrl_sm0_cleared
                kill(dst)
                imm = _parse_imm(src)
                if imm is not None:
                    reg_const[dst] = imm & 0xFFFFFFFF
                else:
                    if src_const is not None:
                        reg_const[dst] = src_const
                    if src_ctrl:
                        reg_pio_ctrl.add(dst)
                    if src_clr:
                        reg_ctrl_sm0_cleared.add(dst)
        elif bm == "movw":
            parts = [p.strip() for p in code_o.split(",")]
            if len(parts) == 2:
                dst, imm = parts[0], _parse_imm(parts[1])
                kill(dst)
                if imm is not None:
                    reg_const[dst] = imm & 0xFFFF
        elif bm == "movt":
            parts = [p.strip() for p in code_o.split(",")]
            if len(parts) == 2:
                dst, imm = parts[0], _parse_imm(parts[1])
                lo = reg_const.get(dst, 0) & 0xFFFF
                kill(dst)
                if imm is not None:
                    reg_const[dst] = ((imm & 0xFFFF) << 16) | lo
        elif bm in ("bic", "bics"):
            parts = [p.strip() for p in code_o.split(",")]
            if len(parts) in (2, 3):
                dst = parts[0]
                src = parts[0] if len(parts) == 2 else parts[1]
                mask_tok = parts[-1]
                imm = _parse_imm(mask_tok)
                if imm is None:
                    imm = reg_const.get(mask_tok)
                from_ctrl = src in reg_pio_ctrl or src in reg_ctrl_sm0_cleared
                kill(dst)
                if from_ctrl and imm is not None and (imm & 1) != 0:
                    reg_ctrl_sm0_cleared.add(dst)
        elif bm in ("and", "ands"):
            parts = [p.strip() for p in code_o.split(",")]
            if len(parts) in (2, 3):
                dst = parts[0]
                src = parts[0] if len(parts) == 2 else parts[1]
                mask_tok = parts[-1]
                imm = _parse_imm(mask_tok)
                if imm is None:
                    imm = reg_const.get(mask_tok)
                from_ctrl = src in reg_pio_ctrl or src in reg_ctrl_sm0_cleared
                kill(dst)
                if from_ctrl and imm is not None and (imm & 1) == 0:
                    reg_ctrl_sm0_cleared.add(dst)
        elif bm == "str":
            sm = re.match(r"^(r\d+|sl|fp|ip),\s*\[([^\]]+)\]", code_o)
            if sm and ctrl_idx is None:
                val_reg, mem = sm.group(1), sm.group(2).strip()
                mm = re.match(r"^(r\d+|sl|fp|ip)(?:\s*,\s*#0)?$", mem)
                if mm:
                    base_val = reg_const.get(mm.group(1))
                    if base_val == PIO0_BASE and (
                        val_reg in reg_ctrl_sm0_cleared or reg_const.get(val_reg) == 0
                    ):
                        ctrl_idx = idx
                    elif base_val == PIO0_CTRL_CLR and (reg_const.get(val_reg, 0) & 1) == 1:
                        ctrl_idx = idx
        else:
            # Conservatively invalidate destination register on other ALU/load ops
            dm = re.match(r"^(r\d+|sl|fp|ip)\s*,", code_o)
            if dm and not bm.startswith(("cmp", "tst", "cmn", "teq", "st")):
                kill(dm.group(1))

    ok = ctrl_idx is not None and gpio_idx is not None and ctrl_idx < gpio_idx
    return ctrl_idx, gpio_idx, ok


def map_matches_elf(ram, sections, syms) -> bool:
    heap = re.search(r"^\s*\d+\s+\.heap\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s", sections, re.M)
    return (heap is not None
            and tuple(int(x, 16) for x in heap.groups()) == (ram["heap_size"], ram["heap_addr"])
            and "__end__" in syms and syms["__end__"][0] == ram["end"]
            and "__HeapLimit" in syms and syms["__HeapLimit"][0] == ram["heap_limit"])


def self_test() -> int:
    """Synthetic CFG unit tests verifying V163-N1 SCC loop-detection semantics."""
    # 1. Simple single-body loop (4 insns)
    simple = [
        (0x1000, "movs", "r0, #0", ""),
        (0x1002, "ldrh.w", "r1, [r2], #2", ""),
        (0x1006, "adds", "r0, r1", ""),
        (0x1008, "cmp", "r2, r3", ""),
        (0x100a, "bne.n", "1002 <f+0x2>", ""),
        (0x100c, "bx", "lr", ""),
    ]
    r1 = analyze_function_loops(simple)
    assert len(r1["cyclic_regions"]) == 1, f"expected 1 loop, got {r1}"
    assert r1["cyclic_regions"][0]["insn_count"] == 4
    assert not r1["cyclic_regions"][0]["split"]
    assert not r1["cyclic_regions"][0]["nested"]
    assert r1["non_cyclic_backbranches"] == []

    # 2. Split-body loop jumping over an epilogue/return (like emit_run shape loop)
    split = [
        (0x2000, "ldrh.w", "r2, [r3, #2]!", ""),
        (0x2004, "cmp", "r0, r1", ""),
        (0x2006, "bcs.n", "2010 <f+0x10>", ""),
        (0x2008, "movs", "r3, #2", ""),
        (0x200a, "ldmia.w", "sp!, {r4, pc}", ""),
        (0x2010, "adds", "r1, #1", ""),
        (0x2012, "cmp", "r7, r1", ""),
        (0x2014, "bcs.n", "2000 <f>", ""),
        (0x2016, "bx", "lr", ""),
    ]
    r2 = analyze_function_loops(split)
    assert len(r2["cyclic_regions"]) == 1, f"expected 1 split loop, got {r2}"
    reg = r2["cyclic_regions"][0]
    assert reg["insn_count"] == 6, f"expected 6 cyclic insns (excluding 2008/200a), got {reg}"
    assert reg["split"] is True
    assert len(reg["spans"]) == 2
    assert reg["spans"][0][:2] == (0x2000, 0x2006)
    assert reg["spans"][1][:2] == (0x2010, 0x2014)
    assert reg["nested"] is False
    assert r2["non_cyclic_backbranches"] == []

    # 3. Non-cyclic backward branch (V163-N1: 10017b18 -> 10017a94 pattern)
    non_cyclic = [
        (0x3000, "cmp", "r0, #0", ""),
        (0x3002, "beq.n", "3010 <f+0x10>", ""),
        (0x3004, "movs", "r0, #1", ""),
        (0x3006, "bx", "lr", ""),
        (0x3010, "movs", "r0, #2", ""),
        (0x3012, "b.n", "3004 <f+0x4>", ""),
    ]
    r3 = analyze_function_loops(non_cyclic)
    assert len(r3["cyclic_regions"]) == 0, f"expected 0 cyclic regions, got {r3}"
    assert r3["non_cyclic_backbranches"] == [(0x3012, 0x3004)], f"got {r3}"

    # 4. Nested loop detection
    nested = [
        (0x4000, "movs", "r1, #0", ""),
        (0x4002, "adds", "r1, #1", ""),
        (0x4004, "cmp", "r1, #10", ""),
        (0x4006, "bne.n", "4002 <f+0x2>", ""),
        (0x4008, "adds", "r0, #1", ""),
        (0x400a, "cmp", "r0, #5", ""),
        (0x400c, "bne.n", "4000 <f>", ""),
        (0x400e, "bx", "lr", ""),
    ]
    r4 = analyze_function_loops(nested)
    assert len(r4["cyclic_regions"]) == 1
    assert r4["cyclic_regions"][0]["nested"] is True

    # 5. Tight unbounded READY spin vs bounded pointer-walk loop
    unbounded_ready = [
        (0x5000, "ldr", "r0, [r3, #0]", ""),
        (0x5002, "lsls", "r0, r0, #23", ""),
        (0x5004, "bpl.n", "5000 <f>", ""),
        (0x5006, "bx", "lr", ""),
    ]
    assert check_tight_ready_spins(unbounded_ready) == 1

    ptr_mask_loop = [
        (0x6000, "ldrh", "r0, [r3, #0]", ""),
        (0x6002, "ubfx", "r0, r0, #0, #12", ""),
        (0x6006, "strh.w", "r0, [r3], #2", ""),
        (0x600a, "cmp", "r3, r1", ""),
        (0x600c, "bne.n", "6000 <f>", ""),
        (0x600e, "bx", "lr", ""),
    ]
    assert check_tight_ready_spins(ptr_mask_loop) == 0

    # 6. Duplicate static symbol names do not cross-contaminate reachability
    dup_entries = [
        (0x10000, "shot_step", [(0x10000, "bl", "10100 <engine_reset>", ""), (0x10004, "bx", "lr", "")]),
        (0x10100, "engine_reset", [(0x10100, "bx", "lr", "")]),
        (0x10200, "engine_reset", [(0x10200, "bl", "10300 <dma_stop_safely>", ""), (0x10204, "bx", "lr", "")]),
        (0x10300, "dma_stop_safely", [(0x10300, "bx", "lr", "")]),
    ]
    assert check_transitive_reachability(dup_entries, "shot_step", ("dma_stop_safely",)) == {
        "dma_stop_safely": False
    }

    # 7. A branch around a self-loop makes it unreachable, not a budgeted loop.
    dead = [(0x7000, "b.n", "7006 <f+0x6>", ""),
            (0x7002, "b.n", "7002 <f+0x2>", ""),
            (0x7006, "bx", "lr", "")]
    result = analyze_function_loops(dead)
    assert not result["cyclic_regions"] and not result["non_cyclic_backbranches"]

    # 8. The same two-entry literal veneer used for XIP -> SRAM in the candidate.
    veneer = [(0x10100, "veneer", [(0x10100, "ldr.w", "pc, [pc]", ""),
                                   (0x10104, ".word", "0x200023e1", "")]),
              (0x200023e0, "memset", [(0x200023e0, "bx", "lr", "")])]
    assert check_transitive_reachability(veneer, "veneer", ["memset"])["memset"]

    # 9. Missing/incomplete maps cannot establish a capacity; a readable stale
    # map or a different .heap size is not evidence for the given ELF either.
    from pathlib import Path
    from tempfile import TemporaryDirectory
    with TemporaryDirectory() as tmp:
        path = Path(tmp) / "test.map"
        assert parse_map_ram(str(path)) is None
        partial = "0x2007c0c0 __end__ = .\n0x20080000 __HeapLimit = .\n"
        path.write_text(partial, encoding="ascii")
        assert parse_map_ram(str(path)) is None
        path.write_text(partial + ".heap 0x2007c0c0 0x800\n", encoding="ascii")
        ram = parse_map_ram(str(path))
        assert ram is not None and ram["free_above_heap"] == 14144
        sections = " 18 .heap 00000800 2007c0c0 2007c0c0 "
        syms = {"__end__": (0x2007c0c0, 0, "B"), "__HeapLimit": (0x20080000, 0, "B")}
        assert map_matches_elf(ram, sections, syms)
        assert not map_matches_elf(ram, sections.replace("00000800", "00000400"), syms)
        assert not map_matches_elf(ram, sections, dict(syms, __end__=(0x200760e4, 0, "B")))

    # 10. V164-N2: Clip instructions to ELF st_size [entry, entry + st_size) so
    # trailing alignment `nop`s past st_size are excluded from static counts.
    padded_insns = [
        (0x8000, "movs", "r0, #1", ""),
        (0x8002, "bx", "lr", ""),
        (0x8004, "nop", "", ""),   # alignment padding outside st_size=4
    ]
    clipped = clip_insns_to_symbol_size(padded_insns, 0x8000, 4)
    assert len(clipped) == 2 and clipped[-1][0] == 0x8002
    r10 = analyze_function_loops(clipped)
    assert r10["total_insns"] == 2
    assert len(clip_insns_to_symbol_size(padded_insns, 0x8000, 0)) == 3

    # 11. W1-16: strobe_safe_off PIO0->ctrl SM0_ENABLE clear+store verification
    #     must verify an actual store to PIO0_BASE (0x50200000) with bit 0 cleared
    #     or atomic CLR alias (0x50203000) before gpio_set_function -- NOT any str.
    sso_rmw_ok = [
        (0x1000, "ldr", "r2, [pc, #16] @ (1014 <sso+0x14>)", ""),
        (0x1002, "ldr", "r3, [r2, #0]", ""),
        (0x1004, "bic.w", "r3, r3, #1", ""),
        (0x1008, "str", "r3, [r2, #0]", ""),
        (0x100a, "bl", "2000 <gpio_set_function>", ""),
        (0x1014, ".word", "0x50200000", ""),
    ]
    assert check_strobe_safe_off_pio_ctrl(sso_rmw_ok) == (3, 4, True)

    sso_clr_ok = [
        (0x1000, "ldr", "r2, [pc, #12] @ (1010 <sso+0x10>)", ""),
        (0x1002, "movs", "r3, #1", ""),
        (0x1004, "str", "r3, [r2, #0]", ""),
        (0x1006, "bl", "2000 <gpio_set_function>", ""),
        (0x1010, ".word", "0x50203000", ""),
    ]
    assert check_strobe_safe_off_pio_ctrl(sso_clr_ok) == (2, 3, True)

    sso_stack_str_fail = [
        (0x1000, "str", "r3, [sp, #4]", ""),
        (0x1002, "bl", "2000 <gpio_set_function>", ""),
    ]
    assert check_strobe_safe_off_pio_ctrl(sso_stack_str_fail)[2] is False

    sso_no_clear_fail = [
        (0x1000, "ldr", "r2, [pc, #12] @ (1010 <sso+0x10>)", ""),
        (0x1002, "ldr", "r3, [r2, #0]", ""),
        (0x1004, "orr.w", "r3, r3, #1", ""),
        (0x1008, "str", "r3, [r2, #0]", ""),
        (0x100a, "bl", "2000 <gpio_set_function>", ""),
        (0x1010, ".word", "0x50200000", ""),
    ]
    assert check_strobe_safe_off_pio_ctrl(sso_no_clear_fail)[2] is False

    sso_after_gpio_fail = [
        (0x1000, "bl", "2000 <gpio_set_function>", ""),
        (0x1004, "ldr", "r2, [pc, #12] @ (1014 <sso+0x14>)", ""),
        (0x1006, "ldr", "r3, [r2, #0]", ""),
        (0x1008, "bic.w", "r3, r3, #1", ""),
        (0x100c, "str", "r3, [r2, #0]", ""),
        (0x1014, ".word", "0x50200000", ""),
    ]
    assert check_strobe_safe_off_pio_ctrl(sso_after_gpio_fail)[2] is False

    print("ELF_AUDIT_SELF_TEST_PASS (11/11 CFG, symbol-clip, PIO0 CTRL, and RAM-layout test groups)")
    return 0


def audit_elf(elf_path: str, map_path: Optional[str], min_free_ram: int) -> int:
    if not os.path.isfile(elf_path):
        print(f"ERROR: ELF not found: {elf_path}", file=sys.stderr)
        return 2

    size_bin = _find_tool("arm-none-eabi-size")
    nm_bin = _find_tool("arm-none-eabi-nm")
    objdump_bin = _find_tool("arm-none-eabi-objdump")

    errors: List[str] = []

    print("=== arm-none-eabi-size ===")
    print(_run([size_bin, elf_path]).strip())

    nm_out = _run([nm_bin, "-Sn", elf_path])
    syms: Dict[str, Tuple[int, int, str]] = {}
    sym_sizes: Dict[Tuple[int, str], int] = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) == 4:
            addr = int(parts[0], 16)
            sz = int(parts[1], 16)
            syms[parts[3]] = (addr, sz, parts[2])
            sym_sizes[(addr, parts[3])] = sz
        elif len(parts) == 3:
            syms[parts[2]] = (int(parts[0], 16), 0, parts[1])

    print("\n=== Key SRAM / stack / retained symbols ===")
    key_names = [
        "emit_run", "strobe_live_measure_window", "strobe_live_measure_window.part.0",
        "adc_ring_nb_copy", "s_mirror", "s_notes", "adc_burst_stop_cb",
        "strobe_cam_end_irq_handler", "s_hist", "__StackBottom", "__StackTop",
    ]
    for k in key_names:
        if k in syms:
            a, sz, tp = syms[k]
            print(f"  {a:08x} {sz:08x} {tp} {k}")

    for name, exp_addr, exp_sz in (
        ("s_mirror", 0x20000110, 0xA0),
        ("s_notes", 0x200001B0, 0x58),
        ("__StackBottom", 0x20081000, None),
        ("__StackTop", 0x20082000, None),
    ):
        if name not in syms:
            errors.append(f"Missing required symbol: {name}")
        else:
            a, sz, _ = syms[name]
            if a != exp_addr or (exp_sz is not None and sz != exp_sz):
                errors.append(f"Symbol mismatch {name}: got 0x{a:08x}/0x{sz:x}")

    if map_path is None:
        map_path = elf_path + ".map"
    ram = parse_map_ram(map_path)
    if ram is None:
        errors.append(f"Missing or incomplete RAM layout in {map_path}")
    else:
        # A perfectly readable map from a smaller/older image is not evidence.
        sections = _run([objdump_bin, "-h", elf_path])
        if not map_matches_elf(ram, sections, syms):
            errors.append("Linker map RAM layout does not match the audited ELF")
        print("\n=== Main RAM headroom (.elf.map) ===")
        print(
            f"  __end__=0x{ram['end']:08x}, .heap={ram['heap_size']} B, "
            f"__HeapLimit=0x{ram['heap_limit']:08x}"
        )
        print(
            f"  free_above_end={ram['free_above_end']} B ({ram['free_above_end']/1024:.2f} KiB), "
            f"free_above_heap={ram['free_above_heap']} B ({ram['free_above_heap']/1024:.2f} KiB)"
        )
        if ram["free_above_heap"] < min_free_ram:
            errors.append(
                f"Free main RAM above .heap ({ram['free_above_heap']} B) < required {min_free_ram} B"
            )

    disasm = _run([objdump_bin, "-d", elf_path])
    raw_entries = parse_disassembly_entries(disasm)
    entries = [
        (a, name, clip_insns_to_symbol_size(insns, a, sym_sizes.get((a, name), 0)))
        for (a, name, insns) in raw_entries
    ]
    funcs = {name: insns for (_a, name, insns) in entries}

    for required in ("emit_run", "adc_ring_nb_copy", "strobe_live_measure_window",
                     "shot_step", "dma_stop_safely", "adc_engine_set_mode"):
        if not funcs.get(required):
            errors.append(f"Missing disassembly for required function: {required}")

    print("\n=== Unbounded READY spin loop check ===")
    for fn in ("adc_engine_set_mode", "adc_capture", "adc_capture_triggered"):
        if fn not in funcs:
            errors.append(f"Missing function for READY spin check: {fn}")
            continue
        spins = check_tight_ready_spins(funcs[fn])
        print(f"  {fn}: {len(funcs[fn])} insns, tight_ready_spin_loops={spins}")
        if spins != 0:
            errors.append(f"Detected {spins} tight READY spin loop(s) in {fn}")

    print("\n=== Direct call/branch reachability from shot_step (not register-indirect calls) ===")
    reach = check_transitive_reachability(
        entries, "shot_step", ("dma_stop_safely", "adc_engine_set_mode")
    )
    for tgt, ok in reach.items():
        print(f"  shot_step -> {tgt}: {ok}")
        if ok:
            errors.append(f"Forbidden reachability: shot_step -> {tgt}")

    print("\n=== strobe_safe_off & cmd_strobe ===")
    if "strobe_safe_off" in funcs:
        sso = funcs["strobe_safe_off"]
        ctrl_idx, gpio_idx, ctrl_ok = check_strobe_safe_off_pio_ctrl(sso)
        print(
            f"  strobe_safe_off: pio0_ctrl_clear_str_idx={ctrl_idx}, "
            f"gpio_set_function_idx={gpio_idx}, verified={ctrl_ok}"
        )
        if not ctrl_ok:
            errors.append(
                "strobe_safe_off did not clear+store PIO0->ctrl (0x50200000/0x50203000) "
                "before gpio_set_function"
            )
    else:
        errors.append("Missing strobe_safe_off")

    if "cmd_strobe" in funcs:
        cs = funcs["cmd_strobe"][:16]
        has_288 = any(_base_mnem(m) == "sub" and "sp" in o and "#288" in o for (_a, m, o, _r) in cs)
        print(f"  cmd_strobe: sub sp, #288 = {has_288}")
        if not has_288:
            errors.append("cmd_strobe prologue missing expected sub sp, #288")
    else:
        errors.append("Missing cmd_strobe")

    print("\n=== Cyclic-CFG loop audit (Tarjan SCC, closes V163-N1) ===")
    for fn in ("adc_ring_nb_copy", "strobe_live_measure_window", "strobe_live_measure_window.part.0", "emit_run"):
        if fn not in funcs:
            continue
        res = analyze_function_loops(funcs[fn])
        regs = res["cyclic_regions"]
        nc = res["non_cyclic_backbranches"]
        if fn == "emit_run" and len(regs) != 15:
            errors.append(f"Expected 15 emit_run cyclic regions, found {len(regs)}")
        if fn == "strobe_live_measure_window" and not regs and not funcs.get(fn + ".part.0"):
            errors.append("No measurement loop body in linked disassembly")
        print(
            f"  {fn}: {res['total_insns']} insns, "
            f"{len(regs)} cyclic region(s), "
            f"{len(nc)} non-cyclic backward branch(es)"
        )
        for i, reg in enumerate(regs, 1):
            flags = []
            if reg["split"]:
                flags.append("SPLIT")
            if reg["nested"]:
                flags.append("NESTED")
            flag_str = f" [{' '.join(flags)}]" if flags else ""
            be_str = ", ".join(f"0x{u:08x}->0x{v:08x}" for (u, v) in reg["backedges"])
            print(
                f"    [{i:2d}] {format_spans(reg['spans'])} "
                f"({reg['insn_count']} cyclic insns; backedges: {be_str}){flag_str}"
            )
            if fn == "emit_run" and reg["nested"]:
                errors.append(f"Nested cycle detected in emit_run region {i}")
        for u, v in nc:
            print(f"    [non-cyclic backbranch] 0x{u:08x} -> 0x{v:08x} (NOT a loop)")

    if errors:
        print("\nELF_AUDIT_ERRORS:")
        for e in errors:
            print(f"  ERROR: {e}")
        print("ELF_AUDIT_STATUS: FAIL")
        return 1

    print("\nELF_AUDIT_STATUS: PASS")
    return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="PiTrac V2 linked ARM ELF audit (V163-N1 SCC loops)")
    ap.add_argument("elf", nargs="?", help="Path to pitrac.elf")
    ap.add_argument("--map", dest="map_path", default=None, help="Optional path to pitrac.elf.map")
    ap.add_argument(
        "--min-free-ram",
        type=int,
        default=12288,
        help="Minimum required free main RAM above .heap in bytes (default: 12288)",
    )
    ap.add_argument("--self-test", action="store_true", help="Run synthetic CFG unit tests")
    args = ap.parse_args(argv)

    if args.self_test:
        rc = self_test()
        if rc != 0 or not args.elf:
            return rc

    if not args.elf:
        ap.error("Provide an ELF path or --self-test")

    return audit_elf(args.elf, args.map_path, args.min_free_ram)


if __name__ == "__main__":
    sys.exit(main())
