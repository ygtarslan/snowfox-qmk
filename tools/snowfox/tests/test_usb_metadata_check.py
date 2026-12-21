# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture tests for tools/snowfox/usb_metadata_check.py, the Phase 10.1 USB
report metadata const opt-in and the Phase 10.2 bounded report-data capacity.

Placement fixtures are tiny Cortex-M0 ELFs built by the discovered Arm
toolchain into temporary directories (never flashed). They carry the real
symbol/file/section shape of usb_endpoints.c and usb_report_handling.c:
interface lookup table, endpoint arrays with packet/queue fields, const/mutable
storage descriptors, report pointer arrays, mutable/const report objects for
both 32-byte Snowfox and 64-byte full-size layouts, and the two writable
scratch reports. Negative controls cover accidental report objects in flash,
non-opted-in mutable metadata, wrong callback targets, wrong report IDs or
lengths, merged report pointers, broken interface mapping, missing scratch
reports and mutated endpoint packet/queue fields.

The compiler tests build small translation units against production headers
with metadata const on/off and 32/64-byte capacity, verify the compiled Arm
endpoint/report field offsets against the real ChibiOS headers, exercise the
oversized-capacity compile failure and compile/run the native report harness
at both capacities.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check  # noqa: E402
import usb_metadata_check as umc  # noqa: E402

REPO_ROOT = check.repo_root()
TOOLS = REPO_ROOT / "tools" / "snowfox"
SUPPORT = TOOLS / "test_usb_report_handling.d"

IN_ENDPOINT_FIELDS = (
    ("in_maxsize", struct.Struct("<H"), 32, 48, "endpoint_in_packet_size"),
    ("buffer_size", struct.Struct("<I"), 32, 48, "endpoint_in_queue_buffer_size"),
    ("buffer_capacity", struct.Struct("<I"), 2, 3, "endpoint_in_queue_depth"),
)
IN_ENDPOINTS = (("default", 0, "shared", 1), ("via", 0, "shared", 3), ("via", 1, "raw", 1))

FIXTURE_LD = """
MEMORY {
    flash0 : org = 0x2000, len = 56k
    ram0   : org = 0x10000200, len = 7648
}
SECTIONS {
    .text : { *(.text*) } > flash0
    .rodata : { *(.rodata*) } > flash0
    .data : { *(.data*) } > ram0 AT> flash0
    .bss (NOLOAD) : { *(.bss*) *(COMMON) } > ram0
}
"""

CALLBACK_NAMES = (
    "usb_shared_get_report",
    "usb_shared_set_report",
    "usb_shared_reset_report",
    "usb_shared_set_idle_rate",
    "usb_shared_get_idle_rate",
    "usb_shared_idle_timer_elapsed",
    "usb_get_report",
    "usb_set_report",
    "usb_reset_report",
    "usb_set_idle_rate",
    "usb_get_idle_rate",
    "usb_idle_timer_elapsed",
)


