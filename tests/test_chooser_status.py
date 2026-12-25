"""The machine chooser's status bar follows the session (deploy/farstation/farpoint-chooser)."""

import importlib.machinery
import importlib.util
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
try:
    loader = importlib.machinery.SourceFileLoader("farpoint_chooser", str(ROOT / "deploy/farstation/farpoint-chooser"))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    chooser = importlib.util.module_from_spec(spec)
    loader.exec_module(chooser)
except (ImportError, ValueError) as e:   # no GTK 3 bindings here
    chooser = None
    reason = str(e)


@unittest.skipIf(chooser is None, "GTK 3 bindings missing")
class SessionTextTest(unittest.TestCase):
    def text(self, active, state):
        return chooser.session_text("workstation", active, state)

    def test_while_the_session_runs(self):
        self.assertEqual(self.text("activating", ""), ("Connecting to workstation... (Ctrl+Alt+Shift+Esc in the session comes back here)", False))
        self.assertEqual(self.text("active", "starting")[1], False)
        self.assertIn("Waking workstation", self.text("active", "waking")[0])
        self.assertIn("In a session with workstation", self.text("active", "running")[0])
        self.assertIn("reconnecting", self.text("active", "reconnecting")[0])

    def test_after_disconnecting_it_no_longer_says_connecting(self):
        text, finished = self.text("inactive", "ended")
        self.assertEqual(text, "The session with workstation ended.")
        self.assertTrue(finished)
        self.assertTrue(self.text("inactive", "")[1])            # gone without a word: ended too
        self.assertNotIn("Connecting", self.text("inactive", "running")[0])   # killed mid-session

    def test_errors_carry_the_reason(self):
        text, finished = self.text("failed", "error: no monitors connected")
        self.assertEqual(text, "The session with workstation ended: no monitors connected")
        self.assertTrue(finished)
        self.assertTrue(self.text("failed", "")[1])


if __name__ == "__main__":
    unittest.main()
