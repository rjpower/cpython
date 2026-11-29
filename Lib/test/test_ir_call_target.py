"""What the generic call arms record at a call site (_PyFbCallTarget)."""

import unittest

import _testinternalcapi
from test.support import ir_dis as dis


def call_target(func, family="Call"):
    "The (target, count) of the one call of family in func"
    [offset] = [i.offset for i in dis.get_instructions(func)
                if i.family == family]
    return _testinternalcapi.get_call_target(func.__code__, offset)


class Callable:
    def __call__(self, x):
        return x


def make_closure(n):
    def inner(x):
        return x + n
    return inner


# Each site is called a few times, before its counter specialises it
class CallTargetTests(unittest.TestCase):
    def test_one_target(self):
        def one(f):
            return f(1)
        target = Callable()
        for _ in range(3):
            one(target)
        kind, count = call_target(one)
        self.assertEqual(kind[0], "object")
        self.assertEqual(count, 3)

    def test_two_targets(self):
        def two(f):
            return f(1)
        self.check_two(two, Callable(), Callable())

    def check_two(self, func, a, b):
        func(a)
        func(a)
        self.assertEqual(call_target(func)[1], 2)
        func(b)
        self.assertEqual(call_target(func), ("mega", 3))
        func(a)
        self.assertEqual(call_target(func), ("mega", 4))

    def test_closures_of_one_code_are_one_target(self):
        def closures(f):
            return f(1)
        closures(make_closure(1))
        closures(make_closure(2))
        kind, count = call_target(closures)
        self.assertEqual(kind[0], "version")
        self.assertEqual(count, 2)

    def test_functions_of_different_code_are_two_targets(self):
        def functions(f):
            return f(1)
        functions(make_closure(1))
        functions(lambda x: x)
        self.assertEqual(call_target(functions), ("mega", 2))

    def test_keyword_site(self):
        def keywords(f):
            return f(x=1)
        keywords(make_closure(1))
        keywords(make_closure(2))
        kind, count = call_target(keywords, "CallKw")
        self.assertEqual((kind[0], count), ("version", 2))
        keywords(Callable())
        self.assertEqual(call_target(keywords, "CallKw"), ("mega", 3))


if __name__ == "__main__":
    unittest.main()
