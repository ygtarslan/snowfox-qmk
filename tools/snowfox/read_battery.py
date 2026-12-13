#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read raw Snowfox battery ADC counts and collect unplugged samples over wired VIA."""

import argparse
import csv
import struct
import sys
import time

import hid


def query(device, command):
    request = (b"\x00" + command).ljust(33, b"\x00")
    if device.write(request) != len(request):
        raise RuntimeError("The VIA request was not sent in full")
    reply = device.read(32, timeout=1500)
    if len(reply) != 32 or reply[:len(command)] != command:
        raise RuntimeError("The keyboard did not answer the battery diagnostics request")
    return reply


def validate_adc(valid, average, minimum, maximum):
    if valid > 8:
        raise RuntimeError("Unexpected conversion count")
    if valid and not 0 <= minimum <= average <= maximum <= 1023:
        raise RuntimeError("Raw ADC counts are inconsistent")
    if not valid and (average, minimum, maximum) != (0xFFFF,) * 3:
        raise RuntimeError("Expected unavailable raw counts")


def battery_sample(device):
    reply = query(device, bytes((0x08, 0x00, 0x20)))
    revision, valid, vbus, average, minimum, maximum = struct.unpack_from(">BBBHHH", reply, 3)
    if revision not in (1, 2, 3) or vbus > 1 or (revision >= 2 and reply[12] > 1):
        raise RuntimeError("Unexpected battery diagnostics response")
    validate_adc(valid, average, minimum, maximum)
    pin = reply[12] if revision >= 2 else None
    bars, sag = reply[13:15] if revision == 3 else (None, None)
    return average, minimum, maximum, valid, vbus, pin, bars, sag


def read_battery(device):
    average, minimum, maximum, valid, vbus, pin, bars, sag = battery_sample(device)
    status = "VBUS " + ("present" if vbus else "absent")
    if pin is not None:
        status += f", PIO0_17={pin}"
    if bars is not None:
        status += f", cached bars {bars}, RGB sag estimate {sag} counts"
    if not valid:
        return f"ADC unavailable (0/8 conversions), {status}"
    return f"ADC {average} (min {minimum}, max {maximum}, {valid}/8 conversions), {status}"


def read_capture(device):
    command = bytes((0x08, 0x00, 0x21))
    reply = query(device, command + b"\xff")
    revision, state, count, capacity, interval = struct.unpack_from(">BBBBH", reply, 4)
    states = ("empty", "armed", "recording", "complete")
    if revision not in (1, 2) or state >= len(states) or not 0 <= count <= capacity <= 16:
        raise RuntimeError("Unexpected battery capture response")
    print(f"Capture {states[state]}, {count}/{capacity} samples, {interval} s interval", file=sys.stderr)
    writer = csv.writer(sys.stdout, lineterminator="\n")
    header = ("elapsed_seconds", "adc_average", "adc_minimum", "adc_maximum", "conversions", "rgb_brightness")
    writer.writerow(header + (("pio0_17",) if revision == 2 else ()))
    for index in range(count):
        reply = query(device, command + bytes((index,)))
        elapsed, average, minimum, maximum, valid, brightness = struct.unpack_from(">IHHHBB", reply, 4)
        validate_adc(valid, average, minimum, maximum)
        values = (elapsed, average if valid else "", minimum if valid else "", maximum if valid else "", valid, brightness)
        if revision == 2:
            if reply[16] > 1:
                raise RuntimeError("Unexpected PIO0_17 reading")
            values += (reply[16],)
        writer.writerow(values)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    operation = parser.add_mutually_exclusive_group()
    operation.add_argument("--count", type=int, default=1, help="Number of wired readings")
    operation.add_argument("--arm", action="store_true", help="Start a capture the next time USB is unplugged")
    operation.add_argument("--capture", action="store_true", help="Print the saved capture as CSV")
    parser.add_argument("--interval", type=int, help="Seconds between samples when arming, default 60")
    parser.add_argument("--period", type=float, default=1, help="Seconds between wired readings")
    parser.add_argument("--csv", action="store_true", help="Log wired readings with elapsed time as CSV")
    args = parser.parse_args()
    if args.count < 1:
        parser.error("--count must be at least one")
    if not 0.1 <= args.period <= 3600:
        parser.error("--period must be between 0.1 and 3600 seconds")
    if args.csv and (args.arm or args.capture):
        parser.error("--csv applies to wired readings")
    if args.interval is not None and (not args.arm or not 5 <= args.interval <= 3600):
        parser.error("--interval requires --arm and a value between 5 and 3600 seconds")
    devices = [
        device for device in hid.enumerate(0x1EA7, 0x9005)
        if device.get("bus_type") == hid.BusType.USB and (device["usage_page"], device["usage"]) == (0xFF60, 0x61)
    ]
    if len(devices) != 1:
        raise RuntimeError("Connect exactly one Snowfox via USB")
    if sys.platform == "darwin":
        hid.hidapi.hid_darwin_set_open_exclusive(0)
    with hid.Device(path=devices[0]["path"]) as device:
        if args.arm:
            interval = args.interval if args.interval is not None else 60
            query(device, bytes((0x07, 0x00, 0x21)) + interval.to_bytes(2, "big"))
            print(f"Armed at {interval} s intervals. Unplug USB within two minutes and leave the power switch on.")
        elif args.capture:
            read_capture(device)
        else:
            started = time.monotonic()
            writer = csv.writer(sys.stdout, lineterminator="\n") if args.csv else None
            if writer:
                writer.writerow(("elapsed_seconds", "adc_average", "adc_minimum", "adc_maximum",
                                 "conversions", "vbus", "pio0_17", "cached_bars", "rgb_sag_estimate"))
            for index in range(args.count):
                if index:
                    time.sleep(args.period)
                if writer:
                    average, minimum, maximum, valid, *state = battery_sample(device)
                    counts = (average, minimum, maximum) if valid else ("", "", "")
                    writer.writerow((round(time.monotonic() - started, 2), *counts, valid, *state))
                    sys.stdout.flush()
                else:
                    print(read_battery(device), flush=True)


if __name__ == "__main__":
    try:
        main()
    except (RuntimeError, hid.HIDException) as error:
        sys.exit(str(error))
