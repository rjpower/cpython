import unittest
from test.test_trace_backend._support import script_helper

def _run_mode_tests(**env):
    code = (
        "import unittest; "
        "from test.test_trace_backend.test_frame_trace import FrameTraceTests; "
        "from test.test_trace_backend.test_kernel import KernelTests; "
        "from test.test_trace_backend.test_inlined_frame import InlinedFrameTests; "
        "loader = unittest.defaultTestLoader; "
        "suite = unittest.TestSuite(["
        "loader.loadTestsFromTestCase(FrameTraceTests), "
        "loader.loadTestsFromTestCase(KernelTests), "
        "loader.loadTestsFromTestCase(InlinedFrameTests)]); "
        "res = unittest.TextTestRunner(verbosity=0).run(suite); "
        "raise SystemExit(0 if res.wasSuccessful() else 1)"
    )
    script_helper.assert_python_ok("-c", code, **env)


class ModeStressTests(unittest.TestCase):
    """Frame traces under PYTHON_TRACE=exits and PYTHON_TRACE=deopt."""

    def test_stress_exits(self):
        _run_mode_tests(PYTHON_TRACE="exits")

    def test_stress_deopt(self):
        _run_mode_tests(PYTHON_TRACE="deopt", PYTHON_JIT="always")


if __name__ == "__main__":
    unittest.main()
