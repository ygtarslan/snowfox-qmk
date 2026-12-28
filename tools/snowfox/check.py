#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Single offline regression check for the Snowfox 61M v1.5 firmware.

Builds the default and VIA images with the documented GNU Make recipe into an
isolated output directory, verifies each ELF/BIN pair with check_image.py,
runs the native host tests, reports the flash/RAM budget from the linker
script, map file and ELF, and gates the result against tools/snowfox/budget.json.

Usage (from the repository root):

    python3 tools/snowfox/check.py

Options:
    --build-dir DIR   isolated make BUILD_DIR (default .build/snowfox-check)
    --skip-build      reuse artifacts already present in the build directory
    --skip-native     skip the native host tests
    --json PATH       also write the machine-readable results to PATH

Exit status: 0 = PASS (advisory flags allowed), 1 = FAIL. The budget file is
read-only here; baselines are never regenerated automatically. See
tools/snowfox/README.md for the manual baseline procedure.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

BOARD = "kemove/snowfox/v1_5"
BOARD_DIR = Path("keyboards/kemove/snowfox/v1_5")
LDSCRIPT = BOARD_DIR / "ld" / "snowfox_app.ld"
TARGET_PREFIX = "kemove_snowfox_v1_5"
APP_START = 0x2000
SUBMODULE = "lib/chibios-contrib"
PATCHES = ("lpc11uxx-usb.patch", "lpc11uxx-serial-notify.patch")
TARGETS = {
    "default": {"via": False, "userspace": None},
    "via": {"via": True, "userspace": "via-userspace"},
}
RESULTS_SCHEMA = 1
RAM_NOTE = ("The free-RAM margin is space outside static allocations and the "
            "reserved stacks; it says nothing about peak stack usage.")


class CheckError(Exception):
    """A check could not continue. category distinguishes the failure kind."""

    def __init__(self, message, category="missing-evidence"):
        super().__init__(message)
        self.category = category


def repo_root():
    return Path(__file__).resolve().parents[2]


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(cmd, cwd=None, env=None, log_path=None):
    """Run a command, capture combined output, optionally tee it to a log."""
    proc = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, text=True)
    if log_path is not None:
        Path(log_path).write_text(proc.stdout)
    return proc.returncode, proc.stdout


def discover_toolchain(root):
    """Locate the workspace venv and Arm toolchain next to the repository."""
    workspace = root.parent
    venv_bin = workspace / ".venv" / "bin"
    python = venv_bin / "python3"
    if not python.is_file():
        raise CheckError(f"QMK Python environment not found at {python}")
    candidates = sorted((workspace / ".toolchains").glob("xpack-arm-none-eabi-gcc-*"))
    arm_bin = None
    for candidate in candidates:
        if (candidate / "bin" / "arm-none-eabi-gcc").is_file():
            arm_bin = candidate / "bin"
    if arm_bin is None:
        raise CheckError("Arm GNU toolchain not found under "
                         f"{workspace / '.toolchains'} (expected "
                         "xpack-arm-none-eabi-gcc-*/bin/arm-none-eabi-gcc)")
    cc = shutil.which("cc")
    if cc is None:
        raise CheckError("Host C compiler 'cc' not found for the native tests")
    return {"python": python, "arm_bin": arm_bin, "cc": cc,
            "venv_bin": venv_bin}


def tool_versions(toolchain, root):
    env = build_env(toolchain, None)
    _, gcc = run([str(toolchain["arm_bin"] / "arm-none-eabi-gcc"), "--version"], env=env)
    _, qmk = run([str(toolchain["venv_bin"] / "qmk"), "--version"], env=env)
    _, py = run([str(toolchain["python"]), "--version"], env=env)
    return {"arm-gcc": gcc.splitlines()[0] if gcc else "unknown",
            "qmk-cli": qmk.strip() or "unknown",
            "python": py.strip() or "unknown",
            "host-cc": shutil.which("cc")}


def build_env(toolchain, userspace):
    env = dict(os.environ)
    env["PATH"] = os.pathsep.join([str(toolchain["venv_bin"]),
                                   str(toolchain["arm_bin"]), env.get("PATH", "")])
    # The top-level Makefile re-derives QMK_USERSPACE through `qmk env`, so it
    # must also be present in the environment, not only on the command line.
    env["QMK_USERSPACE"] = userspace or ""
    return env


