#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline placement check for the Snowfox g_led_config RGB layout (Phase 10).

Verifies for both target ELFs produced by check.py that g_led_config:

  - is a single weak OBJECT symbol of the size implied by keyboard.json,
  - has a flash address inside the board flash0 region,
  - lives in an allocated, non-writable PROGBITS section (ELF section flags
    are inspected directly: a weak object still shows as 'V' in nm, so the
    nm letter alone cannot prove read-only placement),
  - needs no RAM relocation (its PT_LOAD segment has p_vaddr == p_paddr),
  - matches keyboard.json byte for byte: the full matrix including NO_LED
    holes, every coordinate byte and every flag byte,
  - agrees with the shipped BIN at the symbol's flash offset,
  - leaves no residual copy of the payload in any writable allocated section,
  - matches a reference (pre-change) build byte for byte when one is given,
    and reports the symbol-level RAM/flash placement delta.

keyboard.json stays the single layout source; nothing here is hard-coded to
a particular byte count, address or margin. The native warning fixture uses
a const fake and cannot prove production placement; this tool reads the real
ELF/BIN artifacts instead.

Usage (from the repository root):

    python3 tools/snowfox/led_config_check.py --build-dir .build/snowfox-check \
        [--reference-build-dir .build/snowfox-pre] [--json report.json]

