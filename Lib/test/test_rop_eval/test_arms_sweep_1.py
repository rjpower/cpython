import unittest

from test import support
from test.test_rop_eval._support import (
    disable_faulthandler_watchdog,
    run_arm_sweep_shard,
)


def setUpModule():
    disable_faulthandler_watchdog()


class ArmSweepShard1Tests(unittest.TestCase):
    @support.requires_resource("cpu")
    def test_arms_agree_with_the_build_shard1(self):
        "Shard 1/4: covered arms take the same exit, with the same homes, exception and counts"
        run_arm_sweep_shard(self, 1, num_shards=4)


if __name__ == "__main__":
    unittest.main()