def git_state(root):
    def git(*args, cwd=None):
        code, out = run(["git", *args], cwd=cwd or root)
        return out.strip() if code == 0 else None

    head = git("rev-parse", "HEAD")
    if head is None:
        raise CheckError("git revision unavailable; cannot record build evidence")
    status = git("status", "--porcelain=v1") or ""
    sub_head = git("rev-parse", "HEAD", cwd=root / SUBMODULE)
    sub_status = git("status", "--porcelain=v1", cwd=root / SUBMODULE) or ""
    patches = {}
    for name in PATCHES:
        patch = root / "tools" / "snowfox" / name
        if not patch.is_file():
            patches[name] = "missing-patch-file"
            continue
        # Read-only probe: a clean reverse apply means the patch is present.
        code, _ = run(["git", "apply", "--check", "--reverse", str(patch)],
                      cwd=root / SUBMODULE)
        patches[name] = "applied" if code == 0 else "not-applied"
    return {"revision": head,
            "dirty": [line for line in status.splitlines() if line],
            "submodule": {"path": SUBMODULE, "revision": sub_head,
                          "dirty": [line for line in sub_status.splitlines() if line],
                          "patches": patches}}


def patch_failures(patches):
    """A build made without a required dependency patch is not evidence."""
    return [{"code": "dependency-patch",
             "message": f"{name} is {state}; apply it to {SUBMODULE} before building"}
            for name, state in patches.items() if state != "applied"]


def make_command(toolchain, root, keymap, build_dir):
    spec = TARGETS[keymap]
    # QMK's make helpers do not quote paths; keep BUILD_DIR relative to the
    # repository root when possible so workspace paths with spaces survive.
    try:
        make_build_dir = Path(build_dir).resolve().relative_to(root.resolve())
    except ValueError:
        make_build_dir = Path(build_dir).resolve()
    cmd = ["make", "-j4", "SKIP_GIT=yes", f"BUILD_DIR={make_build_dir}",
           # The stock bin/cpfirmware rules copy the image into the repository
           # root and userspace; neutralise COPY to keep the run isolated.
           "COPY=true"]
    if spec["userspace"]:
        cmd.append(f"QMK_USERSPACE={spec['userspace']}")
    cmd.append(f"{BOARD}:{keymap}")
    return cmd, build_env(toolchain, spec["userspace"])


def build_target(toolchain, root, keymap, build_dir, skip_build):
    build_dir = Path(build_dir)
    build_dir.mkdir(parents=True, exist_ok=True)
    target = f"{TARGET_PREFIX}_{keymap}"
    artifacts = {kind: build_dir / f"{target}.{kind}"
                 for kind in ("elf", "bin", "hex", "map")}
    started = time.time()
    if not skip_build:
        cmd, env = make_command(toolchain, root, keymap, build_dir)
        log = build_dir / f"build-{keymap}.log"
        code, out = run(cmd, cwd=root, env=env, log_path=log)
        if code != 0:
            tail = "\n".join(out.splitlines()[-25:])
            raise CheckError(f"make {BOARD}:{keymap} failed (log {log}):\n{tail}",
                             category="build-failed")
    missing = [str(p) for p in artifacts.values() if not p.is_file()]
    if missing:
        raise CheckError("missing build artifacts: " + ", ".join(missing))
    info = {}
    for kind, path in artifacts.items():
        stat = path.stat()
        # make exit 0 guarantees the artifacts are current with the sources;
        # the mtime only tells whether this run relinked them.
        rebuilt = skip_build is False and stat.st_mtime >= started - 2
        info[kind] = {"path": str(path), "bytes": stat.st_size,
                      "sha256": sha256(path), "mtime": stat.st_mtime,
                      "built_this_run": bool(rebuilt)}
    return info


def image_check(toolchain, root, elf, binary, via):
    env = build_env(toolchain, None)
    cmd = [str(toolchain["python"]), str(root / "tools" / "snowfox" / "check_image.py"),
           str(elf), str(binary)]
    if via:
        cmd.append("--via")
    code, out = run(cmd, cwd=root, env=env)
    return {"passed": code == 0, "command": cmd, "output": out.strip()}


