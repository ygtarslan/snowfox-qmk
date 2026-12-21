#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline placement and semantic check for Snowfox USB report metadata.

Phase 10.1 moves the immutable USB report storage descriptors, the report
pointer arrays and the interface lookup table into read-only flash on the
USB_REPORT_METADATA_CONST opt-in build. Phase 10.2 bounds the Snowfox
usb_fs_report_t.data capacity to 32 bytes (44-byte objects, length at offset
40) while preserving the 64-byte default layout (76-byte objects, length at
offset 72) as a verified full-size control. The report objects themselves
stay writable RAM.

The check reads the real ELF/BIN artifacts for both targets directly (no
assembler/disassembler dependency, no device access) and verifies:

  - usb_endpoint_interface_lut is one allocated PROGBITS non-writable object
    in flash (no RAM relocation), maps interface 0 to the shared endpoint and
    interface 1 (VIA only) to the Raw HID endpoint, and matches the shipped
    BIN;
  - usb_endpoints_in stays a writable RAM object whose stride is one of the two
    verified Arm IN layouts: pre-S02 144 B/endpoint (report_storage at 140) or
    S02 USB_IN_TRACKED_TRANSFERS 148 B/endpoint (report_storage at 144, with
    tx_epoch/tx_completed at 138/140). The layout is selected per image from the
    checked symbol size (144 default / 288 VIA, or 148 / 296 tracked); the last
    word points to the endpoint's storage descriptor. Compiled IN endpoint
    fields at their Arm offsets keep the 32-byte maximum packet size, 32-byte
    queue buffer, depth 2 and 72-byte queue storage. The OUT layout is
    independent of the tracked opt-in (136 B, no report_storage) and the VIA Raw
    OUT endpoint fields match;
  - each storage descriptor (28 B) is in read-only flash, its callback fields
    resolve to the expected production handlers, and its reports field
    points to the expected read-only pointer array (36 B shared, 4 B raw);
  - the anonymous pointer arrays contain the expected report IDs and lengths
    (shared index 1=Keyboard 9 B, 3=System 3 B, 4=Consumer 3 B, 6=NKRO 32 B;
    raw index 0=Raw HID 32 B), every non-NULL entry points to its own mutable
    usb_fs_report_t in writable RAM with the verified 32-byte Snowfox layout,
    and no two entries share a report object;
  - report objects have exact initial bytes; the two usb_report_handling.c
    scratch reports stay separate and writable;
  - USB descriptor blobs and the logical interface/callback/report graph
    (normalized across 32/64-byte report layouts and across the two endpoint IN
    layouts, treating only the verified tracked stride delta as intentional)
    match a reference build when one is given, and report bytes match the
    shipped BIN;
  - no exact copy of a moved metadata object remains in a writable section.

Synthetic hidden symbol names (__compound_literal.N) are identified by
section, size and pointer-target role rather than by number because GCC may
renumber them. Negative fixtures cover accidental report placement in flash,
opted-out mutable metadata, wrong callback targets, wrong report IDs/lengths,
shared report objects and broken interface mapping.

Usage (from the repository root):

    python3 tools/snowfox/usb_metadata_check.py --build-dir .build/snowfox-check \
        [--reference-build-dir .build/snowfox-pre] [--json report.json]

