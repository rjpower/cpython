import os
from test.support import load_package_tests


def load_tests(*args):
    return load_package_tests(os.path.dirname(__file__), *args)

from ._support import *  # noqa: F401, F403

def __getattr__(name):
    if name == "PROGRAM":
        return get_program()
    if name == "FrameTraceTests":
        from .test_frame_trace import FrameTraceTests
        return FrameTraceTests
    if name == "KernelTests":
        from .test_kernel import KernelTests
        return KernelTests
    if name == "InlinedFrameTests":
        from .test_inlined_frame import InlinedFrameTests
        return InlinedFrameTests
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