def parse_size(text):
    text = text.strip().lower()
    multiplier = 1
    if text.endswith("k"):
        multiplier, text = 1024, text[:-1]
    elif text.endswith("m"):
        multiplier, text = 1024 * 1024, text[:-2]
    return int(text, 0) * multiplier


def parse_ld_memory(path):
    """Read the MEMORY regions from the board linker script."""
    text = Path(path).read_text()
    match = re.search(r"MEMORY\s*\{(.*?)\}", text, re.S)
    if not match:
        raise CheckError(f"no MEMORY block in linker script {path}")
    regions = {}
    for name, org, length in re.findall(
            r"(\w+)\s*:\s*org\s*=\s*([^,]+),\s*len\s*=\s*([^\s}]+)", match.group(1)):
        regions[name] = {"origin": int(org.strip(), 0), "bytes": parse_size(length)}
    for required in ("flash0", "ram0"):
        if required not in regions:
            raise CheckError(f"linker script {path} lacks region {required}")
    return regions


def parse_map(path):
    """Read the Memory Configuration, output sections and symbol assignments."""
    sections, symbols, memory = {}, {}, {}
    lines = Path(path).read_text().splitlines()
    in_memory = False
    pending = None
    section_re = re.compile(
        r"^(\.[\w.]+)\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)"
        r"(?:\s+load address 0x([0-9a-fA-F]+))?")
    cont_re = re.compile(r"^\s+0x([0-9a-fA-F]+)\s+0x([0-9a-fA-F]+)"
                         r"(?:\s+load address 0x([0-9a-fA-F]+))?")
    symbol_re = re.compile(r"^\s+0x([0-9a-fA-F]+)\s+(\w+) = \.")
    for line in lines:
        if line.startswith("Memory Configuration"):
            in_memory = True
            continue
        if in_memory:
            fields = line.split()
            if len(fields) == 3 and fields[1].startswith("0x"):
                memory[fields[0]] = {"origin": int(fields[1], 16),
                                     "bytes": int(fields[2], 16)}
                continue
            if line.strip() and not line.startswith("Name"):
                in_memory = False
        match = section_re.match(line)
        if match:
            name, addr, size, lma = match.groups()
            # Keep the first placement; orphan duplicates appear later.
            if name not in sections:
                sections[name] = {"addr": int(addr, 16), "bytes": int(size, 16),
                                  "lma": int(lma, 16) if lma else None}
            pending = None
            continue
        if pending:
            match = cont_re.match(line)
            if match and pending not in sections:
                addr, size, lma = match.groups()
                sections[pending] = {"addr": int(addr, 16), "bytes": int(size, 16),
                                     "lma": int(lma, 16) if lma else None}
            pending = None
            continue
        if re.match(r"^\.[\w.]+\s*$", line):
            pending = line.strip()
            continue
        match = symbol_re.match(line)
        if match:
            symbols[match.group(2)] = int(match.group(1), 16)
    return {"sections": sections, "symbols": symbols, "memory": memory}


def nm_symbols(toolchain, elf, env):
    code, out = run([str(toolchain["arm_bin"] / "arm-none-eabi-nm"), "-S", str(elf)],
                    env=env)
    if code != 0:
        raise CheckError(f"nm failed on {elf}")
    symbols = {}
    for line in out.splitlines():
        fields = line.split()
        if len(fields) == 4:
            symbols[fields[3]] = (int(fields[0], 16), int(fields[1], 16))
        elif len(fields) == 3:
            symbols[fields[2]] = (int(fields[0], 16), 0)
    return symbols


def elf_load_extent(toolchain, elf, env):
    """Highest physical load address + file size across PT_LOAD segments."""
    code, out = run([str(toolchain["arm_bin"] / "arm-none-eabi-readelf"), "-lW", str(elf)],
                    env=env)
    if code != 0:
        raise CheckError(f"readelf failed on {elf}")
    extent = None
    for match in re.finditer(
            r"LOAD\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)\s+0x([0-9a-f]+)",
            out):
        _vaddr, paddr, filesz, _memsz = (int(g, 16) for g in match.groups())
        if filesz:
            end = paddr + filesz
            extent = end if extent is None else max(extent, end)
    if extent is None:
        raise CheckError(f"no loaded segments found in {elf}")
    return extent


