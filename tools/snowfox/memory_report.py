#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Repeatable map/ELF memory and diagnostic stack-usage report.

Reads the two Snowfox images produced by check.py (default and VIA), ranks
RAM and flash by symbol and subsystem, completes the linker RAM ledger, and
reconciles it with the versioned budget.  With --stack-dir it also reads the
.su files from a separate -fstack-usage diagnostic build, maps them to the
linked ELF functions, and reports static stack estimates, missing frame data,
recursion cycles and indirect-call sites.

The report is read-only: it never builds, flashes, writes the budget or
changes firmware.  Static stack estimates are not measured high-water marks.

Usage (from the repository root):

    python3 tools/snowfox/memory_report.py \
        --build-dir .build/snowfox-check \
        [--stack-dir .build/snowfox-stack] [--json report.json] [--top 25]
"""

import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check as snowfox_check  # noqa: E402

BOARD = "kemove/snowfox/v1_5"
TARGET_PREFIX = "kemove_snowfox_v1_5"
TARGETS = (("default", False), ("via", True))
FLASH_OUTPUTS = (".vectors", ".text", ".rodata", ".ARM.exidx", ".data")

# Manual frames for functions that -fstack-usage cannot instrument: libc/libgcc
# and assembly.  Each value is the maximum stack adjustment read from this
# toolchain's linked ELF (push/sub sp), not a measurement.  Functions absent
# from a target are ignored.  __port_switch is ChibiOS' context switch; the
# Cortex-M0 exception frame itself is 32 bytes on the active stack.
MANUAL_FRAMES = {
    "memset": 0,
    "memcpy": 8,
    "memmove": 8,
    "memcmp": 12,
    "strncmp": 12,
    "memchr": 0,
    "strcmp": 0,
    "strlen": 0,
    "__divsi3": 8,
    "__udivsi3": 8,
    "__aeabi_uidiv": 0,
    "__aeabi_uidivmod": 0,
    "__aeabi_idivmod": 0,
    "__aeabi_idiv0": 0,
    "__aeabi_uldivmod": 16,
    "__udivmoddi4": 48,
    "__clzdi2": 8,
    "__clzsi2": 0,
    "__muldi3": 28,
    "__aeabi_lmul": 28,
    "__gnu_thumb1_case_sqi": 4,
    "__gnu_thumb1_case_uqi": 4,
    "__gnu_thumb1_case_uhi": 8,
    "__port_switch": 36,
    "__port_switch_from_isr": 0,
    "__port_exit_from_isr": 0,
    "__port_thread_start": 0,
}

# Direct stack roots reported for the board's stressful paths.  A root is only
# reported when it exists in the linked image.
STACK_ROOTS = (
    "main",
    "keyboard_task",
    "housekeeping_task_kb",
    "raw_hid_task",
    "rgb_matrix_task",
    "bluetooth_task",
    "Vector98",
    "Vector94",
    "Vector78",
    "SysTick_Handler",
    "lighting_flush",
    "eeprom_write_block",
    "eeprom_driver_erase",
    "via_init_kb",
)

# Function-pointer calls that the disassembler cannot resolve.  Each edge is
# inferred from the source/config of this board and recorded in the JSON as
# analysis metadata.  Only names present in the image are applied.
INDIRECT_EDGES = (
    ("rgb_matrix_update_pwm_buffers", "lighting_flush", "rgb_matrix_driver.flush"),
    ("rgb_matrix_set_color", "lighting_set_color", "rgb_matrix_driver.set_color"),
    ("rgb_matrix_set_color_all", "lighting_set_all", "rgb_matrix_driver.set_color_all"),
    ("rgb_matrix_init", "lighting_init", "rgb_matrix_driver.init"),
    ("_usb_suspend", "usb_event_cb", "USBConfig.usb_event_cb"),
    ("_usb_wakeup", "usb_event_cb", "USBConfig.usb_event_cb"),
    ("_usb_reset", "usb_event_cb", "USBConfig.usb_event_cb"),
    ("Vector98", "_usb_ep0setup", "endpoint0 setup_cb"),
    ("Vector98", "_usb_ep0in", "endpoint in_cb"),
    ("Vector98", "_usb_ep0out", "endpoint out_cb"),
    ("Vector98", "usb_endpoint_in_tx_complete_cb", "endpoint in_cb"),
    ("Vector98", "usb_endpoint_out_rx_complete_cb", "endpoint out_cb"),
    ("_usb_ep0setup", "usb_requests_hook_cb", "USBConfig.requests_hook_cb"),
    ("_usb_ep0setup", "usb_get_descriptor_cb", "USBConfig.get_descriptor_cb"),
    ("usb_requests_hook_cb", "usb_get_descriptor_cb", "USBConfig.get_descriptor_cb"),
    ("usb_get_report_cb", "usb_shared_get_report", "report_storage->get_report"),
    ("usb_get_report_cb", "usb_get_report", "report_storage->get_report"),
    ("usb_get_idle_cb", "usb_shared_get_idle_rate", "report_storage->get_idle"),
    ("usb_get_idle_cb", "usb_get_idle_rate", "report_storage->get_idle"),
    ("usb_set_idle_cb", "usb_shared_set_idle_rate", "report_storage->set_idle"),
    ("usb_set_idle_cb", "usb_set_idle_rate", "report_storage->set_idle"),
    ("usb_endpoint_in_tx_complete_cb", "usb_shared_set_report", "report_storage->set_report"),
    ("usb_endpoint_in_tx_complete_cb", "usb_set_report", "report_storage->set_report"),
    ("_usb_ep0out", "set_led_transfer_cb", "ep0 end callback"),
    ("usb_idle_task", "usb_shared_get_report", "report_storage->get_report"),
    ("usb_idle_task", "usb_get_report", "report_storage->get_report"),
    ("host_keyboard_send", "send_keyboard", "chibios_driver.send_keyboard"),
    ("host_keyboard_send", "bluetooth_send_keyboard", "bt_driver.send_keyboard"),
    ("host_nkro_send", "send_nkro", "chibios_driver.send_nkro"),
    ("host_nkro_send", "bluetooth_send_nkro", "bt_driver.send_nkro"),
    ("host_keyboard_leds", "usb_device_state_get_leds", "chibios_driver.keyboard_leds"),
    ("host_system_send", "send_extra", "chibios_driver.send_extra"),
    ("host_system_send", "bluetooth_send_system", "bt_driver.send_extra"),
    ("host_consumer_send", "send_extra", "chibios_driver.send_extra"),
    ("host_consumer_send", "bluetooth_send_consumer", "bt_driver.send_extra"),
    ("host_raw_hid_send", "send_raw_hid", "chibios_driver.send_raw_hid"),
    ("host_raw_hid_send", "bluetooth_send_raw_hid", "bt_driver.send_raw_hid"),
    ("send_keyboard_report", "send_nkro_report", "NKRO host path"),
)

HEADER_RE = re.compile(
    r"^(\.[\w.]+)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)"
    r"(?:\s+load address 0x([0-9a-fA-F]+))?")
INPUT_SAME_LINE_RE = re.compile(
    r"^ (\.\S+|COMMON)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)(?:\s+(\S.*))?$")
INPUT_NAME_RE = re.compile(r"^ (\.\S+)\s*$")
ADDR_SIZE_OBJ_RE = re.compile(
    r"^\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)(?:\s+(\S.*))?$")
FILL_RE = re.compile(r"^ \*fill\*\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)")


class ReportError(Exception):
    pass


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def parse_map_details(map_path):
    """Parse input sections, fills and output-section load addresses."""
    lines = Path(map_path).read_text(errors="replace").splitlines()
    try:
        start = next(i for i, line in enumerate(lines)
                     if line.startswith("Linker script and memory map"))
    except StopIteration as error:
        raise ReportError(f"no memory map marker in {map_path}") from error
    current_out = None
    sections = {}
    entries = []
    fills = []
    i = start
    while i < len(lines):
        line = lines[i]
        i += 1
        match = HEADER_RE.match(line)
        if match:
            name, addr, size, lma = match.groups()
            sections[name] = {"addr": int(addr, 16), "bytes": int(size, 16),
                              "lma": int(lma, 16) if lma else int(addr, 16)}
            current_out = name
            continue
        if current_out is None:
            continue
        match = INPUT_SAME_LINE_RE.match(line)
        if match:
            sec, addr, size, obj = match.groups()
            entries.append({"out": current_out, "sec": sec,
                            "addr": int(addr, 16), "size": int(size, 16),
                            "obj": (obj or "").strip()})
            continue
        match = INPUT_NAME_RE.match(line)
        if match and i < len(lines):
            match2 = ADDR_SIZE_OBJ_RE.match(lines[i])
            if match2:
                addr, size, obj = match2.groups()
                i += 1
                entries.append({"out": current_out, "sec": match.group(1),
                                "addr": int(addr, 16), "size": int(size, 16),
                                "obj": (obj or "").strip()})
                continue
        match = FILL_RE.match(line)
        if match:
            fills.append({"out": current_out, "addr": int(match.group(1), 16),
                          "size": int(match.group(2), 16)})
    return {"sections": sections, "entries": entries, "fills": fills}


def readelf_sections(toolchain, elf):
    out = snowfox_check.run(
        [str(toolchain["arm_bin"] / "arm-none-eabi-readelf"), "-SW", str(elf)],
        env=snowfox_check.build_env(toolchain, None))[1]
    sections = {}
    order = {}
    for line in out.splitlines():
        match = re.match(r"^\s*\[\s*(\d+)\]\s+(.*)$", line)
        if not match:
            continue
        idx = int(match.group(1))
        fields = match.group(2).split()
        if len(fields) < 6:
            continue
        name, typ = fields[0], fields[1]
        try:
            addr, off, size = int(fields[2], 16), int(fields[3], 16), int(fields[4], 16)
        except ValueError:
            continue
        flags = fields[6] if len(fields) > 6 else ""
        info = {"index": idx, "name": name, "type": typ, "addr": addr,
                "offset": off, "bytes": size, "flags": flags}
        sections[name] = info
        order[idx] = name
    return sections, order


def readelf_symbols(toolchain, elf, index_names):
    out = snowfox_check.run(
        [str(toolchain["arm_bin"] / "arm-none-eabi-readelf"), "-sW", str(elf)],
        env=snowfox_check.build_env(toolchain, None))[1]
    symbols = []
    in_symbols = False
    for line in out.splitlines():
        if line.startswith("Symbol table"):
            in_symbols = True
            continue
        if not in_symbols:
            continue
        match = re.match(
            r"\s*\d+:\s+([0-9a-fA-F]+)\s+(\d+)\s+(\w+)\s+(\w+)\s+(\S+)\s+(\S+)\s*(.*)$",
            line)
        if not match:
            continue
        value, size, typ, bind, _vis, ndx, name = match.groups()
        if typ not in ("FUNC", "OBJECT"):
            continue
        if not name.strip():
            continue
        raw = int(value, 16)
        section = index_names.get(int(ndx), "") if ndx.isdigit() else ""
        symbols.append({
            "name": name.strip(), "type": typ, "bind": bind,
            "addr": (raw & ~1) if typ == "FUNC" else raw,
            "raw_addr": raw, "size": int(size), "section": section,
            "ndx": ndx,
        })
    return symbols


def short_obj(obj, keymap):
    """Canonical object path (strip the build/object prefix, including nested
    generated-source build directories)."""
    marker = f"obj_kemove_snowfox_v1_5_{keymap}/"
    matches = list(re.finditer(re.escape(marker), obj))
    if matches:
        return obj[matches[-1].end():]
    return obj


def classify_subsystem(obj):
    obj = obj.replace("\\", "/")
    markers = list(re.finditer(r"obj_kemove_snowfox_v1_5_(?:default|via)/", obj))
    if markers:
        obj = obj[markers[-1].end():]
    while obj.startswith("./"):
        obj = obj[2:]
    base = obj.rsplit("/", 1)[-1]
    if ".a(" in obj or "/lib/gcc/" in obj or "arm-none-eabi/lib" in obj:
        return "libc/libgcc"
    if "keyboards/kemove/snowfox/v1_5/" in obj:
        return "board:" + base.removesuffix(".o")
    board_files = {"radio.o", "battery.o", "profiles.o", "sled1734x.o",
                   "indicators.o", "via_board.o", "eeprom.o", "matrix.o"}
    if base in board_files:
        return "board:" + base.removesuffix(".o")
    if base == "default_keyboard.o":
        return "board:keymap_led_config"
    if obj.startswith("quantum/logging/") or obj.startswith("lib/printf/"):
        return "logging/printf"
    if (obj.startswith("quantum/rgb_matrix/") or obj.startswith("quantum/color")
            or obj.startswith("quantum/led_tables") or obj.startswith("lib/lib8tion")):
        return "QMK RGB/color"
    if (obj.startswith("quantum/nvm/") or obj.startswith("quantum/via")
            or obj.startswith("quantum/raw_hid") or obj.startswith("quantum/dynamic_keymap")):
        return "QMK VIA/NVM"
    if obj.startswith("quantum/"):
        return "QMK core"
    if (obj.startswith("protocol/chibios/") or obj.startswith("tmk_core/protocol/chibios/")
            or obj.startswith("protocol/usb_") or obj.startswith("protocol/report")
            or base in ("usb_descriptor.o", "usb_util.o", "usb_device_state.o", "report.o")):
        return "QMK USB/ChibiOS glue"
    if base in ("eeprom_driver.o", "nvm_eeconfig.o", "raw_hid.o"):
        return "QMK VIA/NVM"
    if obj.startswith("protocol/") or obj.startswith("tmk_core/"):
        return "QMK host/core"
    if obj.startswith("lib/chibios/os/rt/"):
        return "ChibiOS RT"
    if obj.startswith("lib/chibios/os/common/"):
        return "ChibiOS startup/port"
    if "LLD/USB" in obj or base == "hal_usb.o":
        return "ChibiOS USB"
    if "LLD/UART" in obj or base == "hal_serial.o":
        return "ChibiOS UART"
    if "LLD/SPI" in obj or base == "hal_spi.o":
        return "ChibiOS SPI"
    if obj.startswith("lib/chibios"):
        return "ChibiOS HAL other"
    if obj.startswith("platforms/") or obj.startswith("drivers/"):
        return "QMK platform/bt"
    return "other"


def obj_for_addr(entries, out_name, addr):
    candidates = [e for e in entries
                  if e["out"] == out_name and e["size"] > 0
                  and e["addr"] <= addr < e["addr"] + e["size"]]
    if not candidates:
        return None
    return min(candidates, key=lambda e: (0 if e["addr"] == addr else 1,
                                          e["size"], e["addr"], e["obj"]))


def attribute_interval(entries, out_name, start, end):
    """Attribute [start, end) to map input sections without double-counting
    linker-merged string sections.  Overlap chooses the widest section."""
    selected = []
    for entry in entries:
        if entry["out"] != out_name or entry["size"] <= 0:
            continue
        lo = max(start, entry["addr"])
        hi = min(end, entry["addr"] + entry["size"])
        if lo < hi:
            selected.append((lo, hi, entry))
    if not selected:
        return {"subsystems": {}, "objects": {}, "covered": 0}
    bounds = sorted({point for lo, hi, _ in selected for point in (lo, hi)})
    by_subsystem = defaultdict(int)
    by_object = defaultdict(int)
    covered = 0
    for a, b in zip(bounds, bounds[1:]):
        if b <= a:
            continue
        owners = [entry for lo, hi, entry in selected if lo <= a and hi >= b]
        if not owners:
            continue
        owner = max(owners, key=lambda e: (e["size"], -e["addr"], e["obj"]))
        by_subsystem[classify_subsystem(owner["obj"])] += b - a
        by_object[owner["obj"]] += b - a
        covered += b - a
    return {"subsystems": dict(by_subsystem), "objects": dict(by_object),
            "covered": covered}


def load_target(toolchain, root, build_dir, keymap):
    target = f"{TARGET_PREFIX}_{keymap}"
    paths = {kind: build_dir / f"{target}.{kind}" for kind in ("elf", "bin", "map")}
    missing = [str(path) for path in paths.values() if not path.is_file()]
    if missing:
        raise ReportError("missing artifacts: " + ", ".join(missing))
    maps = parse_map_details(paths["map"])
    sections, index_names = readelf_sections(toolchain, paths["elf"])
    symbols = readelf_symbols(toolchain, paths["elf"], index_names)
    args = {"elf": paths["elf"], "bin": paths["bin"], "map": paths["map"]}
    artifacts = {kind: {"path": str(path), "bytes": path.stat().st_size,
                        "sha256": sha256(path)}
                 for kind, path in paths.items()}
    artifacts["hex"] = {"path": "", "bytes": 0, "sha256": ""}
    facts = snowfox_check.analyze_image(toolchain, root, artifacts)
    budget = snowfox_check.load_budget(root)["targets"][f"{BOARD}:{keymap}"]
    return {"keymap": keymap, "paths": paths, "maps": maps,
            "sections": sections, "symbols": symbols, "facts": facts,
            "budget": budget, "artifacts": artifacts}


def dedupe_symbols(symbols, sections_filter, address_mask=None):
    chosen = {}
    for sym in symbols:
        if sym["size"] <= 0 or sym["section"] not in sections_filter:
            continue
        if sym["type"] not in ("FUNC", "OBJECT"):
            continue
        key = (sym["section"], sym["addr"], sym["size"])
        current = chosen.get(key)
        if current is None or _prefer_name(sym["name"], current["name"]):
            chosen[key] = sym
    return sorted(chosen.values(), key=lambda s: (-s["size"], s["name"],
                                                  s["addr"], s["section"]))


def _prefer_name(candidate, current):
    def score(name):
        return (name.startswith("__aeabi_"), name.startswith("Vector"),
                len(name), name)
    return score(candidate) < score(current)


def build_memory_target(toolchain, root, build_dir, keymap, top):
    data = load_target(toolchain, root, build_dir, keymap)
    maps = data["maps"]
    sections = data["sections"]
    entries = maps["entries"]
    facts = data["facts"]
    # RAM by symbol (OBJECT symbols in .data/.bss).
    ram_symbols = []
    for sym in dedupe_symbols(data["symbols"], (".data", ".bss")):
        if sym["type"] != "OBJECT":
            continue
        owner = obj_for_addr(entries, sym["section"], sym["addr"])
        obj = short_obj(owner["obj"], keymap) if owner else "unknown"
        ram_symbols.append({
            "name": sym["name"], "bytes": sym["size"], "section": sym["section"],
            "object": obj, "subsystem": classify_subsystem(obj),
        })
    ram_symbols.sort(key=lambda s: (-s["bytes"], s["name"], s["object"]))
    # Flash by symbol (functions and named data occupying .text/.rodata/.data LMA).
    flash_symbols = []
    for sym in dedupe_symbols(data["symbols"], (".text", ".rodata", ".data")):
        owner = obj_for_addr(entries, sym["section"], sym["addr"])
        obj = short_obj(owner["obj"], keymap) if owner else "unknown"
        flash_symbols.append({
            "name": sym["name"], "bytes": sym["size"], "type": sym["type"],
            "section": sym["section"], "object": obj,
            "subsystem": classify_subsystem(obj),
        })
    flash_symbols.sort(key=lambda s: (-s["bytes"], s["name"], s["object"]))
    # Subsystem totals from map input sections (complete, including anonymous data).
    ram_subsystems = defaultdict(int)
    ram_objects = defaultdict(int)
    for out_name in (".data", ".bss"):
        attr = attribute_interval(entries, out_name,
                                  sections[out_name]["addr"],
                                  sections[out_name]["addr"] + sections[out_name]["bytes"])
        for key, value in attr.get("subsystems", {}).items():
            ram_subsystems[key] += value
        for key, value in attr.get("objects", {}).items():
            ram_objects[short_obj(key, keymap)] += value
    for out_name in (".data", ".bss"):
        attr = attribute_interval(entries, out_name,
                                  sections[out_name]["addr"],
                                  sections[out_name]["addr"] + sections[out_name]["bytes"])
        gap = sections[out_name]["bytes"] - attr.get("covered", 0)
        if gap:
            ram_subsystems["align/fill"] += gap
    ram_total = sections[".data"]["bytes"] + sections[".bss"]["bytes"]
    # Flash attribution across every flash-resident PROGBITS section plus
    # inter-section alignment from the linker map.
    flash_records = []
    for name, sec in sections.items():
        if name not in maps["sections"]:
            continue
        info = maps["sections"][name]
        if sec["type"] == "NOBITS" or "A" not in sec.get("flags", ""):
            continue
        if sec["bytes"] == 0:
            continue
        lma = info.get("lma", info["addr"])
        if not (0x2000 <= lma < 0x10000):
            continue
        flash_records.append((name, lma, sec["bytes"]))
    flash_records.sort(key=lambda item: (item[1], item[0]))
    flash_subsystems = defaultdict(int)
    flash_objects = defaultdict(int)
    flash_attributed = 0
    cursor = flash_records[0][1] if flash_records else 0
    flash_origin = cursor
    for name, lma, size in flash_records:
        if lma > cursor:
            gap = lma - cursor
            flash_subsystems["align/fill"] += gap
            flash_attributed += gap
        attr = attribute_interval(entries, name, sections[name]["addr"],
                                  sections[name]["addr"] + size)
        for key, value in attr.get("subsystems", {}).items():
            flash_subsystems[key] += value
        for key, value in attr.get("objects", {}).items():
            flash_objects[short_obj(key, keymap)] += value
        covered = attr.get("covered", 0)
        gap = size - covered
        if gap:
            flash_subsystems["align/fill"] += gap
        flash_attributed += size
        cursor = max(cursor, lma + size)
    # Named allocations (curated views; groups are not additive if they overlap).
    object_ram = defaultdict(int)
    for sym in ram_symbols:
        object_ram[sym["object"]] += sym["bytes"]
    def group(name, predicate, note=""):
        matched = [s for s in ram_symbols if predicate(s)]
        return {"name": name, "bytes": sum(s["bytes"] for s in matched),
                "symbols": len(matched),
                "members": sorted(({"name": s["name"], "bytes": s["bytes"],
                                    "object": s["object"]} for s in matched),
                                  key=lambda s: (-s["bytes"], s["name"]))[:8],
                "note": note}
    named = [
        group("radio report queue/latest/parser",
              lambda s: s["object"] == "radio.o" and s["name"] in
              ("queue", "latest", "repeat_since", "rx", "rx_size", "rx_truncated"),
              "8-entry report queue + latest[] + 32-byte RX line buffer"),
        group("lighting driver state (sled1734x.o)",
              lambda s: s["object"] == "sled1734x.o"),
        group("lighting indicator/profile state",
              lambda s: s["object"] == "indicators.o"),
        group("QMK RGB matrix state",
              lambda s: s["object"] == "quantum/rgb_matrix/rgb_matrix.o"),
        group("USB endpoint queues + HID report storage",
              lambda s: s["object"] in ("protocol/chibios/usb_endpoints.o",
                                        "protocol/chibios/usb_report_handling.o"),
              "includes report objects (5 VIA / 4 default, 44 B under the Snowfox "
              "32-byte capacity opt-in), 2 scratch reports and BQ buffers; immutable "
              "descriptors/pointer arrays/LUT move to flash under "
              "USB_REPORT_METADATA_CONST"),
        group("USB control/descriptor/host glue",
              lambda s: s["object"] in ("protocol/chibios/usb_main.o",
                                        "usb_descriptor.o",
                                        "protocol/usb_device_state.o",
                                        "protocol/chibios/chibios.o")),
        group("ChibiOS RTOS core",
              lambda s: s["object"] in ("lib/chibios/os/rt/src/chsys.o",
                                        "lib/chibios/os/oslib/src/chmemcore.o"),
              "ch0, ch_system, ch_memcore and 192 B idle-thread working area"),
        group("ChibiOS UART driver state",
              lambda s: s["object"].endswith("hal_serial_lld.o")),
        group("ChibiOS SPI driver state",
              lambda s: s["object"].endswith("hal_spi_lld.o")),
        group("ChibiOS USB driver state",
              lambda s: s["object"].endswith("hal_usb_lld.o")),
        group("logging/printf state",
              lambda s: s["subsystem"] == "logging/printf",
              "NO_PRINT/NO_DEBUG: only print function pointer and debug_config"),
        group("keymap RGB LED configuration",
              lambda s: s["name"] == "g_led_config",
              "read-only board layout; RAM only without the "
              "RGB_MATRIX_LED_CONFIG_CONST flash opt-in"),
        group("keyboard report de-duplication state",
              lambda s: s["object"] == "quantum/action_util.o"),
    ]
    subsystem_ram = sorted(ram_subsystems.items(), key=lambda kv: (-kv[1], kv[0]))
    subsystem_flash = sorted(flash_subsystems.items(), key=lambda kv: (-kv[1], kv[0]))
    # Reconciliation flags.
    flash_used = facts["flash"]["used"]
    if flash_attributed != flash_used:
        raise ReportError(
            f"{keymap}: flash attribution {flash_attributed} != binary {flash_used}")
    if sum(v for k, v in ram_subsystems.items()) != ram_total:
        raise ReportError(f"{keymap}: RAM subsystem sum != .data+.bss")
    result = {
        "target": f"{BOARD}:{keymap}",
        "artifacts": data["artifacts"],
        "facts": facts,
        "budget": data["budget"],
        "flash_delta_vs_baseline": flash_used - data["budget"]["flash_baseline"],
        "ram_margin_delta_vs_baseline": facts["ram"]["free"] - data["budget"]["ram_free_baseline"],
        "flash_sections": {name: size for name, _lma, size in flash_records},
        "flash_attributed_bytes": flash_attributed,
        "flash_subsystems": [{"name": k, "bytes": v} for k, v in subsystem_flash],
        "flash_symbols": flash_symbols,
        "flash_named_symbol_bytes": sum(s["bytes"] for s in flash_symbols),
        "flash_objects": [{"object": k, "bytes": v}
                          for k, v in sorted(flash_objects.items(),
                                             key=lambda kv: (-kv[1], kv[0]))],
        "ram_sections": {".data": sections[".data"]["bytes"],
                         ".bss": sections[".bss"]["bytes"]},
        "ram_subsystems": [{"name": k, "bytes": v} for k, v in subsystem_ram],
        "ram_objects": [{"object": k, "bytes": v}
                        for k, v in sorted(ram_objects.items(),
                                           key=lambda kv: (-kv[1], kv[0]))],
        "ram_symbols": ram_symbols,
        "ram_named_symbol_bytes": sum(s["bytes"] for s in ram_symbols),
        "named_allocations": named,
        "top": top,
    }
    return result


def parse_su_dir(obj_dir):
    """Read .su files; return frames keyed by (canonical object, function)."""
    frames = {}
    files = 0
    lines = 0
    dynamic = []
    canonical_cache = {}
    for path in sorted(obj_dir.rglob("*.su")):
        files += 1
        rel = path.relative_to(obj_dir).with_suffix(".o").as_posix()
        keymap = obj_dir.name.rsplit("_", 1)[-1]
        canonical = canonical_cache.setdefault(rel, short_obj(rel, keymap))
        for raw in path.read_text(errors="replace").splitlines():
            if not raw.strip():
                continue
            lines += 1
            parts = raw.split("\t")
            if len(parts) < 3:
                continue
            loc, size, qual = parts[0], parts[1], parts[2]
            func = loc.rsplit(":", 1)[-1]
            bytes_value = int(size) if size.isdigit() else None
            frames[(canonical, func)] = {"bytes": bytes_value, "qual": qual,
                                         "location": loc}
            if bytes_value is None or qual != "static":
                dynamic.append({"object": canonical, "function": func,
                                "bytes": bytes_value, "qualifier": qual})
    return frames, dynamic, {"files": files, "lines": lines}


def lookup_su_frame(frames, canonical_obj, name, section_name):
    candidates = [name]
    if re.search(r"\.\d+$", name):
        candidates.append(name.rsplit(".", 1)[0])
    if section_name.startswith(".text."):
        section_func = section_name[6:]
        candidates.append(section_func)
        if re.search(r"\.\d+$", section_func):
            candidates.append(section_func.rsplit(".", 1)[0])
    for candidate in candidates:
        if (canonical_obj, candidate) in frames:
            return frames[(canonical_obj, candidate)]
    return None


def detect_cycles(adjacency):
    """Tarjan SCCs; returns non-trivial cycles (including self loops)."""
    index = 0
    stack = []
    on_stack = set()
    indices = {}
    low = {}
    cycles = []

    def strongconnect(node):
        nonlocal index
        indices[node] = low[node] = index
        index += 1
        stack.append(node)
        on_stack.add(node)
        for nxt in adjacency.get(node, ()):
            if nxt not in indices:
                strongconnect(nxt)
                low[node] = min(low[node], low[nxt])
            elif nxt in on_stack:
                low[node] = min(low[node], indices[nxt])
        if low[node] == indices[node]:
            component = []
            while True:
                item = stack.pop()
                on_stack.remove(item)
                component.append(item)
                if item == node:
                    break
            if len(component) > 1 or node in adjacency.get(node, ()):
                cycles.append(component)

    for node in sorted(adjacency):
        if node not in indices:
            strongconnect(node)
    return cycles


def longest_paths(adjacency, weights, roots, cycle_nodes):
    memory = {}

    def visit(node, path):
        if node in path:
            return (0, [], set())
        if node in memory:
            return memory[node]
        best = (0, [], set())
        children = [child for child in adjacency.get(node, ())
                    if not (node in cycle_nodes and child in cycle_nodes)]
        for child in sorted(children):
            cval, cpath, cunk = visit(child, path | {node})
            if cval > best[0] or (cval == best[0] and len(cpath) > len(best[1])):
                best = (cval, cpath, cunk)
        unknown = {node} if weights.get(node) is None else set()
        result = ((weights.get(node) or 0) + best[0], [node] + best[1],
                  unknown | best[2])
        if not path:
            pass
        elif node not in cycle_nodes:
            memory[node] = result
        return result

    out = {}
    for root in roots:
        total, path, unknown = visit(root, set())
        out[root] = {"bytes": total, "chain": path, "unknown": sorted(unknown)}
    return out


def board_irq_priorities(root):
    """Read the board's configured NVIC priorities and Cortex-M0 width."""
    mcuconf = root / "keyboards/kemove/snowfox/v1_5/mcuconf.h"
    text = mcuconf.read_text() if mcuconf.is_file() else ""
    result = {}
    for macro in ("LPC_USB_USB1_IRQ_PRIORITY", "LPC_SPI_SPI1_IRQ_PRIORITY",
                  "LPC_UART_UART1_IRQ_PRIORITY"):
        match = re.search(rf"#define\s+{macro}\s+(\d+)", text)
        result[macro] = int(match.group(1)) if match else None
    st_header = (root / "lib/chibios-contrib/os/hal/ports/LPC/LLD/STM/hal_st_lld.h")
    st_text = st_header.read_text() if st_header.is_file() else ""
    match = re.search(r"#define\s+LPC_ST_IRQ_PRIORITY\s+(\d+)", st_text)
    result["LPC_ST_IRQ_PRIORITY_default"] = int(match.group(1)) if match else None
    cmparams = (root / "lib/chibios-contrib/os/common/startup/ARMCMx/devices/LPC11Uxx/cmparams.h")
    cm_text = cmparams.read_text() if cmparams.is_file() else ""
    match = re.search(r"#define\s+CORTEX_PRIORITY_BITS\s+(\d+)", cm_text)
    result["cortex_priority_bits"] = int(match.group(1)) if match else None
    result["note"] = (
        "2-bit priority field: SPI/UART priority 2 can preempt USB priority 3; "
        "SPI and UART share priority 2 and do not preempt each other. "
        "SysTick is passed LPC_ST_IRQ_PRIORITY=8, which truncates to 0 in the "
        "compiled SHPR field write (highest maskable priority). PendSV is set to "
        "0 by port_init; CORTEX_ALTERNATE_SWITCH=FALSE uses NMI (fixed -2). "
        "Cortex-M0 exception entry stacks 32 bytes on the active stack: thread "
        "context on PSP, nested handler context on MSP; handlers use MSP."
    )
    return result


