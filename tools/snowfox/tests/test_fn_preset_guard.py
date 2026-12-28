# SPDX-License-Identifier: GPL-2.0-or-later
"""S08 production-path regression: an explicit Fn preset apply must not change a
held key's release action.

Builds a native harness (fn_preset_guard_fixtures/build.py) that compiles the
REAL board VIA command path (via_board.c, fn_presets.c), the QMK action resolver
(action_layer.c), the real tapping state machine (action_tapping.c), modifier and
report state (action_util.c, report.c), the dynamic keymap / VIA dispatcher /
EEPROM-NVM stack, and the board IAP driver with a fake IAP perimeter. No device
I/O, flashing or live EEPROM writes; the matrix, IAP and host report sinks are
fake perimeters, while the guard decision and the release-action resolution are
production code.

The guarded build must pass; a negative-control build with the S08 input guard
removed from a private copy of via_board.c must FAIL, reproducing the original
held-modifier defect (press 0x00e1 -> release 0x0035 with healthy storage).

Run from the repository root:
    python3 -B -m unittest discover -s tools/snowfox/tests -p 'test_fn_preset_guard.py' -v
"""
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
FIXTURE = Path(__file__).resolve().parent / "fn_preset_guard_fixtures"
sys.path.insert(0, str(FIXTURE))
import build as guard_build  # noqa: E402


class FnPresetGuardTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if shutil.which("clang") is None:
            raise unittest.SkipTest("host clang is required for the guard harness")
        cls.tmp = tempfile.TemporaryDirectory(prefix="snowfox-fn-preset-guard-")
        cls.work = Path(cls.tmp.name)
        cls.guard_bin = guard_build.build_harness(cls.work / "guarded", REPO_ROOT, guard=True)
        cls.noguard_bin = guard_build.build_harness(cls.work / "noguard", REPO_ROOT, guard=False)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def _run(self, binary):
        proc = subprocess.run([str(binary)], cwd=REPO_ROOT,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        return proc.returncode, proc.stdout

    def test_guarded_apply_preserves_held_release(self):
        code, out = self._run(self.guard_bin)
        self.assertEqual(code, 0, out[-4000:])
        self.assertIn("S08 fn-preset apply guard checks passed.", out)
        # Held Shift + explicit Classic/Enhanced: rejected, release unchanged, 0 writes.
        self.assertIn("held-classic press=00e1 release=00e1 reply=ff writes=0", out)
        self.assertIn("held-enhanced press=00e1 release=00e1 reply=ff writes=0", out)
        # Clean retry after release is accepted and touches only Fn cells.
        self.assertIn("retry-classic writes=142 fn_diff=142 nonfn_diff=0", out)
        # A real pending tap (buffered release) blocks the apply.
        self.assertIn("pending-tap reply=ff writes=0 pending=1", out)
        self.assertIn("oversized-bulk refused=4 writes=0", out)
        # Negative control within the harness: unguarded direct apply strands Shift.
        self.assertIn("unguarded-apply press=00e1 release=0035", out)

    def test_original_behavior_fails_the_regression(self):
        # Removing the S08 guard reproduces the reported defect: the explicit VIA
        # apply rewrites the held Fn cell and the release resolves the replacement.
        code, out = self._run(self.noguard_bin)
        self.assertNotEqual(code, 0, "no-guard harness must fail the regression")
        self.assertIn("held-classic press=00e1 release=0035", out)
        self.assertIn("GUARD CHECK failed", out)


if __name__ == "__main__":
    unittest.main()