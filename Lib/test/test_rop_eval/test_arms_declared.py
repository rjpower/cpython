import unittest

from test.test_rop_eval._support import (
    check_arms,
    disable_faulthandler_watchdog,
)


def setUpModule():
    disable_faulthandler_watchdog()


class ArmDeclaredTests(unittest.TestCase):
    # Arms whose signatures declare what they read (`args: [obj: Src]`,
    # `parts: [...]`, `container: Src<list>`, `exc: Exception`): the sweep draws
    # exactly that, and both sides agree
    DECLARED = (
        "Call.Bound1",
        "Call.Bound2_TT",
        "Call.Str1",
        "SuperAttr.Generic",
        "SuperMethod.Generic",
        "BuildText.Interpolation",
        "BuildText.InterpolationFormat",
        "BuildText.Template",
        "PatternClass.Match",
        "AddElement.Append",
        "AddEntry.Put",
        "ExceptEnter.Install",
        "ForIter.Tuple",
    )

    def test_declared_arms_agree_with_the_build(self):
        for r in check_arms(self, self.DECLARED, 4):
            with self.subTest(arm=r.arm):
                self.assertEqual(r.status, "covered", r.reason)


if __name__ == "__main__":
    unittest.main()
