import unittest

from test.test_rop_eval._support import (
    check_arms,
    disable_faulthandler_watchdog,
)


def setUpModule():
    disable_faulthandler_watchdog()


class ArmSupportedTests(unittest.TestCase):
    # One arm or two for each kind of operand and state that the harness supports
    SUPPORTED = {
        "names": ("NamespaceRead.Name", "ImportFrom.From", "GlobalRead.Generic"),
        "constants": ("Const.Pool_T",),
        "spans": ("Build.Tuple", "BuildText.Join", "Move.Copy"),
        "iterator groups": ("ForIter.List", "IterOpen.Indexed", "Send.Generic"),
        "cells": ("CellRead.Get", "CellStore.Set"),
        "feedback entries": ("GetMethod.Generic", "Binary.Generic"),
        "call operands": ("Call.BuiltinFast_TT", "Call.BuiltinClass"),
        "the thread and the frame": ("Raise.Throw", "ExceptMatch.Match"),
    }

    def test_supported_operands_and_state(self):
        for kind, arms in self.SUPPORTED.items():
            for r in check_arms(self, arms, 4):
                with self.subTest(kind=kind, arm=r.arm):
                    self.assertEqual(r.status, "covered", r.reason)
                    self.assertGreater(r.hits, 0)


if __name__ == "__main__":
    unittest.main()