Exit status: 0 = PASS, 1 = FAIL. Read-only: never builds, flashes or edits
firmware, artifacts or the budget.
"""

import argparse
import json
from pathlib import Path
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check as snowfox_check  # noqa: E402

BOARD_DIR = snowfox_check.BOARD_DIR
TARGET_PREFIX = snowfox_check.TARGET_PREFIX
TARGETS = ("default", "via")
APP_START = snowfox_check.APP_START

# ELF32 constants (little-endian Arm).
SHT_PROGBITS = 1
SHT_SYMTAB = 2
SHT_NOBITS = 8
SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4
PT_LOAD = 1
STT_OBJECT = 1
STT_FUNC = 2
STT_FILE = 4
STB_LOCAL = 0

# Snowfox fixed-layout objects (Arm EABI, 32-bit).
DESCRIPTOR_SIZE = 28
ENDPOINT_OUT_SIZE = 136
SHARED_REPORT_ENTRIES = 9       # REPORT_ID_COUNT + 1 (0..8)
RAW_REPORT_ENTRIES = 1

# usb_fs_report_t layouts: 4-byte idle_rate + 4-byte last_report + data[] +
# 4-byte length (all 4-byte aligned). Snowfox opts into 32 B; the historical
# non-opted-in default remains 64 B.
REPORT_DATA_OFFSET = 8
REPORT_LAYOUTS = {
    32: {"capacity": 32, "object_size": 44, "id_offset": 8, "length_offset": 40},
    64: {"capacity": 64, "object_size": 76, "id_offset": 8, "length_offset": 72},
}
REPORT_SIZE_TO_LAYOUT = {layout["object_size"]: layout for layout in REPORT_LAYOUTS.values()}
EXPECTED_DATA_CAPACITY = 32

# Compile-time usb_endpoint_in_t / usb_endpoint_out_t field offsets for the
# LPC11Uxx ChibiOS build (verified by the Arm header compile probes in
# tests/test_usb_metadata_check.py). These fields precede the S02 tracked
# counters and keep identical offsets in both verified IN layouts.
ENDPOINT_IN_OFFSETS = {
    "ep_mode": 56,
    "in_cb": 64,
    "out_cb": 68,
    "in_maxsize": 72,
    "out_maxsize": 74,
    "ep": 116,
    "buffer_capacity": 120,
    "buffer_size": 124,
    "buffer": 128,
}
# Verified usb_endpoint_in_t layouts keyed by stride. The S02
# USB_IN_TRACKED_TRANSFERS opt-in inserts uint16_t tx_epoch / tx_completed
# after timed_out and before report_storage, moving report_storage from 140 to
# 144 and the stride from 144 to 148. No earlier field moves. The layout is
# selected per image from the checked usb_endpoints_in symbol size.
ENDPOINT_IN_LAYOUTS = {
    144: {"stride": 144, "report_storage": 140, "tracked": False,
          "tx_epoch": None, "tx_completed": None, "name": "pre-S02"},
    148: {"stride": 148, "report_storage": 144, "tracked": True,
          "tx_epoch": 138, "tx_completed": 140, "name": "S02-tracked"},
}
# usb_endpoint_out_t has neither report_storage nor tracked counters, so the
# OUT layout is independent of USB_IN_TRACKED_TRANSFERS and stays 136 B.
ENDPOINT_OUT_OFFSETS = dict(ENDPOINT_IN_OFFSETS)
USB_EP_MODE_TYPE_INTR = 3
EXPECTED_EPSIZE = 32
EXPECTED_BUFFER_CAPACITY = 2
EXPECTED_BUFFER_OBJECT_SIZE = (EXPECTED_EPSIZE + 4) * EXPECTED_BUFFER_CAPACITY  # BQ_BUFFER_SIZE, size_t=4
ENDPOINT_EXPECTATIONS = {
    "default": {
        "in": [{"role": "shared", "ep": 1}],
        "out": [],
    },
    "via": {
        "in": [{"role": "shared", "ep": 3}, {"role": "raw", "ep": 1}],
        "out": [{"role": "raw", "ep": 2}],
    },
}

# Expected shared endpoint report table: index -> (report ID byte, length).
EXPECTED_SHARED_REPORTS = {
    1: (1, 9, "keyboard"),
    3: (3, 3, "system"),
    4: (4, 3, "consumer"),
    6: (6, 32, "nkro"),
}
EXPECTED_RAW_REPORTS = {0: (0, 32, "raw")}

# Descriptor fields in struct declaration order after the reports pointer.
DESCRIPTOR_CALLBACK_FIELDS = (
    "get_report",
    "set_report",
    "reset_report",
    "set_idle",
    "get_idle",
    "idle_timer_elasped",
)
SHARED_CALLBACKS = {
    "get_report": "usb_shared_get_report",
    "set_report": "usb_shared_set_report",
    "reset_report": "usb_shared_reset_report",
    "set_idle": "usb_shared_set_idle_rate",
    "get_idle": "usb_shared_get_idle_rate",
    "idle_timer_elasped": "usb_shared_idle_timer_elapsed",
}
RAW_CALLBACKS = {
    "get_report": "usb_get_report",
    "set_report": "usb_set_report",
    "reset_report": "usb_reset_report",
    "set_idle": "usb_set_idle_rate",
    "get_idle": "usb_get_idle_rate",
    "idle_timer_elasped": "usb_idle_timer_elapsed",
}

USB_DESCRIPTOR_SYMBOLS = (
    "DeviceDescriptor",
    "ConfigurationDescriptor",
    "SharedReport",
    "RawReport",
    "ProductString",
    "ManufacturerString",
    "SerialNumberString",
    "LanguageString",
)


class UsbMetadataError(Exception):
    """The check could not continue (missing or malformed evidence)."""


def _u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def parse_elf(path):
    """Parse ELF32 LE sections, load segments and the full symbol table."""
    data = Path(path).read_bytes()
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise UsbMetadataError(f"{path}: not a little-endian ELF32 image")
    shoff = _u32(data, 0x20)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    phoff = _u32(data, 0x1C)
    phentsize, phnum = struct.unpack_from("<HH", data, 0x2A)
    if shnum == 0 or shstrndx >= shnum:
        raise UsbMetadataError(f"{path}: missing section headers")

    raw_sections = []
    for i in range(shnum):
        off = shoff + i * shentsize
        if off + 40 > len(data):
            raise UsbMetadataError(f"{path}: truncated section table")
        fields = struct.unpack_from("<10I", data, off)
        raw_sections.append({
            "index": i, "name_off": fields[0], "type": fields[1],
            "flags": fields[2], "addr": fields[3], "offset": fields[4],
            "size": fields[5], "link": fields[6], "info": fields[7],
        })
    shstr = raw_sections[shstrndx]
    names = data[shstr["offset"]:shstr["offset"] + shstr["size"]]

    def section_name(offset):
        end = names.find(b"\0", offset)
        if end < 0:
            end = len(names)
        return names[offset:end].decode("utf-8", "replace")

    sections = []
    for sec in raw_sections:
        sec = dict(sec)
        sec["name"] = section_name(sec["name_off"])
        del sec["name_off"]
        sections.append(sec)

    segments = []
    for i in range(phnum):
        off = phoff + i * phentsize
        if off + 32 > len(data):
            raise UsbMetadataError(f"{path}: truncated program header table")
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, _flags, _align = struct.unpack_from("<8I", data, off)
        if p_type == PT_LOAD:
            segments.append({
                "offset": p_offset, "vaddr": p_vaddr, "paddr": p_paddr,
                "filesz": p_filesz, "memsz": p_memsz,
            })

    symbols = []
    symtab = next((s for s in sections if s["type"] == SHT_SYMTAB), None)
    if symtab is None:
        raise UsbMetadataError(f"{path}: no symbol table")
    strtab = sections[symtab["link"]]
    strings = data[strtab["offset"]:strtab["offset"] + strtab["size"]]
    current_file = None
    entsize = symtab.get("entsize") or 16
    count = symtab["size"] // entsize
    for i in range(count):
        off = symtab["offset"] + i * entsize
        if off + 16 > len(data):
            break
        st_name, st_value, st_size, st_info, _st_other, st_shndx = struct.unpack_from("<IIIBBH", data, off)
        end = strings.find(b"\0", st_name)
        if end < 0:
            end = len(strings)
        name = strings[st_name:end].decode("utf-8", "replace")
        bind = st_info >> 4
        typ = st_info & 0xF
        if typ == STT_FILE:
            current_file = Path(name).name
            continue
        symbols.append({
            "name": name, "value": st_value, "size": st_size, "type": typ,
            "bind": bind, "shndx": st_shndx,
            "file": current_file if bind == STB_LOCAL else None,
        })

    return {"path": Path(path), "data": data, "sections": sections,
            "segments": segments, "symbols": symbols}


def section_containing(elf, addr, size):
    for sec in elf["sections"]:
        if not (sec["flags"] & SHF_ALLOC):
            continue
        if sec["addr"] <= addr and addr + size <= sec["addr"] + sec["size"]:
            return sec
    return None


def read_bytes_at(elf, addr, size):
    sec = section_containing(elf, addr, size)
    if sec is None:
        return None
    if sec["type"] == SHT_NOBITS:
        return b"\0" * size
    off = sec["offset"] + (addr - sec["addr"])
    return elf["data"][off:off + size]


def symbol_bytes(elf, sym):
    return read_bytes_at(elf, sym["value"], sym["size"])


def obj_symbols(elf, file_name=None, size=None, type_filter=STT_OBJECT):
    result = []
    for sym in elf["symbols"]:
        if sym["type"] != type_filter or sym["size"] == 0:
            continue
        if file_name is not None and sym["file"] != file_name:
            continue
        if size is not None and sym["size"] != size:
            continue
        result.append(sym)
    return result


def global_object(elf, name):
    matches = [s for s in elf["symbols"]
               if s["name"] == name and s["type"] == STT_OBJECT and s["size"] > 0]
    return matches


def object_at(elf, addr, file_name=None, size=None):
    for sym in elf["symbols"]:
        if sym["type"] != STT_OBJECT or sym["size"] == 0:
            continue
        if sym["value"] != addr:
            continue
        if file_name is not None and sym["file"] != file_name:
            continue
        if size is not None and sym["size"] != size:
            continue
        return sym
    return None


def function_at(elf, addr):
    names = []
    for sym in elf["symbols"]:
        if sym["type"] != STT_FUNC or sym["size"] == 0:
            continue
        if sym["value"] in (addr, addr & ~1, addr | 1):
            names.append(sym["name"])
    names = sorted(set(names))
    return names[0] if len(names) == 1 else None


def is_writable_ram(sec):
    return bool(sec and (sec["flags"] & SHF_WRITE) and (sec["flags"] & SHF_ALLOC))


def is_flash_readonly(elf, addr, size, regions):
    sec = section_containing(elf, addr, size)
    if sec is None:
        return False, None, "no section contains object"
    flash = regions["flash0"]
    in_flash = flash["origin"] <= addr and addr + size <= flash["origin"] + flash["bytes"]
    readonly = (sec["type"] == SHT_PROGBITS and bool(sec["flags"] & SHF_ALLOC)
                and not (sec["flags"] & SHF_WRITE)
                and not (sec["flags"] & SHF_EXECINSTR))
    seg = next((s for s in elf["segments"]
                if s["vaddr"] <= addr and addr + size <= s["vaddr"] + s["memsz"]), None)
    no_reloc = seg is not None and seg["vaddr"] == seg["paddr"]
    return in_flash and readonly and no_reloc, sec, {
        "in_flash": in_flash, "readonly": readonly, "no_ram_relocation": no_reloc,
    }


def in_ram_region(addr, size, regions):
    ram = regions["ram0"]
    return ram["origin"] <= addr and addr + size <= ram["origin"] + ram["bytes"]


def bin_bytes_for(elf, bin_data, addr, size):
    for seg in elf["segments"]:
        if seg["vaddr"] <= addr and addr + size <= seg["vaddr"] + seg["memsz"]:
            if addr + size > seg["vaddr"] + seg["filesz"]:
                return None
            off = seg["paddr"] + (addr - seg["vaddr"]) - APP_START
            if off < 0 or off + size > len(bin_data):
                return None
            return bin_data[off:off + size]
    return None


def expected_report_bytes(report_id, length, layout):
    if not (0 <= report_id <= 0xFF):
        raise UsbMetadataError(f"invalid report id {report_id}")
    capacity = layout["capacity"]
    return (b"\0" * REPORT_DATA_OFFSET + bytes([report_id]) + b"\0" * (capacity - 1)
            + struct.pack("<I", length))


def expected_candidate_bytes(has_raw):
    shared_desc = 28 + 36
    raw_desc = (28 + 4) if has_raw else 0
    return shared_desc + raw_desc + (2 if has_raw else 1)


def report_object_at(elf, addr, file_name="usb_endpoints.c"):
    matches = [s for s in elf["symbols"]
               if s["type"] == STT_OBJECT and s["value"] == addr
               and s["file"] == file_name and s["size"] in REPORT_SIZE_TO_LAYOUT]
    return matches[0] if len(matches) == 1 else None


def analyze_image(build_dir, keymap, regions, bin_required=True, expected_capacity=EXPECTED_DATA_CAPACITY):
    """Extract the semantic report-metadata graph and placement facts."""
    build_dir = Path(build_dir)
    elf_path = build_dir / f"{TARGET_PREFIX}_{keymap}.elf"
    bin_path = build_dir / f"{TARGET_PREFIX}_{keymap}.bin"
    if not elf_path.is_file():
        raise UsbMetadataError(f"missing artifact {elf_path}")
    elf = parse_elf(elf_path)
    bin_data = None
    if bin_path.is_file():
        bin_data = bin_path.read_bytes()
    elif bin_required:
        raise UsbMetadataError(f"missing artifact {bin_path}")

    has_raw = keymap == "via"
    endpoint_count = 2 if has_raw else 1
    lut_expected_size = 2 if has_raw else 1
    findings = []

    def finding(code, passed, message):
        findings.append({"code": code, "passed": bool(passed), "message": message})

    def read_u8(data, offset):
        return data[offset]

    def read_u16(data, offset):
        return struct.unpack_from("<H", data, offset)[0]

    def read_u32(data, offset):
        return struct.unpack_from("<I", data, offset)[0]

    def check_buffer_object(addr):
        matches = [s for s in elf["symbols"]
                   if s["type"] == STT_OBJECT and s["value"] == addr
                   and s["file"] == "usb_endpoints.c"]
        if len(matches) != 1:
            return False, None
        sym = matches[0]
        sec = section_containing(elf, sym["value"], sym["size"])
        ok = (sym["size"] == EXPECTED_BUFFER_OBJECT_SIZE and is_writable_ram(sec)
              and in_ram_region(sym["value"], sym["size"], regions))
        return ok, {
            "symbol": sym["name"], "addr": sym["value"], "size": sym["size"],
            "section": sec["name"] if sec else None, "writable": ok,
            "expected_size": EXPECTED_BUFFER_OBJECT_SIZE,
        }

    def check_endpoint_fields(cfg, index, expected, direction):
        prefix = f"endpoint_{direction}"
        label = f"{keymap} {direction.upper()}[{index}] {expected['role']} endpoint {cfg['ep']}"

        def check_fields(code, **fields):
            details = "; ".join(f"{field} observed {cfg[field]}, expected {value}"
                                for field, value in fields.items())
            finding(f"{prefix}_{code}", all(cfg[field] == value for field, value in fields.items()),
                    f"{label} {details}")

        check_fields("packet_size", in_maxsize=EXPECTED_EPSIZE if direction == "in" else 0,
                     out_maxsize=EXPECTED_EPSIZE if direction == "out" else 0)
        check_fields("queue_buffer_size", buffer_size=EXPECTED_EPSIZE)
        check_fields("queue_depth", buffer_capacity=EXPECTED_BUFFER_CAPACITY)
        callback_field = f"{direction}_cb"
        callback = "usb_endpoint_in_tx_complete_cb" if direction == "in" else "usb_endpoint_out_rx_complete_cb"
        check_fields("identity_and_callback", ep=expected["ep"], ep_mode=USB_EP_MODE_TYPE_INTR,
                     **{callback_field: callback})

        buffer = cfg["buffer"] or {}
        finding(f"{prefix}_queue_storage", cfg["buffer_ok"],
                f"{label} queue backing storage observed {buffer.get('size')} B in "
                f"{buffer.get('section')}, expected {EXPECTED_BUFFER_OBJECT_SIZE} B in writable RAM")

    # --- Interface LUT -----------------------------------------------------
    lut_matches = global_object(elf, "usb_endpoint_interface_lut")
    lut = None
    lut_bytes = b""
    if len(lut_matches) != 1:
        finding("interface_lut_present", False,
                f"expected one usb_endpoint_interface_lut object, found {len(lut_matches)}")
    else:
        lut = lut_matches[0]
        lut_bytes = symbol_bytes(elf, lut)
        ok_size = lut["size"] == lut_expected_size
        ok_placement, lut_sec, placement_detail = is_flash_readonly(
            elf, lut["value"], lut["size"], regions)
        bin_ok = (bin_data is not None
                  and bin_bytes_for(elf, bin_data, lut["value"], lut["size"]) == lut_bytes)
        finding("interface_lut_size", ok_size,
                f"LUT size {lut['size']} B (expected {lut_expected_size} B)")
        finding("interface_lut_readonly_flash", ok_placement,
                f"LUT at {lut['value']:#010x} in {lut_sec['name'] if lut_sec else '?'}; "
                f"flash={placement_detail['in_flash']}, readonly={placement_detail['readonly']}, "
                f"no_ram_relocation={placement_detail['no_ram_relocation']}")
        if bin_data is not None:
            finding("interface_lut_bin_matches_elf", bin_ok,
                    "LUT bytes in BIN match ELF" if bin_ok else "LUT BIN mismatch")

    # --- Endpoint table ----------------------------------------------------
    ep_matches = global_object(elf, "usb_endpoints_in")
    ep_array = None
    ep_bytes = b""
    if len(ep_matches) != 1:
        raise UsbMetadataError(f"{keymap}: expected one usb_endpoints_in object, found {len(ep_matches)}")
    ep_array = ep_matches[0]
    # Select the IN layout from the checked artifact stride. Only the two
    # verified Arm layouts are accepted; an unknown or inconsistent stride is a
    # clear error rather than a misparse.
    if endpoint_count <= 0 or ep_array["size"] % endpoint_count != 0:
        raise UsbMetadataError(
            f"{keymap}: usb_endpoints_in size {ep_array['size']} B is not a whole "
            f"multiple of {endpoint_count} endpoint(s)")
    in_stride = ep_array["size"] // endpoint_count
    in_layout = ENDPOINT_IN_LAYOUTS.get(in_stride)
    if in_layout is None:
        raise UsbMetadataError(
            f"{keymap}: unknown usb_endpoint_in_t stride {in_stride} B; verified "
            f"layouts are {sorted(ENDPOINT_IN_LAYOUTS)} B (pre-S02 144 / S02-tracked 148)")
    ep_expected_size = in_layout["stride"] * endpoint_count
    ok_ep_size = ep_array["size"] == ep_expected_size
    ep_sec = section_containing(elf, ep_array["value"], ep_array["size"])
    ep_writable = is_writable_ram(ep_sec) and in_ram_region(ep_array["value"], ep_array["size"], regions)
    finding("endpoint_array_size", ok_ep_size,
            f"usb_endpoints_in {ep_array['size']} B ({endpoint_count} x {in_layout['stride']} B, "
            f"{in_layout['name']} layout, report_storage at {in_layout['report_storage']})")
    finding("endpoint_storage_writable_ram", ep_writable,
            f"usb_endpoints_in in {ep_sec['name'] if ep_sec else '?'} "
            f"(writable RAM={ep_writable})")
    ep_bytes = symbol_bytes(elf, ep_array)
    if bin_data is not None:
        ep_bin_ok = bin_bytes_for(elf, bin_data, ep_array["value"], ep_array["size"]) == ep_bytes
        finding("endpoint_array_bin_matches_elf", ep_bin_ok,
                "usb_endpoints_in bytes in BIN match ELF" if ep_bin_ok else "usb_endpoints_in BIN mismatch")

    report_layout = None
    report_layout_consistent = True
    report_expected_layout = REPORT_LAYOUTS.get(expected_capacity)
    endpoints = []
    for index in range(endpoint_count):
        entry = ep_bytes[index * in_stride:(index + 1) * in_stride]
        if len(entry) != in_stride:
            raise UsbMetadataError(f"{keymap}: truncated endpoint entry {index}")
        descriptor_addr = read_u32(entry, in_layout["report_storage"])
        descriptor_sym = object_at(elf, descriptor_addr, "usb_endpoints.c", DESCRIPTOR_SIZE)
        buffer_ptr = read_u32(entry, ENDPOINT_IN_OFFSETS["buffer"])
        buffer_size = read_u32(entry, ENDPOINT_IN_OFFSETS["buffer_size"])
        buffer_capacity = read_u32(entry, ENDPOINT_IN_OFFSETS["buffer_capacity"])
        in_maxsize = read_u16(entry, ENDPOINT_IN_OFFSETS["in_maxsize"])
        out_maxsize = read_u16(entry, ENDPOINT_IN_OFFSETS["out_maxsize"])
        buffer_ok, buffer_info = check_buffer_object(buffer_ptr)
        endpoint_info = {
            "index": index,
            "entry_addr": ep_array["value"] + index * in_stride,
            "report_storage_addr": descriptor_addr,
            "descriptor": None,
            "config": {
                "ep_mode": read_u32(entry, ENDPOINT_IN_OFFSETS["ep_mode"]),
                "in_cb": function_at(elf, read_u32(entry, ENDPOINT_IN_OFFSETS["in_cb"])),
                "out_cb": function_at(elf, read_u32(entry, ENDPOINT_IN_OFFSETS["out_cb"])),
                "in_maxsize": in_maxsize,
                "out_maxsize": out_maxsize,
                "ep": read_u8(entry, ENDPOINT_IN_OFFSETS["ep"]),
                "buffer_capacity": buffer_capacity,
                "buffer_size": buffer_size,
                "buffer": buffer_info,
                "buffer_ok": buffer_ok,
            },
        }
        endpoints.append(endpoint_info)
        if descriptor_sym is None:
            finding("storage_descriptor_present", False,
                    f"endpoint {index} report_storage {descriptor_addr:#010x} "
                    f"does not target a {DESCRIPTOR_SIZE}-byte usb_endpoints.c descriptor")
            continue
        desc_bytes = symbol_bytes(elf, descriptor_sym)
        fields = struct.unpack("<7I", desc_bytes)
        desc_ok, desc_sec, desc_detail = is_flash_readonly(
            elf, descriptor_sym["value"], descriptor_sym["size"], regions)
        bin_desc_ok = (bin_data is not None
                       and bin_bytes_for(elf, bin_data, descriptor_sym["value"],
                                         descriptor_sym["size"]) == desc_bytes)
        finding("storage_descriptor_readonly_flash", desc_ok,
                f"descriptor {descriptor_sym['name']} at {descriptor_sym['value']:#010x} "
                f"in {desc_sec['name'] if desc_sec else '?'}; "
                f"flash={desc_detail['in_flash']}, readonly={desc_detail['readonly']}, "
                f"no_ram_relocation={desc_detail['no_ram_relocation']}")
        if bin_data is not None:
            finding("storage_descriptor_bin_matches_elf", bin_desc_ok,
                    f"descriptor {descriptor_sym['name']} bytes in BIN "
                    f"{'match' if bin_desc_ok else 'differ from'} ELF")

        reports_addr = fields[0]
        callback_ptrs = fields[1:]
        callbacks = {}
        for field_name, ptr in zip(DESCRIPTOR_CALLBACK_FIELDS, callback_ptrs):
            callbacks[field_name] = function_at(elf, ptr)
        role = None
        if callbacks == SHARED_CALLBACKS:
            role = "shared"
        elif callbacks == RAW_CALLBACKS:
            role = "raw"
        finding("storage_descriptor_callbacks", role is not None,
                f"descriptor {descriptor_sym['name']} callbacks: "
                + ", ".join(f"{k}={v}" for k, v in callbacks.items())
                + f" (role={role or 'unexpected'})")

        reports_sym = object_at(elf, reports_addr, "usb_endpoints.c")
        expected_count = (SHARED_REPORT_ENTRIES if role == "shared"
                          else RAW_REPORT_ENTRIES if role == "raw" else None)
        if reports_sym is None:
            finding("report_pointer_array_present", False,
                    f"descriptor {descriptor_sym['name']} reports pointer {reports_addr:#010x} "
                    f"does not target a usb_endpoints.c object")
            endpoint_info["descriptor"] = {
                "symbol": descriptor_sym["name"], "addr": descriptor_sym["value"],
                "size": descriptor_sym["size"], "section": desc_sec["name"] if desc_sec else None,
                "role": role, "callbacks": callbacks, "reports_addr": reports_addr,
            }
            continue
        expected_array_size = expected_count * 4 if expected_count is not None else reports_sym["size"]
        array_size_ok = reports_sym["size"] == expected_array_size
        finding("report_pointer_array_size", array_size_ok,
                f"reports array {reports_sym['name']} size {reports_sym['size']} B "
                f"(expected {expected_array_size} B for role {role})")
        array_ok, array_sec, array_detail = is_flash_readonly(
            elf, reports_sym["value"], reports_sym["size"], regions)
        array_bytes = symbol_bytes(elf, reports_sym)
        bin_array_ok = (bin_data is not None
                        and bin_bytes_for(elf, bin_data, reports_sym["value"],
                                          reports_sym["size"]) == array_bytes)
        finding("report_pointer_array_readonly_flash", array_ok,
                f"reports array {reports_sym['name']} at {reports_sym['value']:#010x} "
                f"in {array_sec['name'] if array_sec else '?'}; "
                f"flash={array_detail['in_flash']}, readonly={array_detail['readonly']}, "
                f"no_ram_relocation={array_detail['no_ram_relocation']}")
        if bin_data is not None:
            finding("report_pointer_array_bin_matches_elf", bin_array_ok,
                    f"reports array {reports_sym['name']} bytes in BIN "
                    f"{'match' if bin_array_ok else 'differ from'} ELF")

        pointers = []
        if len(array_bytes) % 4 == 0:
            pointers = list(struct.unpack(f"<{len(array_bytes) // 4}I", array_bytes))
        expected_map = (EXPECTED_SHARED_REPORTS if role == "shared"
                        else EXPECTED_RAW_REPORTS if role == "raw" else {})
        entries = []
        seen_pointers = {}
        for slot, ptr in enumerate(pointers):
            if ptr == 0:
                entries.append({"slot": slot, "report": None})
                if slot in expected_map:
                    finding("report_id_mapping", False,
                            f"{role} slot {slot} is NULL; expected report ID {expected_map[slot][0]}")
                continue
            report_sym = report_object_at(elf, ptr)
            if report_sym is None:
                expected_size = report_expected_layout["object_size"] if report_expected_layout else 44
                finding("report_object_present", False,
                        f"{role} slot {slot} pointer {ptr:#010x} does not target "
                        f"a {expected_size}-byte usb_endpoints.c report object")
                entries.append({"slot": slot, "report": None})
                continue
            layout = REPORT_SIZE_TO_LAYOUT[report_sym["size"]]
            if report_layout is None:
                report_layout = layout
            elif report_layout["capacity"] != layout["capacity"]:
                report_layout_consistent = False
                finding("report_layout_consistent", False,
                        f"{role} slot {slot} report size {report_sym['size']} B differs from "
                        f"earlier {report_layout['object_size']} B report layout")
            report_bytes = symbol_bytes(elf, report_sym)
            report_sec = section_containing(elf, report_sym["value"], report_sym["size"])
            report_writable = is_writable_ram(report_sec) and in_ram_region(
                report_sym["value"], report_sym["size"], regions)
            expected_entry = expected_map.get(slot)
            id_ok = length_ok = bytes_ok = False
            if expected_entry is not None:
                rid, length, kind = expected_entry
                expected_bytes = expected_report_bytes(rid, length, layout)
                id_offset = layout["id_offset"]
                length_offset = layout["length_offset"]
                id_ok = len(report_bytes) > id_offset and report_bytes[id_offset] == rid
                length_ok = (len(report_bytes) == layout["object_size"]
                             and read_u32(report_bytes, length_offset) == length)
                bytes_ok = report_bytes == expected_bytes
            finding("report_object_writable_ram", report_writable,
                    f"{role} slot {slot} report {report_sym['name']} at "
                    f"{report_sym['value']:#010x} in {report_sec['name'] if report_sec else '?'} "
                    f"(writable RAM={report_writable})")
            observed_id = report_bytes[layout["id_offset"]] if len(report_bytes) > layout["id_offset"] else "?"
            observed_length = (read_u32(report_bytes, layout["length_offset"])
                               if len(report_bytes) >= layout["object_size"] else "?")
            finding("report_id_length_bytes", id_ok and length_ok and bytes_ok,
                    f"{role} slot {slot} report ID {observed_id} "
                    f"length {observed_length} "
                    f"size {report_sym['size']} B; expected "
                    f"{expected_entry if expected_entry else 'no entry'}")
            if report_sym["value"] in seen_pointers:
                finding("distinct_report_objects", False,
                        f"{role} slots {seen_pointers[report_sym['value']]} and {slot} "
                        f"share report object {report_sym['name']} at {report_sym['value']:#010x}")
            else:
                seen_pointers[report_sym["value"]] = slot
            entries.append({
                "slot": slot,
                "report": {
                    "symbol": report_sym["name"], "addr": report_sym["value"],
                    "size": report_sym["size"],
                    "section": report_sec["name"] if report_sec else None,
                    "writable": report_writable,
                    "report_id": observed_id,
                    "length": observed_length,
                    "expected_bytes_match": bytes_ok,
                    "bytes": report_bytes,
                },
            })
        # Expected map slots must all have been present.
        if role is not None:
            missing = [slot for slot in expected_map if slot >= len(pointers) or pointers[slot] == 0]
            if missing:
                finding("report_id_mapping", False,
                        f"{role} missing report slots {sorted(missing)}")
        endpoint_info["descriptor"] = {
            "symbol": descriptor_sym["name"], "addr": descriptor_sym["value"],
            "size": descriptor_sym["size"],
            "section": desc_sec["name"] if desc_sec else None,
            "writable": bool(desc_sec and (desc_sec["flags"] & SHF_WRITE)),
            "role": role, "callbacks": callbacks,
            "reports_addr": reports_addr,
            "reports_symbol": reports_sym["name"],
            "reports_size": reports_sym["size"],
            "reports_section": array_sec["name"] if array_sec else None,
            "entries": entries,
        }

    # Endpoint role placement and interface mapping.
    for index, info in enumerate(endpoints):
        desc = info.get("descriptor")
        expected_role = "shared" if index == 0 else ("raw" if index == 1 and has_raw else None)
        got_role = desc.get("role") if desc else None
        finding("endpoint_role", got_role == expected_role,
                f"endpoint {index} role {got_role} (expected {expected_role})")
    if endpoints and len(endpoints) == endpoint_count and lut is not None:
        lut_values = list(lut_bytes)
        roles = [e.get("descriptor", {}).get("role") if e.get("descriptor") else None
                 for e in endpoints]
        map_ok = len(lut_values) == lut_expected_size
        details = []
        for interface, ep_index in enumerate(lut_values):
            expected_role = "shared" if interface == 0 else ("raw" if interface == 1 else None)
            role = roles[ep_index] if 0 <= ep_index < len(roles) else None
            details.append(f"if{interface}->ep{ep_index}({role})")
            if expected_role is None or role != expected_role:
                map_ok = False
        expected_values = [0, 1] if has_raw else [0]
        if lut_values != expected_values:
            map_ok = False
        finding("interface_to_endpoint_mapping", map_ok,
                "LUT " + ", ".join(details) + f"; bytes={lut_values} (expected {expected_values})")

    for index, expected in enumerate(ENDPOINT_EXPECTATIONS[keymap]["in"]):
        check_endpoint_fields(endpoints[index]["config"], index, expected, "in")

    expected_out = ENDPOINT_EXPECTATIONS[keymap]["out"]
    out_matches = global_object(elf, "usb_endpoints_out")
    out_array = None
    out_entries = []
    if expected_out:
        if len(out_matches) != 1:
            finding("endpoint_out_array_present", False,
                    f"expected one usb_endpoints_out object, found {len(out_matches)}")
        else:
            out_array = out_matches[0]
            out_expected_size = ENDPOINT_OUT_SIZE * len(expected_out)
            finding("endpoint_out_array_size", out_array["size"] == out_expected_size,
                    f"usb_endpoints_out {out_array['size']} B "
                    f"(expected {len(expected_out)} x {ENDPOINT_OUT_SIZE} B = {out_expected_size} B)")
            out_sec = section_containing(elf, out_array["value"], out_array["size"])
            out_writable = is_writable_ram(out_sec) and in_ram_region(
                out_array["value"], out_array["size"], regions)
            finding("endpoint_out_storage_writable_ram", out_writable,
                    f"usb_endpoints_out in {out_sec['name'] if out_sec else '?'} "
                    f"(writable RAM={out_writable})")
            out_bytes = symbol_bytes(elf, out_array)
            if bin_data is not None:
                out_bin_ok = (bin_bytes_for(elf, bin_data, out_array["value"], out_array["size"])
                              == out_bytes)
                finding("endpoint_out_bin_matches_elf", out_bin_ok,
                        "usb_endpoints_out bytes in BIN match ELF"
                        if out_bin_ok else "usb_endpoints_out BIN mismatch")
            for index in range(len(expected_out)):
                entry = out_bytes[index * ENDPOINT_OUT_SIZE:(index + 1) * ENDPOINT_OUT_SIZE]
                if len(entry) != ENDPOINT_OUT_SIZE:
                    finding("endpoint_out_array_size", False, "truncated OUT endpoint entry")
                    break
                buffer_ptr = read_u32(entry, ENDPOINT_OUT_OFFSETS["buffer"])
                buffer_size = read_u32(entry, ENDPOINT_OUT_OFFSETS["buffer_size"])
                buffer_capacity = read_u32(entry, ENDPOINT_OUT_OFFSETS["buffer_capacity"])
                buffer_ok, buffer_info = check_buffer_object(buffer_ptr)
                cfg = {
                    "ep_mode": read_u32(entry, ENDPOINT_OUT_OFFSETS["ep_mode"]),
                    "out_cb": function_at(elf, read_u32(entry, ENDPOINT_OUT_OFFSETS["out_cb"])),
                    "in_maxsize": read_u16(entry, ENDPOINT_OUT_OFFSETS["in_maxsize"]),
                    "out_maxsize": read_u16(entry, ENDPOINT_OUT_OFFSETS["out_maxsize"]),
                    "ep": read_u8(entry, ENDPOINT_OUT_OFFSETS["ep"]),
                    "buffer_capacity": buffer_capacity,
                    "buffer_size": buffer_size,
                    "buffer": buffer_info,
                    "buffer_ok": buffer_ok,
                }
                out_entries.append({"index": index, "config": cfg})
                check_endpoint_fields(cfg, index, expected_out[index], "out")
    elif out_matches:
        finding("endpoint_out_array_size", False,
                f"unexpected usb_endpoints_out object of {out_matches[0]['size']} B")

    # Report layout and capacity.
    if report_expected_layout is not None:
        capacity_ok = (report_layout is not None
                       and report_layout["capacity"] == expected_capacity)
        capacity_message = (
            f"report layout capacity {report_layout['capacity'] if report_layout else None} B "
            f"(expected {expected_capacity} B, {report_expected_layout['object_size']} B object, "
            f"length offset {report_expected_layout['length_offset']})")
    else:
        capacity_ok = report_layout is not None and report_layout_consistent
        capacity_message = (
            f"reference report layout capacity "
            f"{report_layout['capacity'] if report_layout else None} B")
    finding("report_data_capacity", capacity_ok and report_layout_consistent, capacity_message)
    if report_layout is None:
        report_layout = report_expected_layout or REPORT_LAYOUTS[EXPECTED_DATA_CAPACITY]
    report_size = report_layout["object_size"]

    # --- Scratch reports and classification of usb_endpoints.c objects ----
    scratch_candidates = [
        s for s in obj_symbols(elf, "usb_report_handling.c")
        if s["size"] in REPORT_SIZE_TO_LAYOUT
    ]
    scratch_reports = [s for s in scratch_candidates if s["size"] == report_size]
    scratch_info = []
    scratch_bad = []
    for sym in scratch_candidates:
        sec = section_containing(elf, sym["value"], sym["size"])
        writable = is_writable_ram(sec) and in_ram_region(sym["value"], sym["size"], regions)
        scratch_info.append({
            "symbol": sym["name"], "addr": sym["value"], "size": sym["size"],
            "section": sec["name"] if sec else None, "writable": writable,
        })
        if not writable or sym["size"] != report_size:
            scratch_bad.append(sym["name"])
    scratch_ok = len(scratch_reports) == 2 and len(scratch_candidates) == 2 and not scratch_bad
    finding("scratch_reports_separate_writable", scratch_ok,
            f"found {len(scratch_candidates)} scratch report(s) in "
            f"usb_report_handling.c (expected two {report_size}-byte writable objects) "
            + (", ".join(f"{s['symbol']}@{s['addr']:#010x}({s['size']} B)"
                         for s in scratch_info) or "none")
            + (f"; bad: {scratch_bad}" if scratch_bad else ""))

    endpoint_objects = obj_symbols(elf, "usb_endpoints.c")
    metadata_symbols = []
    report_object_addrs = set()
    descriptor_addrs = set()
    array_addrs = set()
    for info in endpoints:
        desc = info.get("descriptor")
        if desc:
            descriptor_addrs.add(desc["addr"])
            array_addrs.add(desc["reports_addr"])
            for entry in desc.get("entries", []):
                if entry.get("report"):
                    report_object_addrs.add(entry["report"]["addr"])
    for sym in endpoint_objects:
        if sym["size"] == DESCRIPTOR_SIZE:
            role = next((i["descriptor"]["role"] for i in endpoints
                         if i.get("descriptor") and i["descriptor"]["addr"] == sym["value"]), None)
            metadata_symbols.append({"role": f"{role or 'unknown'}_descriptor",
                                     "symbol": sym["name"], "addr": sym["value"],
                                     "size": sym["size"], "file": "usb_endpoints.c"})
        elif sym["size"] in (4, 36):
            role = None
            for info in endpoints:
                desc = info.get("descriptor")
                if desc and desc["reports_addr"] == sym["value"]:
                    role = f"{desc['role']}_report_pointer_array"
            metadata_symbols.append({"role": role or "unknown_report_pointer_array",
                                     "symbol": sym["name"], "addr": sym["value"],
                                     "size": sym["size"], "file": "usb_endpoints.c"})
        elif sym["size"] == report_size:
            sec = section_containing(elf, sym["value"], sym["size"])
            if not is_writable_ram(sec) or not in_ram_region(sym["value"], sym["size"], regions):
                finding("all_report_objects_writable", False,
                        f"usb_endpoints.c report object {sym['name']} at {sym['value']:#010x} "
                        f"is not in writable RAM")
            if sym["value"] not in report_object_addrs:
                finding("all_report_objects_referenced", False,
                        f"usb_endpoints.c report object {sym['name']} at {sym['value']:#010x} "
                        f"is not referenced by a report pointer array")
        else:
            sec = section_containing(elf, sym["value"], sym["size"])
            if not is_writable_ram(sec):
                finding("endpoint_support_objects_writable", False,
                        f"usb_endpoints.c object {sym['name']} ({sym['size']} B) "
                        f"in {sec['name'] if sec else '?'} is not writable")
    if lut is not None:
        metadata_symbols.append({"role": "interface_lut", "symbol": lut["name"],
                                 "addr": lut["value"], "size": lut["size"],
                                 "file": None})
    metadata_symbols.sort(key=lambda item: (item["addr"], item["symbol"]))

    # Verify every descriptor, array and LUT symbol is read-only flash and
    # carry role/section facts for reference deltas.
    for item in metadata_symbols:
        sec = section_containing(elf, item["addr"], item["size"])
        ok_ro, _sec, detail = is_flash_readonly(elf, item["addr"], item["size"], regions)
        item["section"] = sec["name"] if sec else None
        item["writable"] = bool(sec and (sec["flags"] & SHF_WRITE))
        item["readonly_flash"] = ok_ro
        item["bin_matches"] = (bin_data is not None and
                               bin_bytes_for(elf, bin_data, item["addr"], item["size"])
                               == read_bytes_at(elf, item["addr"], item["size"]))
        if not ok_ro:
            finding("metadata_candidate_readonly_flash", False,
                    f"{item['role']} {item['symbol']} at {item['addr']:#010x} "
                    f"in {item['section']} is not read-only flash "
                    f"(flash={detail['in_flash']}, readonly={detail['readonly']}, "
                    f"no_ram_relocation={detail['no_ram_relocation']})")
        if bin_data is not None and not item["bin_matches"]:
            finding("metadata_candidate_bin_matches_elf", False,
                    f"{item['role']} {item['symbol']} bytes in BIN differ from ELF")
    expected_metadata_count = 1 + 2 * endpoint_count  # LUT + descriptor + array per endpoint
    descriptor_count = len([i for i in metadata_symbols if "descriptor" in i["role"]])
    array_count = len([i for i in metadata_symbols if "pointer_array" in i["role"]])
    count_ok = (descriptor_count == endpoint_count and
                array_count == endpoint_count and
                len(metadata_symbols) == expected_metadata_count)
    finding("metadata_candidate_inventory", count_ok,
            f"{descriptor_count} descriptor(s), {array_count} report pointer array(s), "
            f"{len(metadata_symbols)} metadata object(s) total; expected "
            f"{endpoint_count} descriptor(s), {endpoint_count} array(s), "
            f"{expected_metadata_count} total")
    candidate_bytes = sum(i["size"] for i in metadata_symbols)
    expected_bytes = expected_candidate_bytes(has_raw)
    finding("metadata_candidate_bytes", candidate_bytes == expected_bytes,
            f"metadata candidate symbols total {candidate_bytes} B "
            f"(expected {expected_bytes} B)")
    # Descriptors, report pointer arrays (the _Alignas(4) compound literals) and
    # report objects stay 4-byte aligned; the enum LUT keeps its natural 1/2 B
    # alignment (it was never 4-aligned).
    aligned = all(i["addr"] % 4 == 0 for i in metadata_symbols
                  if i["role"] != "interface_lut")
    aligned = aligned and all(report["addr"] % 4 == 0
                              for info in endpoints
                              for entry in ((info.get("descriptor") or {}).get("entries") or [])
                              if entry.get("report") for report in [entry["report"]])
    finding("metadata_alignment", aligned,
            "all metadata descriptors, pointer arrays and report objects are 4-byte aligned"
            if aligned else "metadata or report object is not 4-byte aligned")
    same_metadata_placement = all(i["readonly_flash"] for i in metadata_symbols) and count_ok
    finding("all_metadata_readonly_flash", same_metadata_placement,
            f"all {len(metadata_symbols)} metadata objects are in read-only flash"
            if same_metadata_placement else
            "one or more metadata objects are not in read-only flash or the inventory is wrong")

    # Residual copies of moved metadata payloads in writable PROGBITS sections.
    residual = []
    for item in metadata_symbols:
        blob = read_bytes_at(elf, item["addr"], item["size"])
        if not blob or len(blob) < 4:
            continue
        for sec in elf["sections"]:
            if sec["type"] != SHT_PROGBITS or not (sec["flags"] & SHF_ALLOC):
                continue
            if not (sec["flags"] & SHF_WRITE) or sec["size"] == 0:
                continue
            data = elf["data"][sec["offset"]:sec["offset"] + sec["size"]]
            if blob in data:
                residual.append({"symbol": item["symbol"], "role": item["role"],
                                 "section": sec["name"]})
    finding("no_residual_writable_metadata_copy", not residual,
            "moved metadata payloads absent from writable sections"
            if not residual else f"found residual copies: {residual}")

    # Distinct report objects across all endpoints/arrays.
    all_report_objects = []
    for info in endpoints:
        desc = info.get("descriptor")
        if not desc:
            continue
        for entry in desc.get("entries", []):
            report = entry.get("report")
            if report:
                all_report_objects.append((info["index"], desc["role"], entry["slot"], report))
    seen = {}
    for ep_index, role, slot, report in all_report_objects:
        addr = report["addr"]
        if addr in seen:
            finding("distinct_report_objects", False,
                    f"report object {addr:#010x} shared between "
                    f"{seen[addr]} and endpoint {ep_index} {role} slot {slot}")
        seen[addr] = f"endpoint {ep_index} {role} slot {slot}"
    # Also ensure report objects never overlap scratch reports.
    for ep_index, role, slot, report in all_report_objects:
        for scratch in scratch_info:
            if report["addr"] == scratch["addr"]:
                finding("report_objects_separate_from_scratch", False,
                        f"metadata report {role} slot {slot} reuses scratch report "
                        f"{scratch['symbol']}")
    # Report objects for different report IDs must have distinct pointers and
    # distinct data arrays (the pointer check above plus address disjointness).
    for ep_index, role, slot, report in all_report_objects:
        if not report["expected_bytes_match"]:
            finding("report_initial_bytes", False,
                    f"report {role} slot {slot} initial bytes differ from expected")
            break
    else:
        if all_report_objects:
            finding("report_initial_bytes", True,
                    f"{len(all_report_objects)} report objects have expected initial bytes "
                    f"and {report_layout['capacity']} B data capacity")

    # --- USB descriptor bytes (for reference compare) ----------------------
    usb_descriptors = {}
    for name in USB_DESCRIPTOR_SYMBOLS:
        matches = [s for s in elf["symbols"]
                   if s["name"] == name and s["type"] == STT_OBJECT and s["size"] > 0]
        if len(matches) == 1:
            usb_descriptors[name] = symbol_bytes(elf, matches[0])

    # --- Section sizes and semantic graph ----------------------------------
    section_sizes = {}
    for name in (".text", ".rodata", ".data", ".bss", ".vectors"):
        sec = next((s for s in elf["sections"] if s["name"] == name), None)
        section_sizes[name] = sec["size"] if sec else None
    flash_image_bytes = len(bin_data) if bin_data is not None else None

    def normalize_report_entry(entry):
        report = entry.get("report")
        if report is None:
            return {"slot": entry["slot"], "report_id": None, "length": None,
                    "initial_data": None}
        layout = REPORT_SIZE_TO_LAYOUT[report["size"]]
        data = report["bytes"][REPORT_DATA_OFFSET:REPORT_DATA_OFFSET + layout["capacity"]]
        # The initial payload is report-ID byte plus zeros; compare a common
        # 32-byte prefix across 32/64 B layouts after verifying each layout
        # separately (report_id_length_bytes / report_initial_bytes).
        return {
            "slot": entry["slot"],
            "report_id": report["report_id"],
            "length": report["length"],
            "initial_data": data[:32].hex(),
        }

    semantic = {
        "has_raw": has_raw,
        "interface_lut": list(lut_bytes) if lut is not None else None,
        "endpoint_symbol_size": ep_array["size"],
        "endpoint_out_symbol_size": out_array["size"] if out_array is not None else None,
        "endpoint_in_stride": in_layout["stride"],
        "endpoint_in_layout": in_layout["name"],
        "endpoint_in_tracked": in_layout["tracked"],
        "endpoint_out_stride": ENDPOINT_OUT_SIZE if out_array is not None else None,
        "endpoint_count": endpoint_count,
        "endpoint_out_count": len(out_entries),
        "endpoint_roles": [
            (info.get("descriptor") or {}).get("role") for info in endpoints
        ],
        "endpoint_in_config": [
            {
                "role": (info.get("descriptor") or {}).get("role"),
                "ep_mode": info["config"]["ep_mode"],
                "in_cb": info["config"]["in_cb"],
                "in_maxsize": info["config"]["in_maxsize"],
                "out_maxsize": info["config"]["out_maxsize"],
                "ep": info["config"]["ep"],
                "buffer_capacity": info["config"]["buffer_capacity"],
                "buffer_size": info["config"]["buffer_size"],
                "buffer_symbol": (info["config"]["buffer"] or {}).get("symbol"),
                "buffer_bytes": (info["config"]["buffer"] or {}).get("size"),
            }
            for info in endpoints
        ],
        "endpoint_out_config": [
            {
                "ep_mode": entry["config"]["ep_mode"],
                "out_cb": entry["config"]["out_cb"],
                "in_maxsize": entry["config"]["in_maxsize"],
                "out_maxsize": entry["config"]["out_maxsize"],
                "ep": entry["config"]["ep"],
                "buffer_capacity": entry["config"]["buffer_capacity"],
                "buffer_size": entry["config"]["buffer_size"],
                "buffer_symbol": (entry["config"]["buffer"] or {}).get("symbol"),
                "buffer_bytes": (entry["config"]["buffer"] or {}).get("size"),
            }
            for entry in out_entries
        ],
        "descriptors": [
            {
                "role": (info.get("descriptor") or {}).get("role"),
                "callbacks": (info.get("descriptor") or {}).get("callbacks"),
                "reports_size": (info.get("descriptor") or {}).get("reports_size"),
                "entries": [
                    normalize_report_entry(entry)
                    for entry in ((info.get("descriptor") or {}).get("entries") or [])
                ],
            }
            for info in endpoints
        ],
        "scratch_reports": sorted(
            s["symbol"] for s in scratch_info
        ),
        "scratch_report_count": len(scratch_info),
    }

    facts = {
        "elf": str(elf_path),
        "bin": str(bin_path),
        "lut": {
            "symbol": "usb_endpoint_interface_lut",
            "addr": lut["value"] if lut else None,
            "size": lut["size"] if lut else None,
            "bytes": lut_bytes.hex() if lut else None,
            "section": (section_containing(elf, lut["value"], lut["size"])["name"]
                        if lut and section_containing(elf, lut["value"], lut["size"]) else None),
        } if lut else None,
        "endpoints_in": {
            "addr": ep_array["value"], "size": ep_array["size"],
            "section": ep_sec["name"] if ep_sec else None,
            "stride": in_layout["stride"],
            "layout": in_layout["name"],
            "tracked": in_layout["tracked"],
            "report_storage_offset": in_layout["report_storage"],
            "tx_epoch_offset": in_layout["tx_epoch"],
            "tx_completed_offset": in_layout["tx_completed"],
        },
        "endpoints_out": {
            "addr": out_array["value"] if out_array else None,
            "size": out_array["size"] if out_array else None,
            "stride": ENDPOINT_OUT_SIZE if out_array else None,
            "section": (section_containing(elf, out_array["value"], out_array["size"])["name"]
                        if out_array else None),
            "entries": out_entries,
        } if out_array else None,
        "report_layout": {
            "capacity": report_layout["capacity"],
            "object_size": report_layout["object_size"],
            "id_offset": report_layout["id_offset"],
            "length_offset": report_layout["length_offset"],
            "expected_capacity": expected_capacity,
        },
        "endpoints": [
            {
                "index": info["index"],
                "report_storage_addr": info["report_storage_addr"],
                "config": info["config"],
                "descriptor": ({
                    k: v for k, v in info["descriptor"].items()
                    if k not in ("entries",)
                } | {
                    "entries": [
                        {
                            "slot": entry["slot"],
                            "report": ({
                                k: v for k, v in entry["report"].items() if k != "bytes"
                            } if entry.get("report") else None),
                        }
                        for entry in info["descriptor"].get("entries", [])
                    ],
                }) if info.get("descriptor") else None,
            }
            for info in endpoints
        ],
        "metadata_symbols": [
            {k: v for k, v in item.items() if k != "bytes"} for item in metadata_symbols
        ],
        "scratch_reports": scratch_info,
        "section_sizes": section_sizes,
        "flash_image_bytes": flash_image_bytes,
        "candidate_bytes": sum(i["size"] for i in metadata_symbols),
        "expected_candidate_bytes": expected_candidate_bytes(has_raw),
        "semantic": semantic,
        "usb_descriptors": {k: v.hex() for k, v in usb_descriptors.items()},
        "_semantic_raw": semantic,
        "_usb_descriptor_bytes": usb_descriptors,
    }
    return facts, findings


def check_target(build_dir, keymap, regions, reference_dir=None,
                 expected_capacity=EXPECTED_DATA_CAPACITY):
    target = {"target": f"{snowfox_check.BOARD}:{keymap}", "passed": False}
    try:
        facts, findings = analyze_image(build_dir, keymap, regions,
                                        expected_capacity=expected_capacity)
    except UsbMetadataError as error:
        target["findings"] = [{"code": "missing-evidence", "passed": False, "message": str(error)}]
        return target

    if reference_dir is not None:
        try:
            ref_facts, _ref_findings = analyze_image(
                reference_dir, keymap, regions, expected_capacity=None)
        except UsbMetadataError as error:
            findings.append({"code": "reference-present", "passed": False,
                             "message": f"reference: {error}"})
            ref_facts = None
        if ref_facts is not None:
            cur_sem = facts["_semantic_raw"]
            ref_sem = ref_facts["_semantic_raw"]
            # The endpoint array size/stride is the intentional S02 tracked
            # delta; compare the logical graph with those keys normalized out
            # and validate the layout transition separately below.
            layout_keys = {"endpoint_symbol_size", "endpoint_out_symbol_size",
                           "endpoint_in_stride", "endpoint_in_layout",
                           "endpoint_in_tracked", "endpoint_out_stride"}
            cur_logical = {k: v for k, v in cur_sem.items() if k not in layout_keys}
            ref_logical = {k: v for k, v in ref_sem.items() if k not in layout_keys}
            same_sem = cur_logical == ref_logical
            findings.append({
                "code": "reference_semantic_graph",
                "passed": same_sem,
                "message": ("interface mapping, callbacks, logical report IDs/lengths/initial data, "
                            "scratch report count, endpoint roles and endpoint packet/queue fields "
                            + ("match reference" if same_sem else "DIFFER from reference")),
            })
            # USB descriptor bytes must stay unchanged.
            cur_desc = facts["_usb_descriptor_bytes"]
            ref_desc = ref_facts["_usb_descriptor_bytes"]
            desc_ok = True
            desc_detail = []
            for name in USB_DESCRIPTOR_SYMBOLS:
                if name in ref_desc:
                    if name not in cur_desc or cur_desc[name] != ref_desc[name]:
                        desc_ok = False
                        desc_detail.append(f"{name} DIFF")
                    else:
                        desc_detail.append(f"{name} OK({len(cur_desc[name])} B)")
            if ref_desc and not desc_ok:
                findings.append({
                    "code": "reference_usb_descriptor_bytes",
                    "passed": False,
                    "message": "USB descriptor differences: " + ", ".join(desc_detail),
                })
            elif ref_desc:
                findings.append({
                    "code": "reference_usb_descriptor_bytes",
                    "passed": True,
                    "message": f"{len(ref_desc)} USB descriptor blob(s) unchanged",
                })
            # Endpoint layout: counts must match, both IN strides must be
            # verified layouts, and the only allowed IN stride change is the
            # 4-byte S02 tracked delta. OUT is independent and must not change.
            cur_stride = cur_sem.get("endpoint_in_stride")
            ref_stride = ref_sem.get("endpoint_in_stride")
            stride_delta = (cur_stride - ref_stride
                            if cur_stride is not None and ref_stride is not None else None)
            ep_layout_ok = (
                cur_sem["endpoint_count"] == ref_sem["endpoint_count"]
                and cur_sem.get("endpoint_out_count") == ref_sem.get("endpoint_out_count")
                and cur_stride in ENDPOINT_IN_LAYOUTS
                and ref_stride in ENDPOINT_IN_LAYOUTS
                and stride_delta in (-4, 0, 4)
                and cur_sem.get("endpoint_out_symbol_size") == ref_sem.get("endpoint_out_symbol_size")
                and cur_sem.get("endpoint_out_stride") == ref_sem.get("endpoint_out_stride"))
            findings.append({
                "code": "reference_endpoint_sizes",
                "passed": ep_layout_ok,
                "message": f"usb_endpoints_in {cur_sem['endpoint_symbol_size']} B "
                           f"({cur_sem.get('endpoint_in_layout')}, stride {cur_stride}) vs reference "
                           f"{ref_sem['endpoint_symbol_size']} B ({ref_sem.get('endpoint_in_layout')}, "
                           f"stride {ref_stride}); stride delta {stride_delta} B/endpoint "
                           f"(allowed -4/0/+4 tracked); usb_endpoints_out "
                           f"{cur_sem.get('endpoint_out_symbol_size')} B vs reference "
                           f"{ref_sem.get('endpoint_out_symbol_size')} B (must be unchanged)",
            })
            # Placement delta facts: metadata symbols recovered from writable
            # sections when their role+size matches a reference writable entry.
            ref_by_role = {}
            for item in ref_facts["metadata_symbols"]:
                ref_by_role[(item["role"], item["size"])] = item
            recovered = 0
            deltas = []
            for item in facts["metadata_symbols"]:
                ref_item = ref_by_role.get((item["role"], item["size"]))
                if ref_item is None:
                    # Fall back to matching by size only (roles are stable here).
                    candidates = [r for r in ref_facts["metadata_symbols"]
                                  if r["size"] == item["size"]]
                    ref_item = candidates[0] if len(candidates) == 1 else None
                if ref_item is None:
                    continue
                delta_entry = {
                    "role": item["role"], "symbol": item["symbol"],
                    "size": item["size"],
                    "ref_addr": ref_item["addr"], "addr": item["addr"],
                    "ref_section": ref_item["section"], "section": item["section"],
                    "ref_writable": ref_item["writable"], "writable": item["writable"],
                }
                deltas.append(delta_entry)
                if ref_item["writable"] and not item["writable"]:
                    recovered += item["size"]
            target["reference"] = {
                "elf": ref_facts["elf"],
                "symbol_ram_bytes_recovered": recovered,
                "report_layout_current": facts["report_layout"],
                "report_layout_reference": ref_facts["report_layout"],
                "endpoint_layout_current": {
                    "stride": cur_sem.get("endpoint_in_stride"),
                    "layout": cur_sem.get("endpoint_in_layout"),
                    "tracked": cur_sem.get("endpoint_in_tracked"),
                    "out_stride": cur_sem.get("endpoint_out_stride"),
                },
                "endpoint_layout_reference": {
                    "stride": ref_sem.get("endpoint_in_stride"),
                    "layout": ref_sem.get("endpoint_in_layout"),
                    "tracked": ref_sem.get("endpoint_in_tracked"),
                    "out_stride": ref_sem.get("endpoint_out_stride"),
                },
                "metadata_deltas": deltas,
                "section_deltas": {
                    name: (None if facts["section_sizes"].get(name) is None
                           or ref_facts["section_sizes"].get(name) is None
                           else facts["section_sizes"][name] - ref_facts["section_sizes"][name])
                    for name in (".text", ".rodata", ".data", ".bss", ".vectors")
                },
                "flash_image_delta": (
                    None if facts["flash_image_bytes"] is None
                    or ref_facts["flash_image_bytes"] is None
                    else facts["flash_image_bytes"] - ref_facts["flash_image_bytes"]
                ),
            }

    facts.pop("_semantic_raw", None)
    facts.pop("_usb_descriptor_bytes", None)
    target["facts"] = facts
    target["findings"] = findings
    target["passed"] = all(f["passed"] for f in findings)
    return target


def parse_ld_regions(root):
    return snowfox_check.parse_ld_memory(root / snowfox_check.LDSCRIPT)


def run_check(build_dir, reference_dir=None, root=None):
    root = Path(root) if root else snowfox_check.repo_root()
    build_dir = Path(build_dir)
    reference_dir = Path(reference_dir) if reference_dir else None
    regions = parse_ld_regions(root)
    targets = [check_target(build_dir, keymap, regions, reference_dir)
               for keymap in TARGETS]
    return {
        "schema": 1,
        "build_dir": str(build_dir),
        "reference_build_dir": str(reference_dir) if reference_dir else None,
        "targets": targets,
        "status": "PASS" if all(t["passed"] for t in targets) else "FAIL",
    }


def print_report(results):
    print(f"Snowfox USB report metadata placement check — {results['build_dir']}")
    for target in results["targets"]:
        print(f"\n{target['target']}")
        facts = target.get("facts")
        if facts:
            lut = facts.get("lut")
            if lut:
                print(f"  usb_endpoint_interface_lut: {lut['addr']:#010x} {lut['size']} B "
                      f"in {lut['section']} bytes={lut['bytes']}")
            ep = facts["endpoints_in"]
            print(f"  usb_endpoints_in: {ep['addr']:#010x} {ep['size']} B in {ep['section']}")
            layout = facts.get("report_layout")
            if layout:
                print(f"  report layout: {layout['capacity']} B data, "
                      f"{layout['object_size']} B object, length offset {layout['length_offset']}")
            for item in facts["metadata_symbols"]:
                print(f"  metadata {item['role']}: {item['symbol']} at "
                      f"{item['addr']:#010x} {item['size']} B in {item['section']} "
                      f"(readonly_flash={item['readonly_flash']})")
        for finding in target["findings"]:
            print(f"  {'PASS' if finding['passed'] else 'FAIL'} {finding['code']}: "
                  f"{finding['message']}")
        ref = target.get("reference")
        if ref:
            print(f"  reference: {ref['elf']}; metadata symbol RAM bytes recovered: "
                  f"{ref['symbol_ram_bytes_recovered']}; section deltas: "
                  f"{ref['section_deltas']}; flash image delta: {ref['flash_image_delta']} B")
    print(f"\nresult: {results['status']}")


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default=".build/snowfox-check",
                        help="isolated build directory holding both target artifacts")
    parser.add_argument("--reference-build-dir", default=None,
                        help="pre-change build directory for semantic/byte comparison")
    parser.add_argument("--json", default=None, help="also write JSON results here")
    args = parser.parse_args(argv)
    try:
        results = run_check(args.build_dir, args.reference_build_dir)
    except (UsbMetadataError, snowfox_check.CheckError) as error:
        print(f"FAIL missing-evidence: {error}")
        return 1
    print_report(results)
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=2) + "\n")
        print(f"results: {args.json}")
    return 0 if results["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
