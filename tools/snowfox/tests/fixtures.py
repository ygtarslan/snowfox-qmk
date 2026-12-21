# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthetic Snowfox-shaped images for exercising the offline check offline.

The fixtures are tiny Cortex-M0 images that satisfy tools/snowfox/check_image.py
(vector checksum, periodic SysTick handler, USB descriptors, RAM bounds) so the
check pipeline can be tested at exact budget boundaries without touching the
real firmware or any device. They are built with the discovered Arm toolchain
into a temporary directory and are never flashed anywhere.
"""

import subprocess
from pathlib import Path

# Mirrors keyboards/kemove/snowfox/v1_5/ld/snowfox_app.ld.
RAM_ORIGIN = 0x10000200
RAM_BYTES = 7648
FLASH_ORIGIN = 0x2000
MAIN_STACK = 0x400
PROCESS_STACK = 0x800
DATA_BYTES = 4  # one initialized word, counted in RAM and in the flash LMA

# Real v0.9.8 descriptors (archived VIA image), so the fixtures present the
# same USB shape the checker expects.
DEVICE_DESCRIPTOR = bytes.fromhex(
    "12 01 00 02 00 00 00 40 a7 1e 05 90 98 00 01 02 03 01")
VIA_CONFIGURATION = bytes.fromhex(
    "09 02 42 00 02 01 00 a0 fa"
    " 09 04 00 00 01 03 01 01 00 09 21 11 01 00 01 22 b5 00"
    " 07 05 83 03 20 00 01"
    " 09 04 01 00 02 03 00 00 00 09 21 11 01 00 01 22 22 00"
    " 07 05 81 03 20 00 01 07 05 02 03 20 00 01")
DEFAULT_CONFIGURATION = bytes.fromhex(
    "09 02 22 00 01 01 00 a0 fa"
    " 09 04 00 00 01 03 01 01 00 09 21 11 01 00 01 22 b5 00"
    " 07 05 83 03 20 00 01")
RAW_REPORT = bytes.fromhex(
    "06 60 ff 09 61 a1 01 09 62 15 00 26 ff 00 95 20 75 08 81 02"
    " 09 63 15 00 26 ff 00 95 20 75 08 91 02 c0")


def _bytes_directive(blob):
    return "\n".join("    .byte " + ", ".join(f"0x{b:02x}" for b in blob[i:i + 8])
                     for i in range(0, len(blob), 8))


def _assembly(via, omit):
    systick_size = "" if "SysTick_Handler" in omit else \
        "    .size SysTick_Handler, . - SysTick_Handler\n"
    raw = f"""
    .global RawReport
    .type RawReport, %object
RawReport:
{_bytes_directive(RAW_REPORT)}
    .size RawReport, . - RawReport
""" if via else ""
    configuration = VIA_CONFIGURATION if via else DEFAULT_CONFIGURATION
    handlers = "".join(f"""
    .thumb_func
    .global {name}
    .type {name}, %function
{name}:
    bx lr
    .size {name}, . - {name}
""" for name in ("Reset_Handler", "NMI_Handler", "HardFault_Handler",
                 "MemManage_Handler", "BusFault_Handler", "UsageFault_Handler"))
    return f"""
    .syntax unified
    .cpu cortex-m0
    .thumb

    .section .vectors, "a", %progbits
    .word __process_stack_end__
    .word Reset_Handler + 1
    .word NMI_Handler + 1
    .word HardFault_Handler + 1
    .word MemManage_Handler + 1
    .word BusFault_Handler + 1
    .word UsageFault_Handler + 1
    .word Vector1C
    .word 0, 0, 0, 0, 0, 0, 0
    .word SysTick_Handler + 1
    .rept 32
    .word 0
    .endr

    .section .text, "ax", %progbits
{handlers}
    .thumb_func
    .global SysTick_Handler
    .type SysTick_Handler, %function
SysTick_Handler:
    bx lr
{systick_size}
    .section .rodata, "a", %progbits
    .global DeviceDescriptor
    .type DeviceDescriptor, %object
DeviceDescriptor:
{_bytes_directive(DEVICE_DESCRIPTOR)}
    .size DeviceDescriptor, . - DeviceDescriptor
    .global ConfigurationDescriptor
    .type ConfigurationDescriptor, %object
ConfigurationDescriptor:
{_bytes_directive(configuration)}
    .size ConfigurationDescriptor, . - ConfigurationDescriptor
{raw}
    .section .data, "aw", %progbits
    .word 0x12345678
"""


def _linker_script(flash_bytes, ram_free, omit, bss_gap):
    bss_size = RAM_BYTES - MAIN_STACK - PROCESS_STACK - DATA_BYTES - ram_free
    if bss_size < 0:
        raise ValueError("ram_free leaves no room for the fixture allocations")
    free_line = "" if "__ram0_free__" in omit else \
        "        __ram0_free__ = .;\n"
    return f"""
