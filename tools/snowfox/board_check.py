#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Typing check on the real keyboard. Run it in a terminal after every flash.

Fake tests cannot prove what the cable, radio and switches do. This asks you to
type one sentence in each situation and compares it letter by letter. It talks
to no device and changes nothing.
"""
from collections import Counter
import sys

SENTENCE = "the quick brown fox jumps over the lazy dog"
STEPS = (
    ("Cable in. Type the line.", "cable"),
    ("Unplug the cable. Wait for Bluetooth. Type the line.", "bluetooth"),
    ("Plug in and unplug 3 times. Leave it unplugged. Type the line.", "replug"),
    ("Wait 10 seconds without typing. Type the line.", "after a pause"),
    ("Plug the cable in again. Type the line.", "cable again"),
)


def problems(typed):
    """What differs from the sentence, as short words. Empty means a match."""
    typed = typed.strip()
    if typed == SENTENCE:
        return []
    want, got = Counter(SENTENCE), Counter(typed)
    found = []
    if want - got:
        found.append("lost: " + " ".join(sorted((want - got).elements())))
    if got - want:
        found.append("extra: " + " ".join(sorted((got - want).elements())))
    return found or ["wrong order"]


def run(ask, say):
    failed = 0
    say(f"Line to type:\n\n    {SENTENCE}\n")
    for text, name in STEPS:
        found = problems(ask(f"{text}\n> "))
        failed += bool(found)
        say(f"  {'FAIL' if found else 'PASS'} {name} {'; '.join(found)}".rstrip())
    wake = ask("Cable in. Put the computer to sleep, then press a key. Did it wake? [y/n] ")
    woke = wake.strip().lower().startswith("y")
    failed += not woke
    say(f"  {'PASS' if woke else 'FAIL'} wake")
    say("result: " + ("PASS" if not failed else f"FAIL ({failed})"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(run(input, print))
