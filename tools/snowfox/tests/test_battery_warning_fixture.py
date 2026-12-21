# SPDX-License-Identifier: GPL-2.0-or-later
"""Fixture drift checks for the native battery-warning integration test.

The C integration fixture (test_battery_warning_integration.d/board_led_map.h)
and the fake QMK matrix shape must match keyboards/kemove/snowfox/v1_5/
keyboard.json at v0.9.8 (8 x 9 matrix, 61 LEDs, 11 NO_LED holes). These checks
read only repository sources, so they work in a fresh checkout without any
pre-existing .build directory.

Run from the repository root:
    python3 -m unittest discover -s tools/snowfox/tests -v
"""

import json
from pathlib import Path
import re
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
BOARD_JSON = REPO_ROOT / "keyboards/kemove/snowfox/v1_5/keyboard.json"
SUPPORT_DIR = REPO_ROOT / "tools/snowfox/test_battery_warning_integration.d"
MAP_HEADER = SUPPORT_DIR / "board_led_map.h"
FAKE_QUANTUM = SUPPORT_DIR / "quantum.h"
C_TEST = REPO_ROOT / "tools/snowfox/test_battery_warning_integration.c"
NO_LED = 255

# Independent v0.9.8 destination expectations (not derived from the fixture).
EXPECTED_COORDINATES = {
    "PHYSICAL_1": ((0, 1), 1),
    "PROFILE_MAC": ((1, 1), 15),
    "PROFILE_WINDOWS": ((1, 2), 16),
    "ROW7_COL2": ((7, 2), 26),
    "CAPS": ((2, 0), 28),
    "Z": ((3, 2), 42),
    "X": ((3, 3), 43),
    "C": ((3, 4), 44),
    "F_ROW": ((6, 7), 60),
}


def board_model():
    data = json.loads(BOARD_JSON.read_text())
    rows = len(data["matrix_pins"]["rows"])
    cols = len(data["matrix_pins"]["cols"])
    layout = [tuple(entry["matrix"]) for entry in data["layouts"]["LAYOUT_60_ansi"]["layout"]]
    rgb_layout = [tuple(entry["matrix"]) for entry in data["rgb_matrix"]["layout"]]
    return data, rows, cols, layout, rgb_layout


def build_expected_map(rows, cols, rgb_layout):
    expected = [[NO_LED] * cols for _ in range(rows)]
    seen_indices = set()
    for index, (row, col) in enumerate(rgb_layout):
        if not (0 <= row < rows and 0 <= col < cols):
            raise AssertionError(f"layout coordinate {(row, col)} is out of bounds")
        if expected[row][col] != NO_LED:
            raise AssertionError(f"duplicate layout coordinate {(row, col)}")
        if index in seen_indices:
            raise AssertionError(f"duplicate LED index {index}")
        seen_indices.add(index)
        expected[row][col] = index
    if seen_indices != set(range(len(rgb_layout))):
        raise AssertionError("RGB LED indices are not contiguous from zero")
    return expected


def parse_int_define(text, name):
    match = re.search(rf"#\s*define\s+{name}\s+(\d+)", text)
    if not match:
        raise AssertionError(f"missing #define {name}")
    return int(match.group(1))


def parse_fixture_map():
    text = MAP_HEADER.read_text()
    rows = parse_int_define(text, "SNOWFOX_BOARD_MATRIX_ROWS")
    cols = parse_int_define(text, "SNOWFOX_BOARD_MATRIX_COLS")
    led_count = parse_int_define(text, "SNOWFOX_BOARD_LED_COUNT")
    parsed_rows = {}
    for match in re.finditer(
            r"#\s*define\s+SNOWFOX_BOARD_LED_ROW_(\d+)\s*\{([^}]*)\}", text):
        row_index = int(match.group(1))
        values = []
        for token in match.group(2).split(","):
            token = token.strip()
            if not token:
                continue
            values.append(NO_LED if token == "NO_LED" else int(token, 0))
        parsed_rows[row_index] = values
    if set(parsed_rows) != set(range(rows)):
        raise AssertionError(f"fixture rows {sorted(parsed_rows)} do not cover 0..{rows - 1}")
    matrix = [parsed_rows[row] for row in range(rows)]
    if any(len(row) != cols for row in matrix):
        raise AssertionError("fixture row width disagrees with SNOWFOX_BOARD_MATRIX_COLS")
    return rows, cols, led_count, matrix


class BoardMapFixtureTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.data, cls.rows, cls.cols, cls.layout, cls.rgb_layout = board_model()
        cls.expected = build_expected_map(cls.rows, cls.cols, cls.rgb_layout)
        cls.fixture_rows, cls.fixture_cols, cls.fixture_leds, cls.fixture = parse_fixture_map()

    def test_board_source_shape(self):
        self.assertEqual(self.rows, 8)
        self.assertEqual(self.cols, 9)
        self.assertEqual(len(self.rgb_layout), 61)
        self.assertEqual(len(set(self.rgb_layout)), 61)
        # Every physical key in the ANSI layout has exactly one LED entry and
        # the two layout arrays are in the same physical order.
        self.assertEqual(self.layout, self.rgb_layout)

    def test_named_v098_destinations_from_keyboard_json(self):
        for name, (coordinate, expected_index) in EXPECTED_COORDINATES.items():
            with self.subTest(name=name):
                self.assertEqual(self.rgb_layout.index(coordinate), expected_index)
                self.assertEqual(self.layout.index(coordinate), expected_index)
                self.assertEqual(self.expected[coordinate[0]][coordinate[1]], expected_index)
        # Physical `0` is the tenth digit after physical `1`.
        self.assertEqual(self.rgb_layout.index((5, 1)), 10)

    def test_fixture_shape_matches_keyboard_json(self):
        self.assertEqual(self.fixture_rows, self.rows)
        self.assertEqual(self.fixture_cols, self.cols)
        self.assertEqual(self.fixture_leds, len(self.rgb_layout))

    def test_fixture_map_matches_every_coordinate(self):
        self.assertEqual(self.fixture, self.expected)

    def test_no_led_holes_are_exact_and_unique(self):
        holes = {(row, col) for row in range(self.rows) for col in range(self.cols)
                 if (row, col) not in self.rgb_layout}
        expected_holes = {
            (3, 1), (4, 1), (4, 6), (4, 8), (5, 5),
            (6, 5), (6, 6), (6, 8), (7, 5), (7, 6), (7, 8),
        }
        self.assertEqual(holes, expected_holes)
        for row, col in holes:
            self.assertEqual(self.fixture[row][col], NO_LED)
        lit = [value for row in self.fixture for value in row if value != NO_LED]
        self.assertEqual(len(lit), 61)
        self.assertEqual(sorted(lit), list(range(61)))

    def test_fake_quantum_matrix_matches_board(self):
        text = FAKE_QUANTUM.read_text()
        self.assertEqual(parse_int_define(text, "MATRIX_ROWS"), self.rows)
        self.assertEqual(parse_int_define(text, "MATRIX_COLS"), self.cols)
        self.assertEqual(parse_int_define(text, "RGB_MATRIX_LED_COUNT"), len(self.rgb_layout))
        self.assertEqual(parse_int_define(text, "NO_LED"), NO_LED)

    def test_c_test_expected_led_literals_match_board(self):
        text = C_TEST.read_text()
        found = {name: int(value) for name, value in re.findall(
            r"EXPECTED_LED_([A-Z0-9_]+)\s*=\s*(\d+)", text)}
        for name, (_coordinate, expected_index) in EXPECTED_COORDINATES.items():
            with self.subTest(name=name):
                self.assertIn(name, found)
                self.assertEqual(found[name], expected_index)
        self.assertEqual(found.get("PHYSICAL_0"), 10)


if __name__ == "__main__":
    unittest.main()