def analyze_stack(toolchain, root, build_dir, stack_dir, keymap, symbols_by_target):
    obj_dir = stack_dir / f"obj_kemove_snowfox_v1_5_{keymap}"
    if not obj_dir.is_dir():
        raise ReportError(f"missing diagnostic object directory {obj_dir}")
    frames, dynamic, stats = parse_su_dir(obj_dir)
    diagnostic_elf = stack_dir / f"{TARGET_PREFIX}_{keymap}.elf"
    diagnostic_map = stack_dir / f"{TARGET_PREFIX}_{keymap}.map"
    if not diagnostic_elf.is_file() or not diagnostic_map.is_file():
        raise ReportError(f"missing diagnostic ELF/map for {keymap} in {stack_dir}")
    maps = parse_map_details(diagnostic_map)
    sections, index_names = readelf_sections(toolchain, diagnostic_elf)
    symbols = readelf_symbols(toolchain, diagnostic_elf, index_names)
    # Build canonical function table by address from linked ELF FUNC symbols.
    funcs = {}
    for sym in symbols:
        if sym["type"] != "FUNC":
            continue
        if not sym["section"].startswith(".text"):
            continue
        owner = obj_for_addr(maps["entries"], sym["section"], sym["addr"])
        if not owner:
            continue
        obj = short_obj(owner["obj"], keymap)
        current = funcs.get(sym["addr"])
        if current is None or sym["size"] > current["size"] or (
                sym["size"] == current["size"] and _prefer_name(sym["name"], current["name"])):
            funcs[sym["addr"]] = {"name": sym["name"], "addr": sym["addr"],
                                  "size": sym["size"], "object": obj,
                                  "section": sym["section"]}
    # Attach frames.
    missing_frames = []
    manual = []
    for addr, func in funcs.items():
        found = lookup_su_frame(frames, func["object"], func["name"], func["section"])
        if found is not None:
            func["frame"] = found["bytes"]
            func["frame_source"] = "fstack-usage"
            func["qualifier"] = found["qual"]
        elif func["name"] in MANUAL_FRAMES:
            func["frame"] = MANUAL_FRAMES[func["name"]]
            func["frame_source"] = "manual-disassembly"
            func["qualifier"] = "static"
            manual.append(func["name"])
        else:
            func["frame"] = None
            func["frame_source"] = "missing"
            func["qualifier"] = "missing"
            missing_frames.append({"name": func["name"], "object": func["object"],
                                   "section": func["section"]})
    # Disassembly call graph.
    objdump = toolchain["arm_bin"] / "arm-none-eabi-objdump"
    dis = snowfox_check.run(
        [str(objdump), "-d", "--no-show-raw-insn",
         str(build_dir / f"{TARGET_PREFIX}_{keymap}.elf")],
        env=snowfox_check.build_env(toolchain, None))[1]
    adjacency = defaultdict(set)
    indirect_sites = defaultdict(set)
    current = None
    for line in dis.splitlines():
        match = re.match(r"^([0-9a-fA-F]+) <([^>]+)>:$", line)
        if match:
            current = funcs.get(int(match.group(1), 16))
            continue
        if current is None:
            continue
        match = re.match(r"^\s*([0-9a-fA-F]+):\s+(.*)$", line)
        if not match:
            continue
        instruction = match.group(2).strip()
        call = re.match(r"(bl|blx)\s+([0-9a-fA-F]+)\s+<([^>]+)>", instruction)
        if call:
            op, target_text, _name = call.groups()
            target = int(target_text, 16) & ~1
            if op == "bl" and target in funcs:
                adjacency[current["addr"]].add(target)
            elif op == "blx":
                if target in funcs:
                    adjacency[current["addr"]].add(target)
                else:
                    indirect_sites[current["addr"]].add(instruction)
            continue
        indirect = re.match(r"(blx|bx)\s+(r\d+|lr|ip)", instruction)
        if indirect:
            indirect_sites[current["addr"]].add(indirect.group(0))
            continue
        branch = re.match(r"(b\.n|b\.w|b)\s+([0-9a-fA-F]+)\s+<([^>]+)>", instruction)
        if branch:
            target = int(branch.group(2), 16) & ~1
            if target in funcs and not (
                    current["addr"] <= target < current["addr"] + current["size"]):
                adjacency[current["addr"]].add(target)
    # Source-inferred indirect edges.
    by_name = defaultdict(list)
    for addr, func in funcs.items():
        by_name[func["name"]].append(addr)
    applied_edges = []
    for source, target, reason in INDIRECT_EDGES:
        sources = by_name.get(source, [])
        targets = by_name.get(target, [])
        if not sources or not targets:
            continue
        for src in sources:
            for dst in targets:
                adjacency[src].add(dst)
            applied_edges.append({"from": source, "to": target, "reason": reason})
    cycles = detect_cycles(adjacency)
    cycle_nodes = {node for cycle in cycles for node in cycle}
    cycle_report = []
    for cycle in cycles:
        cycle_report.append({
            "functions": sorted(funcs[node]["name"] for node in cycle),
            "note": "self-loop" if len(cycle) == 1 and cycle[0] in adjacency.get(cycle[0], ())
                    else "recursive cycle; longest static chain cuts internal edge",
        })
    # Root chains.
    root_chains = []
    for root_name in STACK_ROOTS:
        candidates = by_name.get(root_name, [])
        if not candidates:
            continue
        # Prefer the largest (non-stub) definition if duplicates exist.
        evaluated = []
        for candidate in candidates:
            paths = longest_paths(adjacency, {a: f["frame"] for a, f in funcs.items()},
                                  [candidate], cycle_nodes)
            evaluated.append((paths[candidate]["bytes"], candidate, paths[candidate]))
        total, address, path_info = max(evaluated, key=lambda item: (item[0], item[1]))
        chain = []
        for node in path_info["chain"]:
            func = funcs[node]
            chain.append({"name": func["name"], "object": func["object"],
                          "frame": func["frame"], "source": func["frame_source"]})
        root_chains.append({
            "root": root_name,
            "address": f"0x{address:08x}",
            "bytes": total,
            "chain": chain,
            "unknown_frames": [funcs[node]["name"] for node in path_info["unknown"]],
        })
    indirect_site_list = [
        {"function": funcs[addr]["name"], "object": funcs[addr]["object"],
         "sites": sorted(sites)}
        for addr, sites in sorted(indirect_sites.items(),
                                  key=lambda item: funcs[item[0]]["name"])
    ]
    # Compiler flags / LTO evidence from the diagnostic target's cflags.
    cflags_path = obj_dir / "cflags.txt"
    ldflags_path = obj_dir / "ldflags.txt"
    cflags = cflags_path.read_text(errors="replace") if cflags_path.is_file() else ""
    ldflags = ldflags_path.read_text(errors="replace") if ldflags_path.is_file() else ""
    lto = ("-flto" in cflags) or ("-flto" in ldflags)
    # Compare diagnostic image hash with production image hash when both exist.
    stack_bin = stack_dir / f"{TARGET_PREFIX}_{keymap}.bin"
    stack_bin_sha = sha256(stack_bin) if stack_bin.is_file() else None
    production_sha = symbols_by_target[keymap]["artifacts"]["bin"]["sha256"]
    payload = {
        "diagnostic_build_dir": str(stack_dir),
        "su_files": stats["files"],
        "su_lines": stats["lines"],
        "linked_functions": len(funcs),
        "frames_from_su": sum(f["frame_source"] == "fstack-usage" for f in funcs.values()),
        "frames_manual": sum(f["frame_source"] == "manual-disassembly" for f in funcs.values()),
        "frames_missing": len(missing_frames),
        "missing_frames": sorted(missing_frames, key=lambda f: (f["name"], f["object"])),
        "manual_frame_functions": sorted(set(manual)),
        "dynamic_frames": sorted(dynamic, key=lambda f: (f["object"], f["function"])),
        "lto": lto,
        "cflags_has_stack_usage": "-fstack-usage" in cflags,
        "optimization_flags": [flag for flag in cflags.split()
                               if flag in ("-Os", "-O0", "-O1", "-O2", "-O3",
                                           "-fomit-frame-pointer", "-ffunction-sections",
                                           "-fdata-sections")],
        "recursion_cycles": cycle_report,
        "indirect_call_sites": indirect_site_list,
        "indirect_edges_applied": applied_edges,
        "root_chains": root_chains,
        "stack_reservations": {
            "main_stack_bytes": symbols_by_target[keymap]["facts"]["ram"]["main_stack"],
            "process_stack_bytes": symbols_by_target[keymap]["facts"]["ram"]["process_stack"],
            "cortex_m0_exception_frame_bytes": 32,
            "chibios_thread_interrupt_overhead_bytes": 64,
        },
        "interrupt_priorities": board_irq_priorities(root),
        "measured_high_water_marks": None,
        "note": "Static frame sums only; no production instrumentation or measured stack high-water mark exists. Manual frames are disassembly reads; indirect calls not listed are unresolved.",
        "diagnostic_bin_sha256": stack_bin_sha,
        "production_bin_sha256": production_sha,
        "diagnostic_bin_matches_production": stack_bin_sha == production_sha,
    }
    return payload


