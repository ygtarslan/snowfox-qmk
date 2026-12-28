# SPDX-License-Identifier: GPL-2.0-or-later
"""The owner's typing check must report lost and doubled letters."""
import sys
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import board_check  # noqa: E402


class BoardCheckTests(unittest.TestCase):
    def run_with(self, lines, wake="y"):
        answers = iter(list(lines) + [wake])
        said = []
        code = board_check.run(lambda _: next(answers), said.append)
        return code, "\n".join(said)

    def test_exact_lines_pass(self):
        code, said = self.run_with([board_check.SENTENCE] * len(board_check.STEPS))
        self.assertEqual(code, 0)
        self.assertIn("result: PASS", said)

    def test_the_recorded_lost_letters_fail(self):
        lines = [board_check.SENTENCE] * len(board_check.STEPS)
        lines[1] = "he uick rown ox ums ver he lay og"
        code, said = self.run_with(lines)
        self.assertEqual(code, 1)
        self.assertIn("FAIL bluetooth lost: b d f j o", said)

    def test_doubled_and_swapped_letters_fail(self):
        self.assertEqual(board_check.problems(board_check.SENTENCE + "g"), ["extra: g"])
        self.assertEqual(board_check.problems(board_check.SENTENCE.replace("the q", "teh q")), ["wrong order"])

    def test_no_wake_fails(self):
        code, _ = self.run_with([board_check.SENTENCE] * len(board_check.STEPS), wake="n")
        self.assertEqual(code, 1)


if __name__ == "__main__":
    unittest.main()
