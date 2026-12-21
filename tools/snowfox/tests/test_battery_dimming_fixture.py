# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture drift checks for the optional low-charge dimming test.

Reads only repository sources so it also works in a fresh checkout without a
pre-existing .build directory. Checks the default-off compile option, the
tunable defaults, the native LED/point fixture against keyboard.json and the
independent expected LED literals in the C test.
"""

import json
from pathlib import Path
import re
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
BOARD = REPO_ROOT / "keyboards/kemove/snowfox/v1_5"
CONFIG = BOARD / "config.h"
DIMMING_H = BOARD / "battery_dimming.h"
INDICATORS = BOARD / "indicators.c"
BOARD_JSON = BOARD / "keyboard.json"
SUPPORT = REPO_ROOT / "tools/snowfox/test_battery_dimming.d"
MAP_HEADER = SUPPORT / "board_led_map.h"
C_TEST = REPO_ROOT / "tools/snowfox/test_battery_dimming.c"
NO_LED = 255

EXPECTED_LITERALS = {
    "PHYSICAL_1": 1,
    "PHYSICAL_0": 10,
    "PROFILE_MAC": 15,
    "PROFILE_WINDOWS": 16,
    "ROW7_COL2": 26,
    "CAPS": 28,
    "Z": 42,
    "X": 43,
    "C": 44,
    "F_ROW": 60,
}


def parse_define(text, name):
    match = re.search(rf"#\s*define\s+{name}\s+(\d+)[uUlL]*\b", text)
    if not match:
        raise AssertionError(f"missing #define {name}")
    return int(match.group(1))


class DimmingConfigTests(unittest.TestCase):
    def test_compile_time_option_defaults_off(self):
        text = CONFIG.read_text()
        self.assertRegex(
            text,
            r"#\s*ifndef\s+SNOWFOX_LOW_BATTERY_DIMMING\s*\n"
            r"#\s*define\s+SNOWFOX_LOW_BATTERY_DIMMING\s+0\b",
        )
        header = DIMMING_H.read_text()
        self.assertRegex(header, r"#\s*ifndef\s+SNOWFOX_LOW_BATTERY_DIMMING")
        self.assertRegex(header, r"#\s*define\s+SNOWFOX_LOW_BATTERY_DIMMING\s+0\b")

    def test_tunables_and_fade_match_documented_defaults(self):
        text = DIMMING_H.read_text()
        one = parse_define(text, "SNOWFOX_DIM_ONE_BAR_CAP")
        two = parse_define(text, "SNOWFOX_DIM_TWO_BAR_CAP")
        release = parse_define(text, "SNOWFOX_DIM_RELEASE_BARS")
        fade = parse_define(text, "SNOWFOX_DIM_FADE_MS")
        self.assertEqual((one, two, release, fade), (96, 160, 7, 220))
        self.assertTrue(0 < one < two < 255)
        self.assertGreater(release, 2)
        indicators = INDICATORS.read_text()
        self.assertIn("BACKGROUND_FADE_MS = 220", indicators)
        self.assertEqual(fade, 220)


class DimmingFixtureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data = json.loads(BOARD_JSON.read_text())
        cls.layout = [tuple(e["matrix"]) for e in cls.data["rgb_matrix"]["layout"]]
        cls.entries = cls.data["rgb_matrix"]["layout"]

    def test_header_map_matches_keyboard_json(self):
        text = MAP_HEADER.read_text()
        rows = parse_define(text, "SNOWFOX_BOARD_MATRIX_ROWS")
        cols = parse_define(text, "SNOWFOX_BOARD_MATRIX_COLS")
        leds = parse_define(text, "SNOWFOX_BOARD_LED_COUNT")
        self.assertEqual((rows, cols, leds), (8, 9, 61))
        expected = [[NO_LED] * cols for _ in range(rows)]
        for index, entry in enumerate(self.entries):
            row, col = entry["matrix"]
            expected[row][col] = index
        parsed_rows = {}
        for match in re.finditer(
            r"#\s*define\s+SNOWFOX_BOARD_LED_ROW_(\d+)\s*\{([^}]*)\}", text
        ):
            values = []
            for token in match.group(2).split(","):
                token = token.strip()
                if token:
                    values.append(NO_LED if token == "NO_LED" else int(token, 0))
            parsed_rows[int(match.group(1))] = values
        self.assertEqual([parsed_rows[r] for r in range(rows)], expected)

        point_block = re.search(r"\.point\s*=\s*\{(.*?)\n\s*\},\n\s*\.flags", text, re.S)
        self.assertIsNotNone(point_block)
        points = [
            (int(x), int(y))
            for x, y in re.findall(r"\{\s*(\d+)\s*,\s*(\d+)\s*\}", point_block.group(1))
        ]
        self.assertEqual(points, [(e["x"], e["y"]) for e in self.entries])

        flags_block = re.search(r"\.flags\s*=\s*\{(.*?)\n\s*\},\n\};", text, re.S)
        self.assertIsNotNone(flags_block)
        flags = [int(v) for v in re.findall(r"\d+", flags_block.group(1))]
        self.assertEqual(flags, [e.get("flags", 4) for e in self.entries])

    def test_c_test_expected_led_literals_match_board(self):
        text = C_TEST.read_text()
        found = {
            name: int(value)
            for name, value in re.findall(r"EXPECTED_LED_([A-Z0-9_]+)\s*=\s*(\d+)", text)
        }
        for name, expected in EXPECTED_LITERALS.items():
            with self.subTest(name=name):
                self.assertEqual(found.get(name), expected)
        for name, coordinate in {
            "PHYSICAL_1": (0, 1),
            "PHYSICAL_0": (5, 1),
            "PROFILE_MAC": (1, 1),
            "PROFILE_WINDOWS": (1, 2),
            "ROW7_COL2": (7, 2),
            "CAPS": (2, 0),
            "Z": (3, 2),
            "X": (3, 3),
            "C": (3, 4),
            "F_ROW": (6, 7),
        }.items():
            with self.subTest(led=name):
                self.assertEqual(self.layout.index(coordinate), EXPECTED_LITERALS[name])


if __name__ == "__main__":
    unittest.main()