def print_report(report, top):
    print(f"Snowfox memory report — {report['build_dir']}")
    env = report.get("environment", {})
    git = env.get("git", {})
    print(f"revision {git.get('revision', 'unknown')}"
          f"{' (dirty)' if git.get('dirty') else ''}")
    for target in report["targets"]:
        facts = target["facts"]
        ram, flash = facts["ram"], facts["flash"]
        print(f"\n{target['target']}")
        print(f"  bin sha256 {facts['bin_sha256']}")
        print(f"  flash: {flash['used']:,}/{flash['region_bytes']:,} B "
              f"({flash['free']:,} free; baseline {target['budget']['flash_baseline']:,}; "
              f"delta {target['flash_delta_vs_baseline']:+d})")
        print("  flash sections: " +
              ", ".join(f"{name} {size:,}" for name, size in target["flash_sections"].items()))
        print(f"  RAM: .data {ram['data']:,}, .bss {ram['bss']:,}, "
              f"stacks {ram['main_stack']:,}+{ram['process_stack']:,}, "
              f"gaps {sum(g['bytes'] for g in ram['alignment_gaps']):,}, "
              f"free {ram['free']:,}/{ram['region_bytes']:,} "
              f"(baseline {target['budget']['ram_free_baseline']:,}; "
              f"delta {target['ram_margin_delta_vs_baseline']:+d})")
        print(f"  RAM subsystems (top {top}):")
        for row in target["ram_subsystems"][:top]:
            print(f"    {row['bytes']:5} B  {row['name']}")
        print(f"  RAM symbols (top {top}):")
        for row in target["ram_symbols"][:top]:
            print(f"    {row['bytes']:5} B  {row['name']:34} {row['object']}")
        print(f"  flash subsystems (top {top}):")
        for row in target["flash_subsystems"][:top]:
            print(f"    {row['bytes']:5} B  {row['name']}")
        print(f"  flash symbols (top {top}):")
        for row in target["flash_symbols"][:top]:
            print(f"    {row['bytes']:5} B  {row['name']:34} {row['section']:9} {row['object']}")
        print("  named allocations:")
        for group in target["named_allocations"]:
            extra = f" — {group['note']}" if group["note"] else ""
            print(f"    {group['bytes']:5} B  {group['name']}{extra}")
    if "stack" in report:
        print("\nDiagnostic stack usage")
        for keymap, data in report["stack"].items():
            print(f"\n{BOARD}:{keymap}")
            print(f"  .su files {data['su_files']}, lines {data['su_lines']}; "
                  f"functions {data['linked_functions']}, "
                  f"su frames {data['frames_from_su']}, manual {data['frames_manual']}, "
                  f"missing {data['frames_missing']}")
            print(f"  LTO: {'enabled' if data['lto'] else 'disabled'}; "
                  f"flags: {' '.join(data['optimization_flags']) or 'unknown'}")
            print(f"  diagnostic build matches production bin: "
                  f"{data['diagnostic_bin_matches_production']}")
            if data["missing_frames"]:
                print("  missing frame data: " +
                      ", ".join(sorted({f["name"] for f in data["missing_frames"]})))
            if data["dynamic_frames"]:
                for frame in data["dynamic_frames"]:
                    print(f"  dynamic frame: {frame['function']} "
                          f"{frame['bytes'] if frame['bytes'] is not None else 'dynamic'}"
                          f" ({frame['qualifier']}) in {frame['object']}")
            if data["recursion_cycles"]:
                for cycle in data["recursion_cycles"]:
                    print("  recursion/cycle: " + " -> ".join(cycle["functions"]))
            print(f"  indirect call sites: {len(data['indirect_call_sites'])} functions; "
                  f"applied indirect edges: {len(data['indirect_edges_applied'])}")
            for chain in sorted(data["root_chains"], key=lambda c: -c["bytes"]):
                names = " -> ".join(
                    f"{step['name']}({step['frame'] if step['frame'] is not None else '?'})"
                    for step in chain["chain"])
                print(f"  static {chain['root']}: {chain['bytes']} B  {names}")
            reservations = data["stack_reservations"]
            print(f"  reservations: main {reservations['main_stack_bytes']} B, "
                  f"process {reservations['process_stack_bytes']} B; "
                  f"Cortex-M0 hardware frame 32 B per exception; "
                  f"ChibiOS per-thread interrupt overhead 64 B")
            irq = data.get("interrupt_priorities", {})
            print(f"  IRQ priorities: USB={irq.get('LPC_USB_USB1_IRQ_PRIORITY')}, "
                  f"SPI={irq.get('LPC_SPI_SPI1_IRQ_PRIORITY')}, "
                  f"UART={irq.get('LPC_UART_UART1_IRQ_PRIORITY')}, "
                  f"SysTick header default={irq.get('LPC_ST_IRQ_PRIORITY_default')}, "
                  f"Cortex priority bits={irq.get('cortex_priority_bits')}")
            print("  measured high-water marks: none (static estimate only)")
    print("\nStatic estimates are not measured stack high-water marks.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default=".build/snowfox-check",
                        help="build directory containing both target ELF/BIN/MAP")
    parser.add_argument("--stack-dir", default=None,
                        help="separate -fstack-usage diagnostic build directory")
    parser.add_argument("--json", default=None, help="also write JSON report here")
    parser.add_argument("--top", type=int, default=25,
                        help="number of ranked rows printed (JSON keeps all)")
    args = parser.parse_args(argv)
    root = snowfox_check.repo_root()
    build_dir = Path(args.build_dir)
    if not build_dir.is_absolute():
        build_dir = root / build_dir
    stack_dir = None
    if args.stack_dir:
        stack_dir = Path(args.stack_dir)
        if not stack_dir.is_absolute():
            stack_dir = root / stack_dir
    report = {"schema": 1, "board": BOARD, "build_dir": str(build_dir),
              "targets": [], "failures": []}
    try:
        toolchain = snowfox_check.discover_toolchain(root)
        git = snowfox_check.git_state(root)
        report["environment"] = {"git": git}
        by_keymap = {}
        for keymap, _via in TARGETS:
            data = build_memory_target(toolchain, root, build_dir, keymap, args.top)
            by_keymap[keymap] = data
            report["targets"].append(data)
        if stack_dir is not None:
            report["stack"] = {}
            for keymap, _via in TARGETS:
                report["stack"][keymap] = analyze_stack(
                    toolchain, root, build_dir, stack_dir, keymap, by_keymap)
        report["status"] = "PASS"
    except (ReportError, snowfox_check.CheckError, OSError) as error:
        report["failures"].append(str(error))
        report["status"] = "FAIL"
    if args.json:
        Path(args.json).write_text(json.dumps(report, indent=2) + "\n")
    if report["status"] == "FAIL":
        for failure in report["failures"]:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print_report(report, args.top)
    return 0


if __name__ == "__main__":
    sys.exit(main())