REQUIRED_SYMBOLS = (
    "__main_stack_base__", "__main_stack_end__",
    "__process_stack_base__", "__process_stack_end__",
    "__data_base__", "__data_end__", "__bss_base__", "__bss_end__",
    "__ram0_init__", "__ram0_clear__", "__ram0_noinit__", "__ram0_free__",
    "__ram0_base__", "__ram0_end__",
)
REQUIRED_SECTIONS = (".mstack", ".pstack", ".data", ".bss", ".heap")


def analyze_image(toolchain, root, artifacts, ldscript=None):
    """Collect flash/RAM facts from the linker script, map, ELF and binary."""
    env = build_env(toolchain, None)
    elf = Path(artifacts["elf"]["path"])
    binary = Path(artifacts["bin"]["path"])
    mapfile = Path(artifacts["map"]["path"])
    ldscript = Path(ldscript) if ldscript else root / LDSCRIPT

    regions = parse_ld_memory(ldscript)
    maps = parse_map(mapfile)
    symbols = nm_symbols(toolchain, elf, env)
    missing = [name for name in REQUIRED_SYMBOLS if name not in symbols]
    if missing:
        raise CheckError("missing linker symbols in "
                         f"{elf.name}: {', '.join(missing)}")
    missing = [name for name in REQUIRED_SECTIONS if name not in maps["sections"]]
    if missing:
        raise CheckError("missing output sections in "
                         f"{mapfile.name}: {', '.join(missing)}")

    addr = {name: symbols[name][0] for name in REQUIRED_SYMBOLS}
    ram_base, ram_end = addr["__ram0_base__"], addr["__ram0_end__"]
    ordered = [
        ("main_stack", addr["__main_stack_base__"], addr["__main_stack_end__"]),
        ("process_stack", addr["__process_stack_base__"], addr["__process_stack_end__"]),
        (".data", addr["__data_base__"], addr["__data_end__"]),
        (".bss", addr["__bss_base__"], addr["__bss_end__"]),
        (".ram0_init", addr["__ram0_init__"], addr["__ram0_clear__"]),
        (".ram0_clear", addr["__ram0_clear__"], addr["__ram0_noinit__"]),
        (".ram0_noinit", addr["__ram0_noinit__"], addr["__ram0_free__"]),
    ]
    segments, gaps = [], []
    cursor = ram_base
    for name, base, end in ordered:
        if base < cursor or end < base or end > ram_end:
            raise CheckError(f"RAM segment {name} is out of order or outside ram0",
                             category="invalid-image")
        if base > cursor:
            gaps.append({"after": name, "base": cursor, "bytes": base - cursor})
        segments.append({"name": name, "base": base, "end": end, "bytes": end - base})
        cursor = end
    ram_free = ram_end - addr["__ram0_free__"]
    if cursor != addr["__ram0_free__"]:
        raise CheckError("RAM allocations do not end at __ram0_free__",
                         category="invalid-image")
    accounted = sum(seg["bytes"] for seg in segments) + sum(g["bytes"] for g in gaps)
    if accounted + ram_free != ram_end - ram_base:
        raise CheckError("RAM ledger does not sum to the ram0 region",
                         category="invalid-image")

    sizes = {name: end - base for name, base, end in ordered}
    for section, symbol_size in ((".mstack", sizes["main_stack"]),
                                 (".pstack", sizes["process_stack"]),
                                 (".data", sizes[".data"]),
                                 (".bss", sizes[".bss"]),
                                 (".heap", ram_free)):
        if maps["sections"][section]["bytes"] != symbol_size:
            raise CheckError(f"map section {section} disagrees with linker symbols",
                             category="invalid-image")
    for name in ("flash0", "ram0"):
        if name in maps["memory"] and maps["memory"][name] != regions[name]:
            raise CheckError(f"map Memory Configuration {name} disagrees with "
                             f"linker script {ldscript}", category="invalid-image")

    bin_bytes = binary.stat().st_size
    extent = elf_load_extent(toolchain, elf, env)
    used_from_elf = extent - regions["flash0"]["origin"]
    if used_from_elf != bin_bytes:
        raise CheckError(f"binary size {bin_bytes} does not match the ELF load "
                         f"extent {used_from_elf}", category="invalid-image")
    flash_region = regions["flash0"]["bytes"]
    data_lma = maps["sections"][".data"]["bytes"]
    init_lma = maps["sections"].get(".ram0_init", {"bytes": 0})["bytes"]

    return {
        "bin_sha256": artifacts["bin"]["sha256"],
        "elf_sha256": artifacts["elf"]["sha256"],
        "ldscript": str(ldscript),
        "ld_regions": regions,
        "flash": {"region_bytes": flash_region, "used": bin_bytes,
                  "free": flash_region - bin_bytes,
                  "initialized_data": data_lma + init_lma,
                  "data_lma": data_lma, "ram0_init_lma": init_lma,
                  "text": maps["sections"].get(".text", {}).get("bytes"),
                  "rodata": maps["sections"].get(".rodata", {}).get("bytes")},
        "ram": {"region_bytes": ram_end - ram_base, "base": ram_base, "end": ram_end,
                "segments": segments, "alignment_gaps": gaps,
                "data": sizes[".data"], "bss": sizes[".bss"],
                "ram0_init": sizes[".ram0_init"], "ram0_clear": sizes[".ram0_clear"],
                "ram0_noinit": sizes[".ram0_noinit"],
                "main_stack": sizes["main_stack"], "process_stack": sizes["process_stack"],
                "stacks_total": sizes["main_stack"] + sizes["process_stack"],
                "free": ram_free, "accounted": accounted},
        "symbols": {name: addr[name] for name in REQUIRED_SYMBOLS},
    }


