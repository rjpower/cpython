import unittest

from test.test_rop_eval._support import (
    disable_faulthandler_watchdog,
    run_arm_graph_shard,
)


def setUpModule():
    disable_faulthandler_watchdog()


class ArmGraphTests(unittest.TestCase):
    def test_every_arm_has_a_graph_the_evaluator_runs_or_names(self):
        "The interpreter runs each arm on one input, or says what it does not model"
        run_arm_graph_shard(self, 0, num_shards=1)


if __name__ == "__main__":
    unittest.main()