def fixture_endpoints_source(keymap, *, opt_in=True, capacity=32,
                             report_in_flash=False, merged_reports=False,
                             wrong_raw_callback=False, wrong_lut=False,
                             scratch_count=2, descriptor_variant=0,
                             tracked=False, extra_in_pad=False):
    has_raw = keymap == "via"
    report_size = capacity + 12
    shared_ep = 3 if has_raw else 1
    report_size_const = capacity
    pointer_const = "const " if opt_in else ""
    storage_const = "const " if opt_in else ""
    lut_const = "const " if opt_in else ""
    nkro_const = "const " if report_in_flash else ""
    nkro_pointer = "(usb_fs_report_t *)&rep_nkro" if report_in_flash else "&rep_nkro"
    consumer_pointer = "&rep_sys" if merged_reports else "&rep_con"
    raw_get_report = "usb_shared_get_report" if wrong_raw_callback else "usb_get_report"
    # The S02 USB_IN_TRACKED_TRANSFERS layout inserts tx_epoch/tx_completed
    # before report_storage (stride 148, report_storage at 144). The pre-S02
    # layout keeps report_storage at 140 (stride 144). OUT is unaffected.
    # extra_in_pad forges an unknown 152-byte stride for the rejection test.
    if tracked:
        in_stride = 148
        storage_offset = 144
        in_tail = """
    uint32_t usb_requests_cb;
    uint8_t timed_out;
    uint16_t tx_epoch;
    uint16_t tx_completed;
    const void *report_storage;
"""
    elif extra_in_pad:
        in_stride = 152
        storage_offset = 148
        in_tail = """
    uint32_t pad3[2];
    uint32_t extra_pad[2];
    const void *report_storage;
"""
    else:
        in_stride = 144
        storage_offset = 140
        in_tail = """
    uint32_t pad3[2];
    const void *report_storage;
"""
    if has_raw:
        lut_entries = "[1] = 0, [0] = 1" if wrong_lut else "[0] = 0, [1] = 1"
    else:
        lut_entries = "[0] = 0"
    # The tool resolves callback names; give each function the matching
    # signature so the descriptor initializers are well-typed.
    funcs = []
    for name in CALLBACK_NAMES:
        if name.endswith("_reset_report") or name == "usb_reset_report":
            funcs.append(
                f"void {name}(usb_fs_report_t *const *reports) "
                f"{{ (void)reports; __asm__ volatile(\"\" ::: \"memory\"); }}"
            )
        elif name.endswith("_get_report") or name == "usb_get_report":
            funcs.append(
                f"bool {name}(usb_fs_report_t *const *reports, uint8_t id, usb_fs_report_t *out) "
                f"{{ (void)reports; (void)id; (void)out; __asm__ volatile(\"\" ::: \"memory\"); return true; }}"
            )
        elif name.endswith("_set_report") or name == "usb_set_report":
            funcs.append(
                f"void {name}(usb_fs_report_t *const *reports, const uint8_t *data, uint32_t length) "
                f"{{ (void)reports; (void)data; (void)length; __asm__ volatile(\"\" ::: \"memory\"); }}"
            )
        elif name.endswith("_set_idle_rate") or name == "usb_set_idle_rate":
            funcs.append(
                f"void {name}(usb_fs_report_t *const *reports, uint32_t id, uint8_t rate) "
                f"{{ (void)reports; (void)id; (void)rate; __asm__ volatile(\"\" ::: \"memory\"); }}"
            )
        else:
            funcs.append(
                f"uint32_t {name}(usb_fs_report_t *const *reports, uint32_t id) "
                f"{{ (void)reports; (void)id; __asm__ volatile(\"\" ::: \"memory\"); return 0; }}"
            )
    funcs.append('void usb_endpoint_in_tx_complete_cb(void) { __asm__ volatile("" ::: "memory"); }')
    funcs.append('void usb_endpoint_out_rx_complete_cb(void) { __asm__ volatile("" ::: "memory"); }')
    raw_block = ""
    raw_endpoint = ""
    raw_out_block = ""
    raw_out_buffer = ""
    if has_raw:
        raw_block = f"""
static usb_fs_report_t rep_raw = {{ .data = {{[0] = 0}}, .length = 32 }};
static usb_fs_report_t *{pointer_const} raw_reports[1] = {{ &rep_raw }};
static {storage_const} usb_report_storage_t raw_storage = {{
    .reports = raw_reports,
    .get_report = {raw_get_report},
    .set_report = usb_set_report,
    .reset_report = usb_reset_report,
    .set_idle = usb_set_idle_rate,
    .get_idle = usb_get_idle_rate,
    .idle_timer_elasped = usb_idle_timer_elapsed,
}};
"""
        raw_endpoint = f"""
    {{
        .ep_mode = 3, .in_cb = usb_endpoint_in_tx_complete_cb,
        .in_maxsize = 32, .out_maxsize = 0, .ep = 1,
        .buffer_capacity = 2, .buffer_size = 32, .buffer = raw_queue_buffer,
        .report_storage = &raw_storage,
    }},"""
        raw_out_buffer = "static uint8_t raw_out_queue_buffer[72] __attribute__((used));"
        raw_out_block = """
usb_endpoint_out_t usb_endpoints_out[1] = {
    {
        .ep_mode = 3, .out_cb = usb_endpoint_out_rx_complete_cb,
        .in_maxsize = 0, .out_maxsize = 32, .ep = 2,
        .buffer_capacity = 2, .buffer_size = 32, .buffer = raw_out_queue_buffer,
    },
};"""
    return f"""
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {{
    uint32_t idle_rate;
    uint32_t last_report;
    uint8_t  data[{capacity}];
    uint32_t length;
}} usb_fs_report_t;

typedef struct {{
    usb_fs_report_t *const *reports;
    bool (*get_report)(usb_fs_report_t *const *, uint8_t, usb_fs_report_t *);
    void (*set_report)(usb_fs_report_t *const *, const uint8_t *, uint32_t);
    void (*reset_report)(usb_fs_report_t *const *);
    void (*set_idle)(usb_fs_report_t *const *, uint32_t, uint8_t);
    uint32_t (*get_idle)(usb_fs_report_t *const *, uint32_t);
    uint32_t (*idle_timer_elasped)(usb_fs_report_t *const *, uint32_t);
}} usb_report_storage_t;

typedef struct {{
    uint32_t pad0[14];
    uint32_t ep_mode;
    uint32_t pad1;
    void (*in_cb)(void);
    void (*out_cb)(void);
    uint16_t in_maxsize;
    uint16_t out_maxsize;
    uint32_t pad2[9];
    uint32_t usbp;
    uint8_t ep;
    uint8_t ep_pad[3];
    uint32_t buffer_capacity;
    uint32_t buffer_size;
    uint8_t *buffer;
{in_tail}}} usb_endpoint_in_t;

typedef struct {{
    uint32_t pad0[14];
    uint32_t ep_mode;
    uint32_t pad1;
    void (*in_cb)(void);
    void (*out_cb)(void);
    uint16_t in_maxsize;
    uint16_t out_maxsize;
    uint32_t pad2[9];
    uint32_t usbp;
    uint8_t ep;
    uint8_t ep_pad[3];
    uint32_t buffer_capacity;
    uint32_t buffer_size;
    uint8_t *buffer;
    uint32_t pad3[1];
}} usb_endpoint_out_t;

typedef enum {{ USB_ENDPOINT_IN_SHARED = 0, USB_ENDPOINT_IN_RAW = 1 }} usb_endpoint_in_lut_t;

_Static_assert(sizeof(usb_fs_report_t) == {report_size}, "report size");
_Static_assert(sizeof(((usb_fs_report_t *)0)->data) == {report_size_const}, "data capacity");
_Static_assert(sizeof(usb_report_storage_t) == 28, "descriptor size");
_Static_assert(sizeof(usb_endpoint_in_t) == {in_stride}, "endpoint size");
_Static_assert(offsetof(usb_endpoint_in_t, report_storage) == {storage_offset}, "report_storage offset");
_Static_assert(sizeof(usb_endpoint_out_t) == 136, "out endpoint size");

{chr(10).join(funcs)}

static usb_fs_report_t rep_kbd = {{ .data = {{[0] = 1}}, .length = 9 }};
static usb_fs_report_t rep_sys = {{ .data = {{[0] = 3}}, .length = 3 }};
static usb_fs_report_t rep_con = {{ .data = {{[0] = 4}}, .length = 3 }};
static {nkro_const} usb_fs_report_t rep_nkro = {{ .data = {{[0] = 6}}, .length = 32 }};
static usb_fs_report_t *{pointer_const} shared_reports[9] = {{
    [1] = &rep_kbd,
    [3] = &rep_sys,
    [4] = {consumer_pointer},
    [6] = {nkro_pointer},
}};
static {storage_const} usb_report_storage_t shared_storage = {{
    .reports = shared_reports,
    .get_report = usb_shared_get_report,
    .set_report = usb_shared_set_report,
    .reset_report = usb_shared_reset_report,
    .set_idle = usb_shared_set_idle_rate,
    .get_idle = usb_shared_get_idle_rate,
    .idle_timer_elasped = usb_shared_idle_timer_elapsed,
}};
{raw_block}
static uint8_t shared_queue_buffer[72] __attribute__((used));
{('static uint8_t raw_queue_buffer[72] __attribute__((used));' if has_raw else '')}
{raw_out_buffer}
{lut_const} usb_endpoint_in_lut_t usb_endpoint_interface_lut[{2 if has_raw else 1}] = {{ {lut_entries} }};
usb_endpoint_in_t usb_endpoints_in[{2 if has_raw else 1}] = {{
    {{
        .ep_mode = 3, .in_cb = usb_endpoint_in_tx_complete_cb,
        .in_maxsize = 32, .out_maxsize = 0, .ep = {shared_ep},
        .buffer_capacity = 2, .buffer_size = 32, .buffer = shared_queue_buffer,
        .report_storage = &shared_storage,
    }},
    {raw_endpoint}
}};
{raw_out_block}
"""


def fixture_scratch_source(count=2, descriptor_variant=0, capacity=32):
    report_size = capacity + 12
    declarations = "\n".join(
        f"static usb_fs_report_t scratch_{chr(ord('a') + i)} "
        f"__attribute__((used));"
        for i in range(count)
    )
    return f"""
#include <stdint.h>
typedef struct {{
    uint32_t idle_rate;
    uint32_t last_report;
    uint8_t  data[{capacity}];
    uint32_t length;
}} usb_fs_report_t;
_Static_assert(sizeof(usb_fs_report_t) == {report_size}, "scratch report size");
static const uint32_t fixture_rodata_marker __attribute__((used)) = 0x12345678u;
const uint8_t SharedReport[2] = {{0x{0xB5 ^ descriptor_variant:02x}, 0x00}};
const uint8_t RawReport[2] = {{0x{0x22 ^ descriptor_variant:02x}, 0x00}};
{declarations}
"""