Exit status: 0 = PASS, 1 = FAIL. Read-only: never builds, flashes or edits
firmware, artifacts or the budget.
"""

import argparse
import json
from pathlib import Path
import re
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check as snowfox_check  # noqa: E402

BOARD_DIR = snowfox_check.BOARD_DIR
KEYBOARD_JSON = BOARD_DIR / "keyboard.json"
TARGET_PREFIX = snowfox_check.TARGET_PREFIX
TARGETS = ("default", "via")
APP_START = snowfox_check.APP_START
SYMBOL = "g_led_config"
NO_LED = 255

# ELF32 constants (little-endian Arm).
SHT_PROGBITS = 1
SHT_NOBITS = 8
SHF_WRITE = 0x1
SHF_ALLOC = 0x2
PT_LOAD = 1


class LedConfigError(Exception):
    """The check could not continue (missing evidence)."""


def expected_layout(root):
    """Reconstruct the packed led_config_t bytes from keyboard.json.

    Mirrors lib/python/qmk/cli/generate/keyboard_c.py::_gen_led_config:
    matrix_co[rows][cols] with NO_LED holes, then point[x,y] per LED, then
    one flags byte per LED. Structs are PACKED, so no padding is expected.
    """
    kb = json.loads((root / KEYBOARD_JSON).read_text())
    rows = len(kb["matrix_pins"]["rows"])
    cols = len(kb["matrix_pins"]["cols"])
    layout = kb["rgb_matrix"]["layout"]
    matrix = [[NO_LED] * cols for _ in range(rows)]
    points, flags = [], []
    for index, led in enumerate(layout):
        row, col = led["matrix"]
        if not (0 <= row < rows and 0 <= col < cols):
            raise LedConfigError(f"keyboard.json LED {index} matrix [{row},{col}] "
                                 f"outside {rows}x{cols}")
        matrix[row][col] = index
        points += [led.get("x", 0), led.get("y", 0)]
        flags.append(led.get("flags", 0))
    matrix_bytes = bytes(sum(matrix, []))
    point_bytes = bytes(points)
    flag_bytes = bytes(flags)
    return {
        "rows": rows, "cols": cols, "led_count": len(layout),
        "holes": matrix_bytes.count(NO_LED),
        "matrix_bytes": len(matrix_bytes),
        "coordinate_bytes": len(point_bytes),
        "flag_bytes": len(flag_bytes),
        "expected_size": len(matrix_bytes) + len(point_bytes) + len(flag_bytes),
        "payload": matrix_bytes + point_bytes + flag_bytes,
        "regions": {"matrix_co": matrix_bytes, "point": point_bytes,
                    "flags": flag_bytes},
    }


def elf_sections(data):
    """Parse ELF32 section headers directly (exact flags, no text parsing)."""
    if data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise LedConfigError("not a little-endian ELF32 image")
    e_shoff, = struct.unpack_from("<I", data, 0x20)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    headers = [struct.unpack_from("<10I", data, e_shoff + i * e_shentsize)
               for i in range(e_shnum)]
    strtab = headers[e_shstrndx]
    names = data[strtab[4]:strtab[4] + strtab[5]]

    def name_of(offset):
        end = names.index(b"\0", offset)
        return names[offset:end].decode()

    sections = []
    for index, sh in enumerate(headers):
        sections.append({
            "index": index, "name": name_of(sh[0]), "type": sh[1],
            "flags": sh[2], "addr": sh[3], "offset": sh[4], "bytes": sh[5],
        })
    return sections


def elf_load_segments(data):
    """PT_LOAD segments: (vaddr, paddr, filesz, memsz)."""
    e_phoff, = struct.unpack_from("<I", data, 0x1C)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x2A)
    segments = []
    for i in range(e_phnum):
        ph = struct.unpack_from("<8I", data, e_phoff + i * e_phentsize)
        if ph[0] == PT_LOAD:
            segments.append({"vaddr": ph[2], "paddr": ph[3],
                             "filesz": ph[4], "memsz": ph[5]})
    return segments


def symbol_records(toolchain, elf):
    """All readelf symbol table entries named g_led_config (no dedupe)."""
    code, out = snowfox_check.run(
        [str(toolchain["arm_bin"] / "arm-none-eabi-readelf"), "-sW", str(elf)],
        env=snowfox_check.build_env(toolchain, None))
    if code != 0:
        raise LedConfigError(f"readelf failed on {elf}")
    records = []
    for line in out.splitlines():
        match = re.match(
            r"\s*\d+:\s+([0-9a-fA-F]+)\s+(\d+)\s+(\w+)\s+(\w+)\s+(\S+)\s+(\S+)\s+(.*)$",
            line)
        if not match:
            continue
        value, size, typ, bind, _vis, ndx, name = match.groups()
        if name.strip() != SYMBOL:
            continue
        records.append({"addr": int(value, 16), "size": int(size), "type": typ,
                        "bind": bind, "ndx": ndx})
    return records


def nm_letter(toolchain, elf):
    """nm type letter for g_led_config (weak objects show 'V', not 'R')."""
    code, out = snowfox_check.run(
        [str(toolchain["arm_bin"] / "arm-none-eabi-nm"), "-S", str(elf)],
        env=snowfox_check.build_env(toolchain, None))
    if code != 0:
        raise LedConfigError(f"nm failed on {elf}")
    letters = []
    for line in out.splitlines():
        fields = line.split()
        if fields and fields[-1] == SYMBOL and len(fields) >= 3:
            letters.append(fields[-2])
    return letters


def containing_section(sections, addr, size):
    for sec in sections:
        if sec["type"] == SHT_NOBITS or sec["bytes"] == 0:
            continue
        if sec["addr"] <= addr and addr + size <= sec["addr"] + sec["bytes"]:
            return sec
    return None


def payload_at(data, sec, addr, size):
    off = sec["offset"] + (addr - sec["addr"])
    return data[off:off + size]


def placement_facts(toolchain, root, elf_path, bin_path, layout):
    """Extract symbol placement and payload from one real image."""
    data = elf_path.read_bytes()
    sections = elf_sections(data)
    records = symbol_records(toolchain, elf_path)
    facts = {"elf": str(elf_path), "nm_letters": nm_letter(toolchain, elf_path),
             "symbol_count": len(records)}
    if len(records) != 1:
        facts["error"] = f"expected exactly one {SYMBOL} symbol, found {len(records)}"
        return facts
    rec = records[0]
    facts.update({"addr": rec["addr"], "size": rec["size"], "type": rec["type"],
                  "bind": rec["bind"]})
    sec = containing_section(sections, rec["addr"], rec["size"])
    if sec is None:
        facts["error"] = "no loaded section contains the symbol"
        return facts
    facts["section"] = {"name": sec["name"], "type": sec["type"],
                        "flags": sec["flags"], "addr": sec["addr"],
                        "offset": sec["offset"],
                        "writable": bool(sec["flags"] & SHF_WRITE),
                        "alloc": bool(sec["flags"] & SHF_ALLOC)}
    facts["payload"] = payload_at(data, sec, rec["addr"], rec["size"])
    for seg in elf_load_segments(data):
        if seg["vaddr"] <= rec["addr"] < seg["vaddr"] + seg["memsz"]:
            facts["segment"] = seg
            break
    # Residual-copy scan: the exact payload must not appear in any writable
    # allocated section's file image (RAM init data included).
    residual = []
    for other in sections:
        if not facts["payload"]:
            break
        if other["type"] != SHT_PROGBITS or not (other["flags"] & SHF_ALLOC):
            continue
        if not (other["flags"] & SHF_WRITE) or other["bytes"] == 0:
            continue
        blob = data[other["offset"]:other["offset"] + other["bytes"]]
        if facts["payload"] and facts["payload"] in blob:
            residual.append(other["name"])
    facts["residual_writable_sections"] = residual
    if bin_path is not None and bin_path.is_file():
        bin_data = bin_path.read_bytes()
        offset = rec["addr"] - APP_START
        facts["bin_payload"] = bin_data[offset:offset + rec["size"]] \
            if 0 <= offset and offset + rec["size"] <= len(bin_data) else None
    return facts


def region_match(payload, layout):
    """Per-region comparison against the keyboard.json reconstruction."""
    out, cursor = {}, 0
    for name, expected in layout["regions"].items():
        chunk = payload[cursor:cursor + len(expected)]
        out[name] = {"bytes": len(expected), "match": chunk == expected}
        cursor += len(expected)
    return out


def check_target(toolchain, root, build_dir, keymap, layout, reference_dir):
    elf = build_dir / f"{TARGET_PREFIX}_{keymap}.elf"
    binary = build_dir / f"{TARGET_PREFIX}_{keymap}.bin"
    if not elf.is_file():
        raise LedConfigError(f"missing artifact {elf}")
    findings = []

    def finding(code, passed, message):
        findings.append({"code": code, "passed": bool(passed), "message": message})

    facts = placement_facts(toolchain, root, elf, binary, layout)
    target = {"target": f"{snowfox_check.BOARD}:{keymap}", "facts": {
        k: v for k, v in facts.items() if k not in ("payload", "bin_payload")}}
    if "error" in facts:
        finding("symbol-present", False, facts["error"])
        target["findings"] = findings
        target["passed"] = False
        return target

    addr, size = facts["addr"], facts["size"]
    regions = parse_ld_regions(root)
    flash = regions["flash0"]
    finding("symbol-present", facts["type"] == "OBJECT",
            f"{SYMBOL} is {facts['type']} at {addr:#010x}, {size} B "
            f"(expected {layout['expected_size']} B)")
    finding("symbol-size", size == layout["expected_size"],
            f"symbol size {size} B vs keyboard.json {layout['expected_size']} B")
    finding("weak-binding", facts["bind"] == "WEAK",
            f"binding {facts['bind']} (weak override semantics must survive); "
            f"nm letter(s): {', '.join(facts['nm_letters']) or 'none'}")
    in_flash = flash["origin"] <= addr and addr + size <= flash["origin"] + flash["bytes"]
    finding("flash-address", in_flash,
            f"address {addr:#010x} {'inside' if in_flash else 'outside'} flash0 "
            f"[{flash['origin']:#x}, {flash['origin'] + flash['bytes']:#x})")
    sec = facts["section"]
    readonly = (sec["type"] == SHT_PROGBITS and sec["alloc"] and not sec["writable"])
    finding("readonly-section", readonly,
            f"section {sec['name']} type={sec['type']} flags={sec['flags']:#x} "
            f"(PROGBITS={SHT_PROGBITS}, ALLOC required, WRITE forbidden)")
    seg = facts.get("segment")
    no_reloc = seg is not None and seg["vaddr"] == seg["paddr"]
    finding("no-ram-relocation", no_reloc,
            f"PT_LOAD vaddr {seg['vaddr']:#x} vs paddr {seg['paddr']:#x}"
            if seg else "no PT_LOAD segment contains the symbol")
    payload = facts["payload"]
    matches_json = payload == layout["payload"]
    regions_result = region_match(payload, layout)
    detail = ", ".join(f"{name} {r['bytes']} B {'OK' if r['match'] else 'DIFF'}"
                       for name, r in regions_result.items())
    finding("layout-matches-keyboard-json", matches_json,
            f"all {len(payload)} B vs keyboard.json ({detail})")
    target["region_match"] = regions_result
    bin_payload = facts.get("bin_payload")
    finding("bin-matches-elf", bin_payload == payload,
            f"BIN bytes at flash offset {addr - APP_START:#x} "
            f"{'agree' if bin_payload == payload else 'DISAGREE'} with the ELF")
    finding("no-residual-ram-copy", not facts["residual_writable_sections"],
            "payload absent from every writable allocated section"
            if not facts["residual_writable_sections"] else
            "payload found in writable section(s): "
            + ", ".join(facts["residual_writable_sections"]))

    if reference_dir is not None:
        ref_elf = reference_dir / f"{TARGET_PREFIX}_{keymap}.elf"
        if not ref_elf.is_file():
            raise LedConfigError(f"missing reference artifact {ref_elf}")
        ref = placement_facts(toolchain, root, ref_elf, None, layout)
        if "error" in ref:
            finding("reference-bytes-match", False, f"reference: {ref['error']}")
        else:
            same = ref["payload"] == payload
            finding("reference-bytes-match", same,
                    f"all {size} B {'identical to' if same else 'DIFFER from'} "
                    f"the reference image")
            ref_sec = ref["section"]
            ref_in_ram = ref_sec["writable"] and ref_sec["alloc"]
            target["reference"] = {
                "elf": str(ref_elf), "addr": ref["addr"], "size": ref["size"],
                "section": ref_sec["name"], "writable": ref_sec["writable"],
                "bytes_match": same,
                "ram_bytes_recovered": ref["size"] if ref_in_ram and not sec["writable"] else 0,
            }
    target["findings"] = findings
    target["passed"] = all(f["passed"] for f in findings)
    return target


def parse_ld_regions(root):
    return snowfox_check.parse_ld_memory(root / snowfox_check.LDSCRIPT)


def run_check(build_dir, reference_dir=None, root=None):
    root = Path(root) if root else snowfox_check.repo_root()
    build_dir = Path(build_dir)
    reference_dir = Path(reference_dir) if reference_dir else None
    toolchain = snowfox_check.discover_toolchain(root)
    layout = expected_layout(root)
    targets = [check_target(toolchain, root, build_dir, keymap, layout, reference_dir)
               for keymap in TARGETS]
    return {
        "schema": 1,
        "build_dir": str(build_dir),
        "reference_build_dir": str(reference_dir) if reference_dir else None,
        "keyboard_json": {k: v for k, v in layout.items()
                          if k not in ("payload", "regions")},
        "targets": targets,
        "status": "PASS" if all(t["passed"] for t in targets) else "FAIL",
    }


def print_report(results):
    print(f"Snowfox g_led_config placement check — {results['build_dir']}")
    kj = results["keyboard_json"]
    print(f"keyboard.json: {kj['rows']}x{kj['cols']} matrix, {kj['led_count']} LEDs, "
          f"{kj['holes']} NO_LED holes, {kj['expected_size']} B expected "
          f"({kj['matrix_bytes']} matrix + {kj['coordinate_bytes']} coordinate "
          f"+ {kj['flag_bytes']} flag bytes)")
    for target in results["targets"]:
        print(f"\n{target['target']}")
        facts = target["facts"]
        if "addr" in facts:
            sec = facts["section"]
            print(f"  {SYMBOL}: {facts['addr']:#010x} {facts['size']} B "
                  f"{facts['bind']} {facts['type']} in {sec['name']} "
                  f"(flags {sec['flags']:#x}, nm {','.join(facts['nm_letters'])})")
        for f in target["findings"]:
            print(f"  {'PASS' if f['passed'] else 'FAIL'} {f['code']}: {f['message']}")
        ref = target.get("reference")
        if ref:
            print(f"  reference: {ref['addr']:#010x} in {ref['section']} "
                  f"(writable={ref['writable']}); "
                  f"RAM bytes recovered: {ref['ram_bytes_recovered']}")
    print(f"\nresult: {results['status']}")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default=".build/snowfox-check",
                        help="isolated build directory holding both target artifacts")
    parser.add_argument("--reference-build-dir", default=None,
                        help="pre-change build directory for byte-for-byte comparison")
    parser.add_argument("--json", default=None, help="also write JSON results here")
    args = parser.parse_args(argv)
    try:
        results = run_check(args.build_dir, args.reference_build_dir)
    except (LedConfigError, snowfox_check.CheckError) as error:
        print(f"FAIL missing-evidence: {error}")
        return 1
    print_report(results)
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=2) + "\n")
        print(f"results: {args.json}")
    return 0 if results["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