def evaluate(facts, entry):
    """Gate measured facts against one budget entry. Never writes the budget."""
    failures, flags = [], []
    flash = facts["flash"]
    ram = facts["ram"]
    if flash["used"] > entry["flash_limit"]:
        failures.append({"code": "flash-overflow",
                         "message": f"flash used {flash['used']} exceeds limit "
                                    f"{entry['flash_limit']} by "
                                    f"{flash['used'] - entry['flash_limit']} bytes"})
    if ram["free"] < 0:
        failures.append({"code": "ram-overflow",
                         "message": f"static RAM exceeds the region by {-ram['free']} bytes"})
    elif ram["free"] < entry["ram_free_baseline"]:
        failures.append({"code": "ram-below-baseline",
                         "message": f"RAM margin {ram['free']} B is below the verified "
                                    f"baseline {entry['ram_free_baseline']} B "
                                    f"({entry['ram_free_baseline'] - ram['free']} B less)"})
    if facts["ld_regions"]["flash0"]["bytes"] != entry["flash_limit"]:
        failures.append({"code": "flash-region-mismatch",
                         "message": "linker flash0 region differs from the budget limit"})
    if facts["ld_regions"]["ram0"]["bytes"] != entry["ram_limit"]:
        failures.append({"code": "ram-region-mismatch",
                         "message": "linker ram0 region differs from the budget limit"})
    delta = flash["used"] - entry["flash_baseline"]
    if delta > 0:
        flags.append({"code": "flash-growth",
                      "message": f"flash grew by {delta} bytes vs baseline "
                                 f"{entry['flash_baseline']} (now {flash['used']})"})
    elif delta < 0:
        flags.append({"code": "flash-shrink",
                      "message": f"flash shrank by {-delta} bytes vs baseline "
                                 f"{entry['flash_baseline']} (now {flash['used']})"})
    ram_delta = ram["free"] - entry["ram_free_baseline"]
    if ram_delta > 0:
        flags.append({"code": "ram-margin-growth",
                      "message": f"RAM margin grew by {ram_delta} B vs baseline"})
    reference = entry.get("reference_sha256")
    if reference and facts["bin_sha256"] != reference:
        flags.append({"code": "reference-hash-differs",
                      "message": "image differs from the recorded reference hash "
                                 f"{reference[:12]}… (built {facts['bin_sha256'][:12]}…)"})
    return failures, flags


def discover_native_tests(root):
    """Every tools/snowfox/test_*.c is a native test; drop a file to add one."""
    return sorted((root / "tools" / "snowfox").glob("test_*.c"))


def native_support_dir(source):
    """Optional <stem>.d directory of fake headers for one native test.

    Kept out of the test_*.c discovery pattern and appended after the board
    and repository includes, so real board headers always win over fakes.
    """
    support = source.parent / f"{source.stem}.d"
    return support if support.is_dir() else None