def build_fixture(work, toolchain, name, keymap, **options):
    work = Path(work) / name / keymap
    work.mkdir(parents=True, exist_ok=True)
    endpoints_c = work / "usb_endpoints.c"
    scr = work / "usb_report_handling.c"
    ld = work / "fixture.ld"
    endpoints_c.write_text(fixture_endpoints_source(keymap, **options))
    scr.write_text(fixture_scratch_source(
        options.get("scratch_count", 2), options.get("descriptor_variant", 0),
        options.get("capacity", 32)))
    ld.write_text(FIXTURE_LD)
    arm = toolchain["arm_bin"]
    env = {"PATH": str(arm)}
    out_dir = work / "build"
    out_dir.mkdir(exist_ok=True)
    objs = []
    for source in (endpoints_c, scr):
        obj = work / (source.stem + ".o")
        proc = subprocess.run(
            [str(arm / "arm-none-eabi-gcc"), "-mcpu=cortex-m0", "-mthumb",
             "-Os", "-fno-common", "-ffreestanding", "-nostdlib",
             "-ffunction-sections", "-fdata-sections",
             "-c", str(source), "-o", str(obj)],
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
        if proc.returncode != 0:
            raise RuntimeError(f"fixture compile failed:\n{proc.stdout}")
        objs.append(str(obj))
    elf = out_dir / f"kemove_snowfox_v1_5_{keymap}.elf"
    binary = out_dir / f"kemove_snowfox_v1_5_{keymap}.bin"
    proc = subprocess.run(
        [str(arm / "arm-none-eabi-gcc"), "-mcpu=cortex-m0", "-mthumb",
         "-nostdlib", f"-Wl,-T,{ld}", *objs, "-o", str(elf)],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    if proc.returncode != 0:
        raise RuntimeError(f"fixture link failed:\n{proc.stdout}")
    subprocess.run([str(arm / "arm-none-eabi-objcopy"), "-O", "binary",
                    str(elf), str(binary)], check=True, env=env)
    return out_dir


def compile_header_probe(toolchain, root, opt_in, work, capacity=None):
    """Compile a small TU against production usb_report_handling.h."""
    tag = f"{'on' if opt_in else 'off'}_{'default' if capacity is None else capacity}"
    source = Path(work) / f"probe_{tag}.c"
    data_capacity = capacity if capacity is not None else 64
    report_size = data_capacity + 12
    source.write_text(f"""
#include <stddef.h>
#include <stdint.h>
#include "usb_report_handling.h"

_Static_assert(sizeof(usb_fs_report_t) == {report_size}, "report size on Arm");
_Static_assert(sizeof(usb_report_storage_t) == 28, "descriptor size on Arm");
_Static_assert(_Alignof(usb_report_storage_t) == 4, "descriptor alignment");
_Static_assert(_Alignof(usb_fs_report_t) == 4, "report alignment");
_Static_assert(sizeof(((usb_fs_report_t *)0)->data) == {data_capacity}, "data capacity");
_Static_assert(offsetof(usb_fs_report_t, length) == {data_capacity + 8}, "length offset");

USB_REPORT_STORAGE_CONST usb_report_storage_t *const shared =
    QMK_USB_REPORT_STORAGE(&usb_shared_get_report,
                           &usb_shared_set_report,
                           &usb_shared_reset_report,
                           &usb_shared_get_idle_rate,
                           &usb_shared_set_idle_rate,
                           &usb_shared_idle_timer_elapsed,
                           9,
                           QMK_USB_REPORT_STROAGE_ENTRY(1, 9));
USB_REPORT_STORAGE_CONST usb_report_storage_t *const raw =
    QMK_USB_REPORT_STORAGE_DEFAULT(32);

void write_reports(void) {{
    usb_fs_report_t *report = shared->reports[1];
    report->data[0] = 1;
    report->length = 9;
    report->idle_rate = 4;
    report->last_report = 5;
    raw->reports[0]->data[0] = 0;
    raw->reports[0]->length = 32;
}}
""")
    arm = toolchain["arm_bin"]
    obj = source.with_suffix(".o")
    cmd = [str(arm / "arm-none-eabi-gcc"), "-mcpu=cortex-m0", "-mthumb",
           "-std=gnu11", "-Os", "-Wall", "-Wextra", "-Werror",
           "-Wcast-qual", "-Wdiscarded-qualifiers",
           f"-I{root / 'tmk_core/protocol/chibios'}",
           f"-I{root / 'keyboards/kemove/snowfox/v1_5'}",
           f"-I{root}", f"-I{SUPPORT}",
           "-c", str(source), "-o", str(obj)]
    if opt_in:
        cmd.insert(1, "-DUSB_REPORT_METADATA_CONST=1")
    if capacity is not None:
        cmd.insert(1, f"-DUSB_FS_REPORT_DATA_CAPACITY={capacity}")
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, env={"PATH": str(arm)})
    if proc.returncode != 0:
        raise RuntimeError(f"header probe compile failed:\n{proc.stdout}")
    return umc.parse_elf(obj)


class FixtureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.root = REPO_ROOT
        try:
            cls.toolchain = check.discover_toolchain(cls.root)
        except check.CheckError as error:
            raise unittest.SkipTest(str(error))
        if not (cls.toolchain["arm_bin"] / "arm-none-eabi-gcc").is_file():
            raise unittest.SkipTest("Arm toolchain not found")
        cls.regions = umc.parse_ld_regions(cls.root)
        cls.work = tempfile.TemporaryDirectory(prefix="snowfox-usbmeta-")
        cls.workdir = Path(cls.work.name)
        cls.good = {
            keymap: build_fixture(cls.workdir, cls.toolchain, "good", keymap,
                                  capacity=32)
            for keymap in ("default", "via")
        }
        cls.fullsize = {
            keymap: build_fixture(cls.workdir, cls.toolchain, "fullsize", keymap,
                                  capacity=64)
            for keymap in ("default", "via")
        }
        cls.optout = {
            keymap: build_fixture(cls.workdir, cls.toolchain, "optout", keymap,
                                  opt_in=False, capacity=32)
            for keymap in ("default", "via")
        }
        cls.tracked = {
            keymap: build_fixture(cls.workdir, cls.toolchain, "tracked", keymap,
                                  capacity=32, tracked=True)
            for keymap in ("default", "via")
        }
        # (label, fixture dict, IN stride) for the two verified Arm layouts.
        cls.layout_sets = (
            ("pre-S02", cls.good, 144),
            ("S02-tracked", cls.tracked, 148),
        )

    @classmethod
    def tearDownClass(cls):
        cls.work.cleanup()

    def check(self, build_dir, keymap, reference=None, expected_capacity=32):
        return umc.check_target(build_dir, keymap, self.regions, reference,
                                expected_capacity=expected_capacity)

    def codes(self, target):
        result = {}
        for finding in target["findings"]:
            code = finding["code"]
            result[code] = result.get(code, True) and finding["passed"]
        return result

    def test_good_fixture_passes_both_targets(self):
        for keymap in ("default", "via"):
            with self.subTest(keymap=keymap):
                target = self.check(self.good[keymap], keymap)
                self.assertTrue(target["passed"], target["findings"])
                self.assertEqual(target["facts"]["candidate_bytes"],
                                 98 if keymap == "via" else 65)
                self.assertEqual(target["facts"]["report_layout"]["capacity"], 32)
                self.assertEqual(target["facts"]["report_layout"]["object_size"], 44)
                self.assertEqual(target["facts"]["report_layout"]["length_offset"], 40)
                self.assertTrue(all(f["passed"] for f in target["findings"]))
                facts = target["facts"]
                self.assertEqual(facts["endpoints"][0]["config"]["in_maxsize"], 32)
                self.assertEqual(facts["endpoints"][0]["config"]["buffer_size"], 32)
                self.assertEqual(facts["endpoints"][0]["config"]["buffer_capacity"], 2)
                if keymap == "via":
                    self.assertEqual(len(facts["endpoints"]), 2)
                    self.assertEqual(facts["endpoints"][1]["config"]["ep"], 1)
                    self.assertIsNotNone(facts["endpoints_out"])
                    self.assertEqual(facts["endpoints_out"]["entries"][0]["config"]["out_maxsize"], 32)

    def test_full_size_control_passes_both_targets(self):
        for keymap in ("default", "via"):
            with self.subTest(keymap=keymap):
                target = self.check(self.fullsize[keymap], keymap,
                                    expected_capacity=64)
                self.assertTrue(target["passed"], target["findings"])
                self.assertEqual(target["facts"]["candidate_bytes"],
                                 98 if keymap == "via" else 65)
                self.assertEqual(target["facts"]["report_layout"]["capacity"], 64)
                self.assertEqual(target["facts"]["report_layout"]["object_size"], 76)
                self.assertEqual(target["facts"]["report_layout"]["length_offset"], 72)
                # The same 64-byte fixture must fail the Snowfox 32-byte check.
                wrong = self.check(self.fullsize[keymap], keymap,
                                   expected_capacity=32)
                self.assertFalse(wrong["passed"])
                self.assertFalse(self.codes(wrong)["report_data_capacity"])

    def test_tracked_fixture_passes_both_targets(self):
        # The S02 USB_IN_TRACKED_TRANSFERS 148-byte IN layout must pass the
        # structural check with report_storage selected at 144.
        for keymap in ("default", "via"):
            with self.subTest(keymap=keymap):
                target = self.check(self.tracked[keymap], keymap)
                self.assertTrue(target["passed"], target["findings"])
                ep = target["facts"]["endpoints_in"]
                self.assertEqual(ep["stride"], 148)
                self.assertEqual(ep["layout"], "S02-tracked")
                self.assertTrue(ep["tracked"])
                self.assertEqual(ep["report_storage_offset"], 144)
                self.assertEqual(ep["size"], 148 * (2 if keymap == "via" else 1))
                # OUT is independent of the tracked opt-in.
                if keymap == "via":
                    self.assertEqual(target["facts"]["endpoints_out"]["stride"], 136)
                    self.assertEqual(len(target["facts"]["endpoints"]), 2)
                    self.assertEqual(target["facts"]["endpoints"][1]["config"]["ep"], 1)

    def test_original_fixed_offset_misparses_tracked(self):
        # Negative control for the reported defect: reading report_storage at
        # the pre-S02 offset 140 in a tracked (148 B) image lands on the
        # tx_epoch/tx_completed counters (zero at init), not a descriptor. The
        # updated checker must instead select offset 144 and resolve it.
        for keymap in ("default", "via"):
            with self.subTest(keymap=keymap):
                elf = umc.parse_elf(self.tracked[keymap] / f"kemove_snowfox_v1_5_{keymap}.elf")
                sym = umc.global_object(elf, "usb_endpoints_in")[0]
                data = umc.symbol_bytes(elf, sym)
                stride = 148
                for index in range(2 if keymap == "via" else 1):
                    entry = data[index * stride:(index + 1) * stride]
                    legacy_ptr = struct.unpack_from("<I", entry, 140)[0]
                    tracked_ptr = struct.unpack_from("<I", entry, 144)[0]
                    self.assertIsNone(umc.object_at(elf, legacy_ptr, "usb_endpoints.c", 28))
                    self.assertIsNotNone(umc.object_at(elf, tracked_ptr, "usb_endpoints.c", 28))

    def test_unknown_endpoint_stride_rejected(self):
        # An IN stride that is neither verified layout must be a clear error,
        # not a silent misparse. Forge a 152-byte stride by appending padding to
        # the symbol size is not possible without relinking, so build a fixture
        # whose IN struct has an extra dword (stride 152) and expect rejection.
        bad = build_fixture(self.workdir, self.toolchain, "unknown-stride", "default",
                            capacity=32, extra_in_pad=True)
        target = self.check(bad, "default")
        self.assertFalse(target["passed"])
        missing = [f for f in target["findings"] if f["code"] == "missing-evidence"]
        self.assertTrue(missing, target["findings"])
        self.assertIn("unknown usb_endpoint_in_t stride", missing[0]["message"])

    def test_opt_out_fixture_fails_placement(self):
        for keymap in ("default", "via"):
            with self.subTest(keymap=keymap):
                target = self.check(self.optout[keymap], keymap)
                self.assertFalse(target["passed"])
                codes = self.codes(target)
                self.assertFalse(codes["interface_lut_readonly_flash"])
                self.assertFalse(codes["storage_descriptor_readonly_flash"])
                self.assertFalse(codes["report_pointer_array_readonly_flash"])
                self.assertFalse(codes["all_metadata_readonly_flash"])
                # The semantic report graph still matches production shape.
                self.assertTrue(codes["report_initial_bytes"])

    def test_report_object_accidentally_in_flash_fails(self):
        bad = build_fixture(self.workdir, self.toolchain, "report-in-flash", "via",
                            report_in_flash=True)
        target = self.check(bad, "via")
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        self.assertFalse(codes["report_object_writable_ram"])
        self.assertTrue(codes["interface_lut_readonly_flash"])

    def test_merged_report_objects_fail(self):
        bad = build_fixture(self.workdir, self.toolchain, "merged-reports", "via",
                            merged_reports=True)
        target = self.check(bad, "via")
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        # One ID maps to the wrong object and two slots share an object.
        self.assertFalse(codes.get("distinct_report_objects", True))
        self.assertFalse(codes.get("report_id_length_bytes", True))

    def test_wrong_raw_callback_fails(self):
        bad = build_fixture(self.workdir, self.toolchain, "wrong-raw-callback", "via",
                            wrong_raw_callback=True)
        target = self.check(bad, "via")
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        self.assertFalse(codes.get("storage_descriptor_callbacks", True))
        self.assertFalse(codes.get("endpoint_role", True))
        self.assertFalse(codes.get("interface_to_endpoint_mapping", True))

    def test_wrong_interface_lut_fails(self):
        bad = build_fixture(self.workdir, self.toolchain, "wrong-lut", "via",
                            wrong_lut=True)
        target = self.check(bad, "via")
        self.assertFalse(target["passed"])
        self.assertFalse(self.codes(target).get("interface_to_endpoint_mapping", True))

    def test_missing_scratch_report_fails(self):
        bad = build_fixture(self.workdir, self.toolchain, "one-scratch", "default",
                            scratch_count=1)
        target = self.check(bad, "default")
        self.assertFalse(target["passed"])
        self.assertFalse(self.codes(target).get("scratch_reports_separate_writable", True))

    def test_reference_graph_match_and_ram_recovery(self):
        for keymap in ("default", "via"):
            with self.subTest(keymap=keymap):
                target = self.check(self.good[keymap], keymap,
                                    reference=self.optout[keymap])
                self.assertTrue(target["passed"], target["findings"])
                codes = self.codes(target)
                self.assertTrue(codes["reference_semantic_graph"])
                self.assertTrue(codes["reference_usb_descriptor_bytes"]
                                if "reference_usb_descriptor_bytes" in codes else True)
                ref = target["reference"]
                self.assertEqual(ref["symbol_ram_bytes_recovered"],
                                 98 if keymap == "via" else 65)
                self.assertLess(ref["section_deltas"][".data"], 0)
                self.assertGreater(ref["section_deltas"][".rodata"], 0)

    def test_reference_rejects_mutable_metadata(self):
        target = self.check(self.optout["via"], "via",
                            reference=self.optout["via"])
        self.assertFalse(target["passed"])
        self.assertFalse(self.codes(target)["all_metadata_readonly_flash"])

    def test_reference_cross_layout_match(self):
        # Current tracked (148) vs older pre-S02 (144) reference and the reverse:
        # the logical graph matches and only the 4-byte tracked stride delta is
        # reported as the intentional endpoint size change. OUT stays 136.
        for keymap in ("default", "via"):
            for current, reference, cur_stride, ref_stride in (
                    (self.tracked[keymap], self.good[keymap], 148, 144),
                    (self.good[keymap], self.tracked[keymap], 144, 148),
                    (self.tracked[keymap], self.tracked[keymap], 148, 148),
                    (self.good[keymap], self.good[keymap], 144, 144)):
                with self.subTest(keymap=keymap, cur=cur_stride, ref=ref_stride):
                    target = self.check(current, keymap, reference=reference)
                    self.assertTrue(target["passed"], target["findings"])
                    codes = self.codes(target)
                    self.assertTrue(codes["reference_semantic_graph"])
                    self.assertTrue(codes["reference_endpoint_sizes"])
                    ref = target["reference"]
                    self.assertEqual(ref["endpoint_layout_current"]["stride"], cur_stride)
                    self.assertEqual(ref["endpoint_layout_reference"]["stride"], ref_stride)
                    self.assertEqual(ref["endpoint_layout_current"]["out_stride"],
                                     136 if keymap == "via" else None)

    def test_reference_rejects_unexpected_stride_delta(self):
        # A stride change that is not the verified tracked delta must fail the
        # layout comparison. Forge an unknown 152-byte current against a 144 ref.
        bad = build_fixture(self.workdir, self.toolchain, "stride-delta-bad", "via",
                            capacity=32, extra_in_pad=True)
        target = self.check(bad, "via", reference=self.good["via"])
        self.assertFalse(target["passed"])
        # The unknown stride is rejected outright as missing evidence.
        self.assertTrue(any(f["code"] == "missing-evidence" for f in target["findings"]))

    def test_reference_logical_reports_across_capacities(self):
        for keymap in ("default", "via"):
            for current, reference, capacity, ref_capacity in (
                    (self.good[keymap], self.fullsize[keymap], 32, 64),
                    (self.fullsize[keymap], self.good[keymap], 64, 32)):
                with self.subTest(keymap=keymap, current=capacity):
                    target = self.check(current, keymap, reference=reference,
                                        expected_capacity=capacity)
                    self.assertTrue(target["passed"], target["findings"])
                    self.assertTrue(self.codes(target)["reference_semantic_graph"])
                    self.assertTrue(self.codes(target)["reference_usb_descriptor_bytes"])
                    ref = target["reference"]
                    self.assertEqual(ref["report_layout_current"]["capacity"], capacity)
                    self.assertEqual(ref["report_layout_reference"]["capacity"], ref_capacity)

    def _patched_fixture(self, keymap, label, offset, payload, *, sides=("elf", "bin"),
                         source=None):
        source = source if source is not None else self.good[keymap]
        dest = Path(tempfile.mkdtemp(prefix=f"snowfox-usbep-{keymap}-{label}-",
                                     dir=self.workdir))
        elf_name = f"kemove_snowfox_v1_5_{keymap}.elf"
        bin_name = f"kemove_snowfox_v1_5_{keymap}.bin"
        for name in (elf_name, bin_name):
            shutil.copyfile(source / name, dest / name)
        elf_path = dest / elf_name
        elf = umc.parse_elf(elf_path)
        sym = umc.global_object(elf, "usb_endpoints_in")[0]
        self.assertGreaterEqual(offset, 0)
        self.assertLessEqual(offset + len(payload), sym["size"])
        address = sym["value"] + offset
        sec = umc.section_containing(elf, sym["value"], sym["size"])
        elf_off = sec["offset"] + address - sec["addr"]
        seg = next(s for s in elf["segments"]
                   if s["vaddr"] <= address
                   and address + len(payload) <= s["vaddr"] + s["filesz"])
        bin_off = seg["paddr"] + address - seg["vaddr"] - umc.APP_START
        bin_path = dest / bin_name
        bin_data = bin_path.read_bytes()
        self.assertGreaterEqual(bin_off, 0)
        self.assertLessEqual(bin_off + len(payload), len(bin_data))
        self.assertEqual(elf["data"][elf_off:elf_off + len(payload)],
                         bin_data[bin_off:bin_off + len(payload)])
        for side, path, file_off in (("elf", elf_path, elf_off), ("bin", bin_path, bin_off)):
            if side not in sides:
                continue
            data = bytearray(path.read_bytes())
            data[file_off:file_off + len(payload)] = payload
            path.write_bytes(data)
        return dest

    def test_endpoint_field_mutations_fail(self):
        for label, fixtures, stride in self.layout_sets:
            for keymap, index, role, number in IN_ENDPOINTS:
                for field, layout, expected, changed, code in IN_ENDPOINT_FIELDS:
                    with self.subTest(layout=label, keymap=keymap, index=index, field=field):
                        offset = index * stride + umc.ENDPOINT_IN_OFFSETS[field]
                        bad = self._patched_fixture(keymap, f"{label}-{field}", offset,
                                                    layout.pack(changed), source=fixtures[keymap])
                        target = self.check(bad, keymap)
                        self.assertFalse(target["passed"])
                        failures = [f for f in target["findings"] if not f["passed"]]
                        self.assertEqual([f["code"] for f in failures], [code], failures)
                        self.assertIn(f"{keymap} IN[{index}] {role} endpoint {number}", failures[0]["message"])
                        self.assertIn(f"{field} observed {changed}, expected {expected}", failures[0]["message"])

    def test_one_sided_endpoint_mutations_fail(self):
        mismatch = "endpoint_array_bin_matches_elf"
        field, layout, _, changed, code = IN_ENDPOINT_FIELDS[0]
        for label, fixtures, stride in self.layout_sets:
            for keymap, index, _, _ in IN_ENDPOINTS:
                offset = index * stride + umc.ENDPOINT_IN_OFFSETS[field]
                for side, expected in (("bin", {mismatch}), ("elf", {mismatch, code})):
                    with self.subTest(layout=label, keymap=keymap, index=index, side=side):
                        bad = self._patched_fixture(keymap, f"{label}-{side}", offset,
                                                    layout.pack(changed), sides=(side,),
                                                    source=fixtures[keymap])
                        target = self.check(bad, keymap)
                        self.assertFalse(target["passed"])
                        failures = [f for f in target["findings"] if not f["passed"]]
                        self.assertEqual({f["code"] for f in failures}, expected, failures)

    def test_queue_backing_storage_checked_separately(self):
        offset = umc.ENDPOINT_IN_OFFSETS["buffer"]
        bad = self._patched_fixture("default", "missing-buffer", offset, struct.pack("<I", 0))
        target = self.check(bad, "default")
        self.assertFalse(target["passed"])
        failures = [f for f in target["findings"] if not f["passed"]]
        self.assertEqual([f["code"] for f in failures], ["endpoint_in_queue_storage"], failures)
        self.assertIn("expected 72 B in writable RAM", failures[0]["message"])

    def test_oversized_report_capacity_probe_fails(self):
        # Exercise the production usb_endpoints.c compile-time assertions
        # with the host stub headers: capacity 31 is below the 32-byte NKRO
        # and Raw HID reports enabled by the Snowfox configuration.
        cc = shutil.which("cc")
        if cc is None:
            self.skipTest("host cc not available")
        probe = self.workdir / "oversized-endpoints.c"
        probe.write_text("""
#include "config.h"
#undef USB_FS_REPORT_DATA_CAPACITY
#define USB_FS_REPORT_DATA_CAPACITY 31
#define SHARED_EP_ENABLE 1
#define KEYBOARD_SHARED_EP 1
#define EXTRAKEY_ENABLE 1
#define NKRO_ENABLE 1
#define RAW_ENABLE 1
#include "usb_endpoints.c"
int main(void) { return 0; }
""")
        proc = subprocess.run(
            [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
             f"-I{REPO_ROOT / check.BOARD_DIR}", f"-I{REPO_ROOT}",
             f"-I{REPO_ROOT / 'tmk_core/protocol/chibios'}",
             f"-I{SUPPORT}", str(probe), "-o", str(self.workdir / "oversized")],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True)
        self.assertNotEqual(proc.returncode, 0, proc.stdout)
        self.assertIn("exceeds USB_FS_REPORT_DATA_CAPACITY", proc.stdout)

    def test_descriptor_byte_change_fails_reference(self):
        changed = build_fixture(self.workdir, self.toolchain, "descriptor-change", "default",
                                descriptor_variant=1)
        target = self.check(changed, "default", reference=self.good["default"])
        self.assertFalse(target["passed"])
        codes = self.codes(target)
        self.assertFalse(codes.get("reference_usb_descriptor_bytes", True))
        self.assertTrue(codes["reference_semantic_graph"])

    def _run_native_harness(self, tag, extra_flags=()):
        cc = shutil.which("cc")
        if cc is None:
            self.skipTest("host cc not available")
        binary = self.workdir / f"native-usb-report-handling-{tag}"
        proc = subprocess.run(
            [cc, "-std=c11", "-Wall", "-Wextra", "-Werror",
             *extra_flags,
             f"-I{REPO_ROOT / check.BOARD_DIR}", f"-I{REPO_ROOT}",
             f"-I{SUPPORT}", str(TOOLS / "test_usb_report_handling.c"),
             "-o", str(binary)],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout)
        run = subprocess.run([str(binary)], cwd=self.root,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             text=True)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertIn("Snowfox USB report handling checks passed.", run.stdout)

    def test_native_harness_compiles_production_sources(self):
        harness = (TOOLS / "test_usb_report_handling.c").read_text()
        self.assertIn('#include "../../tmk_core/protocol/chibios/usb_driver.c"', harness)
        self.assertIn('#include "../../tmk_core/protocol/chibios/usb_report_handling.c"', harness)
        self.assertIn("USB_REPORT_METADATA_CONST", harness)
        for name in ("ch.h", "hal.h", "hal_buffers.h", "usb_descriptor.h", "report.h"):
            self.assertTrue((SUPPORT / name).is_file(), name)
        self._run_native_harness("32")

    def test_native_harness_full_capacity_control(self):
        # The original 64-byte non-opted-in path keeps full capacity.
        self._run_native_harness("64", ("-DUSB_REPORT_TEST_CAPACITY=64",))

    def test_compiler_probe_opt_in_and_off(self):
        probe_work = self.workdir / "probe"
        probe_work.mkdir(exist_ok=True)
        cases = (
            (True, 32, 44),    # Snowfox opt-in
            (True, None, 76),  # metadata opt-in, default 64 B capacity
            (False, None, 76), # non-opted-in default path
        )
        for opt_in, capacity, report_size in cases:
            with self.subTest(opt_in=opt_in, capacity=capacity):
                elf = compile_header_probe(self.toolchain, self.root, opt_in,
                                           probe_work, capacity=capacity)
                objs = [s for s in elf["symbols"]
                        if s["type"] == umc.STT_OBJECT
                        and s["size"] in (28, 36, 4, report_size)
                        and s["name"].startswith("__compound_literal")]
                descriptors = [s for s in objs if s["size"] == 28]
                arrays = [s for s in objs if s["size"] in (36, 4)]
                reports = [s for s in objs if s["size"] == report_size]
                self.assertEqual(len(descriptors), 2)
                self.assertEqual(len(arrays), 2)
                self.assertGreaterEqual(len(reports), 2)
                for sym in descriptors + arrays:
                    sec = elf["sections"][sym["shndx"]]
                    writable = bool(sec["flags"] & umc.SHF_WRITE)
                    if opt_in:
                        self.assertFalse(writable, (sym["name"], sec["name"]))
                        self.assertTrue(sec["name"].startswith(".rodata"),
                                        (sym["name"], sec["name"]))
                    else:
                        self.assertTrue(writable, (sym["name"], sec["name"]))
                        self.assertTrue(sec["name"].startswith(".data"),
                                        (sym["name"], sec["name"]))
                for sym in reports:
                    sec = elf["sections"][sym["shndx"]]
                    self.assertTrue(bool(sec["flags"] & umc.SHF_WRITE),
                                    (sym["name"], sec["name"]))
                    self.assertTrue(sec["name"].startswith(".data"),
                                    (sym["name"], sec["name"]))

    def _compile_layout_probe(self, tracked):
        # Verify the hard-coded Arm field offsets in usb_metadata_check.py
        # against the real production ChibiOS headers and board config, for one
        # IN layout. The OUT layout must be identical in both.
        layout = umc.ENDPOINT_IN_LAYOUTS[148 if tracked else 144]
        tag = "tracked" if tracked else "pre-s02"
        probe = self.workdir / f"layout-probe-{tag}.c"
        tracked_asserts = ""
        if tracked:
            tracked_asserts = f"""
_Static_assert(offsetof(usb_endpoint_in_t, tx_epoch) == {layout['tx_epoch']}, "tx_epoch offset");
_Static_assert(offsetof(usb_endpoint_in_t, tx_completed) == {layout['tx_completed']}, "tx_completed offset");
_Static_assert(sizeof(((usb_endpoint_in_t *)0)->tx_epoch) == 2, "tx_epoch width");
_Static_assert(sizeof(((usb_endpoint_in_t *)0)->tx_completed) == 2, "tx_completed width");
"""
        probe.write_text(f"""
#include <ch.h>
#include <hal.h>
#include <stddef.h>
#include "usb_driver.h"
_Static_assert(sizeof(usb_endpoint_in_t) == {layout['stride']}, "in stride");
_Static_assert(sizeof(usb_endpoint_out_t) == {umc.ENDPOINT_OUT_SIZE}, "out stride");
_Static_assert(_Alignof(usb_endpoint_in_t) == 4, "in alignment");
_Static_assert(_Alignof(usb_endpoint_out_t) == 4, "out alignment");
_Static_assert(offsetof(usb_endpoint_in_t, ep_config.ep_mode) == 56, "in mode");
_Static_assert(offsetof(usb_endpoint_in_t, ep_config.in_cb) == 64, "in cb");
_Static_assert(offsetof(usb_endpoint_in_t, ep_config.out_cb) == 68, "in out cb");
_Static_assert(offsetof(usb_endpoint_in_t, ep_config.in_maxsize) == {umc.ENDPOINT_IN_OFFSETS["in_maxsize"]}, "in max");
_Static_assert(sizeof(((usb_endpoint_in_t *)0)->ep_config.in_maxsize) == {IN_ENDPOINT_FIELDS[0][1].size}, "in max width");
_Static_assert(offsetof(usb_endpoint_in_t, ep_config.out_maxsize) == 74, "out max");
_Static_assert(offsetof(usb_endpoint_in_t, config.ep) == 116, "ep");
_Static_assert(offsetof(usb_endpoint_in_t, config.buffer_capacity) == {umc.ENDPOINT_IN_OFFSETS["buffer_capacity"]}, "cap");
_Static_assert(sizeof(((usb_endpoint_in_t *)0)->config.buffer_capacity) == {IN_ENDPOINT_FIELDS[2][1].size}, "cap width");
_Static_assert(offsetof(usb_endpoint_in_t, config.buffer_size) == {umc.ENDPOINT_IN_OFFSETS["buffer_size"]}, "size");
_Static_assert(sizeof(((usb_endpoint_in_t *)0)->config.buffer_size) == {IN_ENDPOINT_FIELDS[1][1].size}, "size width");
_Static_assert(offsetof(usb_endpoint_in_t, config.buffer) == 128, "buf");
_Static_assert(offsetof(usb_endpoint_in_t, report_storage) == {layout['report_storage']}, "storage");
{tracked_asserts}
_Static_assert(offsetof(usb_endpoint_out_t, ep_config.ep_mode) == 56, "out mode");
_Static_assert(offsetof(usb_endpoint_out_t, ep_config.in_cb) == 64, "out in cb");
_Static_assert(offsetof(usb_endpoint_out_t, ep_config.out_cb) == 68, "out cb");
_Static_assert(offsetof(usb_endpoint_out_t, ep_config.in_maxsize) == 72, "out in max");
_Static_assert(offsetof(usb_endpoint_out_t, ep_config.out_maxsize) == 74, "out out max");
_Static_assert(offsetof(usb_endpoint_out_t, config.ep) == 116, "out ep");
_Static_assert(offsetof(usb_endpoint_out_t, config.buffer_capacity) == 120, "out cap");
_Static_assert(offsetof(usb_endpoint_out_t, config.buffer_size) == 124, "out size");
_Static_assert(offsetof(usb_endpoint_out_t, config.buffer) == 128, "out buf");
_Static_assert(sizeof(usb_fs_report_t) == 44, "report size");
_Static_assert(sizeof(((usb_fs_report_t *)0)->data) == 32, "capacity");
_Static_assert(offsetof(usb_fs_report_t, length) == 40, "length offset");
""")
        include_dirs = (
            "keyboards/kemove/snowfox/v1_5",
            "tmk_core/protocol/chibios/lufa_utils",
            "lib/chibios-contrib/os/common/ext/CMSIS/LPC",
            "lib/chibios-contrib/os/common/startup/ARMCMx/devices/LPC11Uxx",
            "lib/chibios-contrib/os/hal/boards/LPC11U35_GENERIC",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/GPIO",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/SPI",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/STM",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/UART",
            "lib/chibios-contrib/os/hal/ports/LPC/LLD/USB",
            "lib/chibios-contrib/os/hal/ports/LPC/LPC11Uxx",
            "lib/chibios/os/common/ext/ARM/CMSIS/Core/Include",
            "lib/chibios/os/common/portability/GCC",
            "lib/chibios/os/common/ports/ARM-common",
            "lib/chibios/os/common/ports/ARMv6-M",
            "lib/chibios/os/hal/include",
            "lib/chibios/os/hal/osal/rt-nil",
            "lib/chibios/os/hal/ports/common/ARMCMx",
            "lib/chibios/os/license",
            "lib/chibios/os/oslib/include",
            "lib/chibios/os/rt/include",
            "platforms",
            "platforms/chibios",
            "platforms/chibios/boards/common/configs",
            "quantum",
            "quantum/rgb_matrix",
            "tmk_core/protocol",
            "tmk_core/protocol/chibios",
            ".",
        )
        defs = (
            "-DMCU_LPC", "-DCORTEX_M0", "-DMCU_LPC11Uxx",
            "-DQMK_MCU_CORTEX_M0", "-DQMK_MCU_LPC", "-DQMK_MCU_LPC11UXX",
            "-DPROTOCOL_CHIBIOS", "-DPLATFORM_SUPPORTS_SYNCHRONIZATION",
            "-DFIXED_CONTROL_ENDPOINT_SIZE=64", "-DCORTEX_USE_FPU=FALSE",
            "-DKEYBOARD_SHARED_EP", "-DEXTRAKEY_ENABLE", "-DNKRO_ENABLE",
            "-DSHARED_EP_ENABLE", "-DRAW_ENABLE", "-DNO_PRINT", "-DNO_DEBUG",
            "-DFIXED_NUM_CONFIGURATIONS=1", "-DMCU_FAMILY=LPC",
            "-DMCU_SERIES=LPC11Uxx", "-DMCU_ARCH=cortex-m0",
            "-DMCU_PORT_NAME=LPC",
        )
        if tracked:
            defs += ("-DUSB_IN_TRACKED_TRANSFERS",)
        arm = self.toolchain["arm_bin"]
        cmd = [str(arm / "arm-none-eabi-gcc"), "-mcpu=cortex-m0", "-mthumb",
               "-std=gnu11", "-Os", *defs,
               *(f"-I{self.root / d}" for d in include_dirs),
               "-include", str(self.root / check.BOARD_DIR / "config.h"),
               "-include", str(self.root / "platforms/chibios/config.h"),
               "-c", str(probe), "-o", str(probe.with_suffix(".o"))]
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, env={"PATH": str(arm)})
        self.assertEqual(proc.returncode, 0, proc.stdout)

    def test_compiled_layout_probe_matches_offsets(self):
        # Both verified IN layouts must compile from the production Arm headers
        # with the exact strides/offsets the checker hard-codes; OUT is the same.
        self._compile_layout_probe(tracked=False)
        self._compile_layout_probe(tracked=True)

    def test_cli_pass_fail_and_json(self):
        build = self.workdir / "cli-good"
        build.mkdir(exist_ok=True)
        for keymap in ("default", "via"):
            for ext in ("elf", "bin"):
                shutil.copyfile(self.good[keymap] / f"kemove_snowfox_v1_5_{keymap}.{ext}",
                                build / f"kemove_snowfox_v1_5_{keymap}.{ext}")
        json_out = build / "results.json"
        proc = subprocess.run(
            [sys.executable, str(TOOLS / "usb_metadata_check.py"),
             "--build-dir", str(build), "--json", str(json_out)],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True)
        self.assertEqual(proc.returncode, 0, proc.stdout)
        self.assertEqual(json.loads(json_out.read_text())["status"], "PASS")

        bad_build = self.workdir / "cli-bad"
        bad_build.mkdir(exist_ok=True)
        for keymap in ("default", "via"):
            src = self.optout[keymap] if keymap == "via" else self.good[keymap]
            for ext in ("elf", "bin"):
                shutil.copyfile(src / f"kemove_snowfox_v1_5_{keymap}.{ext}",
                                bad_build / f"kemove_snowfox_v1_5_{keymap}.{ext}")
        proc = subprocess.run(
            [sys.executable, str(TOOLS / "usb_metadata_check.py"),
             "--build-dir", str(bad_build)],
            cwd=self.root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            text=True)
        self.assertEqual(proc.returncode, 1, proc.stdout)

    def test_opt_in_sources_match(self):
        config = (self.root / check.BOARD_DIR / "config.h").read_text()
        self.assertIn("#define USB_REPORT_METADATA_CONST", config)
        self.assertIn("#define USB_FS_REPORT_DATA_CAPACITY 32", config)
        report_h = (self.root / "tmk_core/protocol/chibios/usb_report_handling.h").read_text()
        self.assertIn("#if defined(USB_REPORT_METADATA_CONST)", report_h)
        self.assertIn("USB_REPORT_STORAGE_CONST", report_h)
        self.assertIn("USB_REPORT_PTR_CONST", report_h)
        self.assertIn("#if !defined(USB_FS_REPORT_DATA_CAPACITY)", report_h)
        self.assertIn("data[USB_FS_REPORT_DATA_CAPACITY]", report_h)
        endpoints_h = (self.root / "tmk_core/protocol/chibios/usb_endpoints.h").read_text()
        self.assertIn("extern const usb_endpoint_in_lut_t usb_endpoint_interface_lut", endpoints_h)
        endpoints_c = (self.root / "tmk_core/protocol/chibios/usb_endpoints.c").read_text()
        self.assertIn("const usb_endpoint_in_lut_t usb_endpoint_interface_lut", endpoints_c)
        self.assertIn("USB_FS_REPORT_SIZE_FITS", endpoints_c)
        for feature in ("KEYBOARD_SHARED_EP", "MOUSE_SHARED_EP", "EXTRAKEY_ENABLE",
                        "PROGRAMMABLE_BUTTON_ENABLE", "NKRO_ENABLE", "JOYSTICK_SHARED_EP",
                        "DIGITIZER_SHARED_EP", "CONSOLE_ENABLE", "RAW_ENABLE",
                        "PLOVER_HID_ENABLE"):
            self.assertIn(feature, endpoints_c)
        driver_h = (self.root / "tmk_core/protocol/chibios/usb_driver.h").read_text()
        self.assertIn("USB_REPORT_STORAGE_CONST usb_report_storage_t *report_storage",
                      driver_h)
        handling_c = (self.root / "tmk_core/protocol/chibios/usb_report_handling.c").read_text()
        self.assertIn("length == 0 || length > sizeof((*reports)->data)", handling_c)
        self.assertIn("length == 0 || length > sizeof(((usb_fs_report_t *)0)->data)", handling_c)


if __name__ == "__main__":
    unittest.main()
