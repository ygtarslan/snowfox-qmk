#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check that a Snowfox application image matches its ELF and fits the USB loader."""

import argparse
import hashlib
from pathlib import Path
import struct
import subprocess
import tempfile

APP_START = 0x2000
FLASH_END = 0x10000
RAM_START = 0x10000200
RAM_END = 0x10001FE0
USB_ID = (0x1EA7, 0x9005)


def verify(elf, binary, via):
    data = binary.read_bytes()
    if not 256 <= len(data) <= FLASH_END - APP_START:
        raise ValueError("Image is outside the loader's application size limit")

    with tempfile.TemporaryDirectory() as work:
        extracted = Path(work) / "application.bin"
        subprocess.run(["arm-none-eabi-objcopy", "-O", "binary", elf, extracted], check=True)
        if extracted.read_bytes() != data:
            raise ValueError("Image does not match the ELF")

    symbols = {}
    output = subprocess.check_output(["arm-none-eabi-nm", "-S", elf], text=True)
    for line in output.splitlines():
        fields = line.split()
        if len(fields) == 4:
            address, length, _kind, name = fields
            symbols[name] = (int(address, 16), int(length, 16))
        elif len(fields) == 3:
            address, _kind, name = fields
            symbols[name] = (int(address, 16), 0)

    vectors = struct.unpack_from("<8I", data)
    stack, reset = vectors[:2]
    if sum(vectors) & 0xFFFFFFFF:
        raise ValueError("Application vector checksum is invalid")
    if not RAM_START < stack <= RAM_END or stack % 8:
        raise ValueError("Initial stack is outside the application RAM")
    if not reset & 1 or reset - 1 != symbols["Reset_Handler"][0]:
        raise ValueError("Reset vector is missing or does not select Thumb mode")
    if not APP_START <= reset - 1 < APP_START + len(data):
        raise ValueError("Reset vector points outside the application")
    systick_address, systick_size = symbols["SysTick_Handler"]
    systick_vector = struct.unpack_from("<I", data, 15 * 4)[0]
    if not systick_size or systick_vector != systick_address | 1:
        raise ValueError("LPC11U35 application needs a linked periodic SysTick handler")

    def descriptor(name):
        address, length = symbols[name]
        offset = address - APP_START
        if not 0 <= offset < offset + length <= len(data):
            raise ValueError(f"{name} lies outside the application")
        return data[offset:offset + length]

    device = descriptor("DeviceDescriptor")
    if device[:2] != bytes([18, 1]) or struct.unpack_from("<HH", device, 8) != USB_ID:
        raise ValueError("Unexpected USB device descriptor")
    configuration = descriptor("ConfigurationDescriptor")
    if configuration[:2] != bytes([9, 2]) or int.from_bytes(configuration[2:4], "little") != len(configuration):
        raise ValueError("Invalid USB configuration descriptor")
    endpoints = set()
    interfaces = []
    position = 0
    while position < len(configuration):
        length, kind = configuration[position:position + 2]
        if length < 2 or position + length > len(configuration):
            raise ValueError("Truncated USB descriptor")
        item = configuration[position:position + length]
        if kind == 4:
            interfaces.append((item[5], item[6], item[7]))
        elif kind == 5:
            endpoints.add((item[2] >> 7, int.from_bytes(item[4:6], "little")))
            if not 1 <= (item[2] & 15) <= 4 or item[3] != 3:
                raise ValueError("Unexpected LPC11U35 interrupt endpoint")
        position += length

    if interfaces != ([(3, 1, 1), (3, 0, 0)] if via else [(3, 1, 1)]):
        raise ValueError("Expected a boot keyboard and, for VIA, a Raw HID interface")
    if via and ((0, 32) not in endpoints or bytes.fromhex("06 60 ff 09 61") not in descriptor("RawReport")):
        raise ValueError("Expected the VIA Raw HID report and 32-byte OUT endpoint")

    ram_free = RAM_END - symbols["__ram0_free__"][0]
    if ram_free <= 0 or symbols["__ram0_end__"][0] != RAM_END:
        raise ValueError("Invalid application RAM bounds")
    print(f"{binary.name}: {len(data):,} bytes at 0x{APP_START:04X}, {ram_free:,} bytes of RAM outside static allocations and stacks")
    print(f"SHA-256 {hashlib.sha256(data).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf", type=Path)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--via", action="store_true")
    arguments = parser.parse_args()
    try:
        verify(arguments.elf, arguments.binary, arguments.via)
    except (ValueError, KeyError) as error:
        parser.exit(1, f"Image verification failed: {error}\n")


if __name__ == "__main__":
    main()