def native_compile_command(root, toolchain, source, binary):
    cmd = [toolchain["cc"], "-std=c11", "-Wall", "-Wextra", "-Werror",
           f"-I{root / BOARD_DIR}", f"-I{root}"]
    support = native_support_dir(source)
    if support is not None:
        cmd.append(f"-I{support}")
    cmd += [str(source), "-o", str(binary)]
    return cmd


def run_native_tests(root, toolchain, out_dir):
    results = []
    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    for source in discover_native_tests(root):
        name = source.stem
        binary = out_dir / name
        cmd = native_compile_command(root, toolchain, source, binary)
        code, out = run(cmd, cwd=root)
        entry = {"name": name, "source": str(source), "compile_command": cmd,
                 "compiled": code == 0, "passed": False, "output": out.strip()}
        if code == 0:
            code, out = run([str(binary)], cwd=root)
            entry["passed"] = code == 0
            entry["output"] = out.strip()
            entry["run_command"] = [str(binary)]
        results.append(entry)
    return results


def load_budget(root):
    path = root / "tools" / "snowfox" / "budget.json"
    if not path.is_file():
        raise CheckError(f"budget file missing: {path}")
    budget = json.loads(path.read_text())
    if budget.get("version") != 1:
        raise CheckError(f"unsupported budget version {budget.get('version')!r}")
    for keymap in TARGETS:
        target = f"{BOARD}:{keymap}"
        if target not in budget.get("targets", {}):
            raise CheckError(f"budget has no entry for {target}")
    return budget


