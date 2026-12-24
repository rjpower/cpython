import unittest

from test.test_rop_eval._support import (
    check_arms,
    disable_faulthandler_watchdog,
)


def setUpModule():
    disable_faulthandler_watchdog()


class ArmRepresentativeTests(unittest.TestCase):
    def test_representative_arms_agree_with_the_build(self):
        "Arithmetic, comparison, branch, truth, text and container arms, each with hits and misses"
        arms = [
            "Add.Int",
            "Add.Int_TLL",
            "Add.Float",
            "Binary.Int_NB_XOR",
            "Binary.Float_NB_TRUE_DIVIDE",
            "Compare.Int_LT",
            "Compare.Float_EQ",
            "TestBranch.Int_TEST_LT",
            "TestBranch.Identity",
            "BranchTruth.List_BRANCH_IF_TRUE",
            "Truth.None",
            "Length.Size",
            "Unary.Generic",
            "Const.Small",
            "LocalRead.Checked",
        ]
        reports = check_arms(self, arms, 6)
        for r in reports:
            self.assertEqual(r.status, "covered", (r.arm, r.reason))
            self.assertGreater(r.hits, 0, r.arm)


if __name__ == "__main__":
    unittest.main()