MEMORY {{
    flash0  : org = 0x{FLASH_ORIGIN:08x}, len = {flash_bytes}
    ram0    : org = 0x{RAM_ORIGIN:08x}, len = {RAM_BYTES}
}}
SECTIONS {{
    .vectors {FLASH_ORIGIN:#x} : {{ KEEP(*(.vectors)) }} > flash0
    .text : {{ *(.text*) }} > flash0
    .rodata : {{ *(.rodata*) }} > flash0
    .mstack (NOLOAD) : {{
        . = ALIGN(8);
        __main_stack_base__ = .;
        . += {MAIN_STACK};
        . = ALIGN(8);
        __main_stack_end__ = .;
    }} > ram0
    .pstack (NOLOAD) : {{
        . = ALIGN(8);
        __process_stack_base__ = .;
        . += {PROCESS_STACK};
        . = ALIGN(8);
        __process_stack_end__ = .;
    }} > ram0
    .data : ALIGN(4) {{
        __data_base__ = .;
        *(.data*)
        . = ALIGN(4);
        __data_end__ = .;
    }} > ram0 AT> flash0
    .gap (NOLOAD) : {{ . += __bss_gap__; }} > ram0
    .bss (NOLOAD) : ALIGN(4) {{
        __bss_base__ = .;
        . += {bss_size};
        *(.bss*) *(COMMON)
        __bss_end__ = .;
    }} > ram0
    .ram0_init : {{
        __ram0_init__ = .;
    }} > ram0 AT> flash0
    .ram0 (NOLOAD) : {{
        __ram0_clear__ = .;
        __ram0_noinit__ = .;
{free_line}    }} > ram0
    .heap (NOLOAD) : {{
        __heap_base__ = .;
        . = ORIGIN(ram0) + LENGTH(ram0);
        __heap_end__ = .;
    }} > ram0
    .tail : ALIGN(1) {{ BYTE(0); . += __tail_size__ - 1; }} > flash0
}}
__ram0_base__ = ORIGIN(ram0);
__ram0_end__ = ORIGIN(ram0) + LENGTH(ram0);
Vector1C = (0 - ((__process_stack_end__) + (Reset_Handler + 1) + (NMI_Handler + 1)
    + (HardFault_Handler + 1) + (MemManage_Handler + 1) + (BusFault_Handler + 1)
    + (UsageFault_Handler + 1)));
"""


def build_fixture(work, toolchain, *, via=False, flash_bytes=None, ram_free=520,
                  omit=(), bss_gap=0, flash_region=None):
    """Link one fixture image; return {'elf','bin','map','ld'} paths.

    flash_bytes pads the image to an exact binary length (two-pass link).
    flash_region enlarges the linker region so over-limit images can link.
    omit drops symbols/size directives to simulate missing evidence.
    """
    work = Path(work)
    work.mkdir(parents=True, exist_ok=True)
    stem = f"fixture-{'via' if via else 'default'}-{ram_free}-{flash_bytes or 'base'}-{bss_gap}"
    stem += "".join(f"-no-{name}" for name in sorted(omit))
    source = work / f"{stem}.S"
    ldscript = work / f"{stem}.ld"
    elf = work / f"{stem}.elf"
    binary = work / f"{stem}.bin"
    mapfile = work / f"{stem}.map"
    source.write_text(_assembly(via, set(omit)))
    region = flash_region if flash_region is not None else 57344
    ldscript.write_text(_linker_script(region, ram_free, set(omit), bss_gap))
    arm = toolchain["arm_bin"]
    env_path = str(arm)

    def link(tail):
        cmd = [str(arm / "arm-none-eabi-gcc"), "-mcpu=cortex-m0", "-mthumb",
               "-nostdlib", "-ffreestanding", "-fno-builtin",
               f"-Wl,-T,{ldscript}", f"-Wl,-Map,{mapfile}",
               f"-Wl,--defsym=__tail_size__={tail}",
               f"-Wl,--defsym=__bss_gap__={bss_gap}",
               str(source), "-o", str(elf)]
        proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, env={"PATH": env_path})
        if proc.returncode != 0:
            raise RuntimeError(f"fixture link failed:\n{proc.stdout}")
        subprocess.run([str(arm / "arm-none-eabi-objcopy"), "-O", "binary",
                        str(elf), str(binary)], check=True,
                       env={"PATH": env_path})

    link(1)
    if flash_bytes is not None:
        base = binary.stat().st_size - 1
        if flash_bytes < base:
            raise ValueError("fixture base image already exceeds flash_bytes")
        if flash_bytes != base:
            link(flash_bytes - base)
    return {"elf": elf, "bin": binary, "map": mapfile, "ld": ldscript}