def print_report(results):
    env = results.get("environment")
    if env is None:
        print("Snowfox offline check — environment unavailable")
        for failure in results["failures"]:
            print(f"  FAIL {failure['code']}: {failure['message']}")
        print(f"\nresult: {results['status']}")
        return
    print(f"Snowfox offline check — revision {env['git']['revision'][:12]}"
          f"{' (dirty)' if env['git']['dirty'] else ''}")
    print(f"compiler: {env['versions']['arm-gcc']}")
    print(f"qmk cli {env['versions']['qmk-cli']}, {env['versions']['python']}")
    sub = env["git"]["submodule"]
    patches = ", ".join(f"{name}: {state}" for name, state in sub["patches"].items())
    print(f"{SUBMODULE} @ {(sub['revision'] or '?')[:12]}"
          f"{' (dirty)' if sub['dirty'] else ''} — {patches}")
    for target in results["targets"]:
        print(f"\n{target['target']}")
        if "artifacts" in target:
            for kind in ("elf", "bin", "hex", "map"):
                art = target["artifacts"][kind]
                verb = ("built" if art["built_this_run"]
                        else "reused" if target.get("reused_artifacts") else "current")
                print(f"  {verb} {art['path']} ({art['bytes']:,} B)")
        if "image_check" in target:
            check = target["image_check"]
            print(f"  image check: {'PASS' if check['passed'] else 'FAIL'}")
            for line in check["output"].splitlines():
                print(f"    {line}")
        if "facts" in target:
            facts = target["facts"]
            flash, ram = facts["flash"], facts["ram"]
            budget = target["budget"]
            print(f"  sha256 bin {facts['bin_sha256']}")
            print(f"  flash: {flash['used']:,} / {flash['region_bytes']:,} B used, "
                  f"{flash['free']:,} B free (baseline {budget['flash_baseline']:,}, "
                  f"delta {flash['used'] - budget['flash_baseline']:+,})")
            print(f"  ram:   stacks {ram['main_stack']:,} (main) + "
                  f"{ram['process_stack']:,} (process) = {ram['stacks_total']:,} B reserved")
            print(f"         .data {ram['data']:,} B, .bss {ram['bss']:,} B, "
                  f".ram0_init {ram['ram0_init']:,} B, .ram0_clear {ram['ram0_clear']:,} B, "
                  f".ram0_noinit {ram['ram0_noinit']:,} B")
            gap_bytes = sum(g["bytes"] for g in ram["alignment_gaps"])
            print(f"         alignment/other gaps {gap_bytes:,} B; "
                  f"remaining RAM {ram['free']:,} / {ram['region_bytes']:,} B "
                  f"(baseline {budget['ram_free_baseline']:,})")
            print(f"         initialized data stored in flash: "
                  f"{flash['initialized_data']:,} B (.data {flash['data_lma']:,} + "
                  f".ram0_init {flash['ram0_init_lma']:,})")
        for flag in target.get("flags", []):
            print(f"  FLAG {flag['code']}: {flag['message']}")
        for failure in target.get("failures", []):
            print(f"  FAIL {failure['code']}: {failure['message']}")
    print(f"\n{RAM_NOTE}")
    for test in results["native_tests"]:
        state = "PASS" if test["passed"] else "FAIL"
        print(f"native test {test['name']}: {state}")
        if test["output"]:
            for line in test["output"].splitlines():
                print(f"    {line}")
    print(f"\nresult: {results['status']}"
          + (f" ({len(results['flags'])} flag(s))" if results["flags"] else ""))
    for failure in results["failures"]:
        print(f"  FAIL {failure['code']}: {failure['message']}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", default=None,
                        help="isolated make BUILD_DIR (default .build/snowfox-check)")
    parser.add_argument("--skip-build", action="store_true",
                        help="reuse artifacts already in the build directory")
    parser.add_argument("--skip-native", action="store_true",
                        help="skip the native host tests")
    parser.add_argument("--json", default=None,
                        help="also write the machine-readable results to PATH")
    args = parser.parse_args(argv)

    root = repo_root()
    build_dir = Path(args.build_dir) if args.build_dir else root / ".build" / "snowfox-check"
    if not build_dir.is_absolute():
        build_dir = root / build_dir
    results = {"schema": RESULTS_SCHEMA, "started": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
               "board": BOARD, "build_dir": str(build_dir),
               "status": "FAIL", "failures": [], "flags": [],
               "targets": [], "native_tests": []}
    try:
        toolchain = discover_toolchain(root)
        results["environment"] = {"git": git_state(root),
                                  "versions": tool_versions(toolchain, root),
                                  "toolchain": {key: str(value)
                                                for key, value in toolchain.items()}}
        results["failures"].extend(
            patch_failures(results["environment"]["git"]["submodule"]["patches"]))
        budget = load_budget(root)
        results["budget"] = {"path": str(root / "tools" / "snowfox" / "budget.json"),
                             "version": budget["version"],
                             "reference": budget.get("reference", {})}
        for keymap, spec in TARGETS.items():
            target_name = f"{BOARD}:{keymap}"
            entry = budget["targets"][target_name]
            record = {"target": target_name, "via": spec["via"],
                      "reused_artifacts": bool(args.skip_build)}
            try:
                artifacts = build_target(toolchain, root, keymap, build_dir,
                                         args.skip_build)
                record["artifacts"] = artifacts
                check = image_check(toolchain, root, artifacts["elf"]["path"],
                                    artifacts["bin"]["path"], spec["via"])
                record["image_check"] = check
                if not check["passed"]:
                    raise CheckError("check_image.py rejected the image: "
                                     + check["output"], category="invalid-image")
                facts = analyze_image(toolchain, root, artifacts)
                record["facts"] = facts
                failures, flags = evaluate(facts, entry)
                record["budget"] = entry
                record["failures"] = failures
                record["flags"] = flags
                results["failures"].extend(
                    {**f, "target": target_name} for f in failures)
                results["flags"].extend({**f, "target": target_name} for f in flags)
            except CheckError as error:
                record["failures"] = [{"code": error.category, "message": str(error)}]
                record["flags"] = []
                results["failures"].append(
                    {"code": error.category, "message": str(error), "target": target_name})
            results["targets"].append(record)
        if not args.skip_native:
            results["native_tests"] = run_native_tests(root, toolchain,
                                                       build_dir / "native")
            for test in results["native_tests"]:
                if not test["passed"]:
                    results["failures"].append(
                        {"code": "native-test-failed", "target": test["name"],
                         "message": test["output"] or "native test failed"})
        results["status"] = "FAIL" if results["failures"] else "PASS"
    except CheckError as error:
        results["failures"].append({"code": error.category, "message": str(error)})
    except (OSError, json.JSONDecodeError) as error:
        results["failures"].append({"code": "missing-evidence", "message": str(error)})

    results["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S%z")
    build_dir.mkdir(parents=True, exist_ok=True)
    results_path = build_dir / "results.json"
    results_path.write_text(json.dumps(results, indent=2) + "\n")
    if args.json:
        Path(args.json).write_text(json.dumps(results, indent=2) + "\n")
    print_report(results)
    print(f"results: {results_path}")
    return 0 if results["status"] == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
