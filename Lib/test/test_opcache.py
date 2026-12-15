import collections
import copy
import pickle
from test.support import ir_dis as dis
import sys
import threading
import types
import traceback
import unittest
from test.support import (threading_helper, check_impl_detail,
                          requires_specialization,
                          cpython_only, reset_code, Py_GC, Py_SHAPES)
from test.support.import_helper import import_module

# Skip this module on other interpreters, it is cpython specific:
if check_impl_detail(cpython=False):
    raise unittest.SkipTest('implementation detail specific to cpython')

_testinternalcapi = import_module("_testinternalcapi")
ARMS = _testinternalcapi.arm_handlers()
CONTRACT = import_module("_opcode").get_ir_contract()

# Canonical numeric values are mandatory in the private runtime.
int_producers = getattr(_testinternalcapi, "TAGGED_VALUES", True)

# Instances with inline values and no __dict__ get the shape handlers
# under --with-shapes.
LOAD_ATTR_INSTANCE = "GetAttr.Shape" if Py_SHAPES else "GetAttr.Instance"
STORE_ATTR_INSTANCE = "AttrWrite.Shape" if Py_SHAPES else "AttrWrite.Instance"


def have_dict_key_versions():
    # max version value that can be stored in the LOAD_GLOBAL feedback entry.
    # This is determined by the type of globals_version and builtins_version
    # in _PyFbGlobal, uint32_t.
    max_version = 1<<32
    # use a wide safety margin (use only half of what's available)
    limit = max_version // 2
    return _testinternalcapi.get_next_dict_keys_version() < limit


def adaptive_names(f):
    """The arms that the words of f run: the addition of a BINARY_OP is
    Add.Int, Add.Float, Add.Text, Add.Extended or Add.Generic; a CALL is
    Call.Exact, Call.Init, ..."""
    return {dis.declared_arm(word.arm) for word in dis.get_instructions(f, adaptive=True)}


class TestBase(unittest.TestCase):
    def assert_specialized(self, f, opname):
        self.assertIn(opname, adaptive_names(f))

    def assert_no_opcode(self, f, opname):
        self.assertNotIn(opname, adaptive_names(f))


class TestLoadSuperAttrCache(unittest.TestCase):
    def test_descriptor_not_double_executed_on_spec_fail(self):
        calls = []
        class Descriptor:
            def __get__(self, instance, owner):
                calls.append((instance, owner))
                return lambda: 1

        class C:
            d = Descriptor()

        class D(C):
            def f(self):
                return super().d()

        d = D()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD - 1):
            self.assertEqual(d.f(), 1)  # warmup
        calls.clear()
        self.assertEqual(d.f(), 1)  # try to specialize
        self.assertEqual(calls, [(d, D)])


class TestLoadAttrCache(unittest.TestCase):
    def test_descriptor_added_after_optimization(self):
        class Descriptor:
            pass

        class C:
            def __init__(self):
                self.x = 1
            x = Descriptor()

        def f(o):
            return o.x

        o = C()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            assert f(o) == 1

        Descriptor.__get__ = lambda self, instance, value: 2
        Descriptor.__set__ = lambda *args: None

        self.assertEqual(f(o), 2)

    def test_metaclass_descriptor_added_after_optimization(self):
        class Descriptor:
            pass

        class Metaclass(type):
            attribute = Descriptor()

        class Class(metaclass=Metaclass):
            attribute = True

        def __get__(self, instance, owner):
            return False

        def __set__(self, instance, value):
            return None

        def f():
            return Class.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Descriptor.__get__ = __get__
        Descriptor.__set__ = __set__

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_metaclass_descriptor_shadows_class_attribute(self):
        class Metaclass(type):
            @property
            def attribute(self):
                return True

        class Class(metaclass=Metaclass):
            attribute = False

        def f():
            return Class.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

    def test_metaclass_set_descriptor_after_optimization(self):
        class Metaclass(type):
            pass

        class Class(metaclass=Metaclass):
            attribute = True

        @property
        def attribute(self):
            return False

        def f():
            return Class.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Metaclass.attribute = attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_metaclass_del_descriptor_after_optimization(self):
        class Metaclass(type):
            @property
            def attribute(self):
                return True

        class Class(metaclass=Metaclass):
            attribute = False

        def f():
            return Class.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        del Metaclass.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_type_descriptor_shadows_attribute_method(self):
        class Class:
            mro = None

        def f():
            return Class.mro

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertIsNone(f())

    def test_type_descriptor_shadows_attribute_member(self):
        class Class:
            __base__ = None

        def f():
            return Class.__base__

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertIs(f(), object)

    def test_type_descriptor_shadows_attribute_getset(self):
        class Class:
            __name__ = "Spam"

        def f():
            return Class.__name__

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertEqual(f(), "Class")

    def test_metaclass_getattribute(self):
        class Metaclass(type):
            def __getattribute__(self, name):
                return True

        class Class(metaclass=Metaclass):
            attribute = False

        def f():
            return Class.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

    def test_metaclass_swap(self):
        class OldMetaclass(type):
            @property
            def attribute(self):
                return True

        class NewMetaclass(type):
            @property
            def attribute(self):
                return False

        class Class(metaclass=OldMetaclass):
            pass

        def f():
            return Class.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Class.__class__ = NewMetaclass

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_load_shadowing_slot_should_raise_type_error(self):
        class Class:
            __slots__ = ("slot",)

        class Sneaky:
            __slots__ = ("shadowed",)
            shadowing = Class.slot

        def f(o):
            o.shadowing

        o = Sneaky()
        o.shadowed = 42

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            with self.assertRaises(TypeError):
                f(o)

    def test_store_shadowing_slot_should_raise_type_error(self):
        class Class:
            __slots__ = ("slot",)

        class Sneaky:
            __slots__ = ("shadowed",)
            shadowing = Class.slot

        def f(o):
            o.shadowing = 42

        o = Sneaky()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            with self.assertRaises(TypeError):
                f(o)

    def test_load_borrowed_slot_should_not_crash(self):
        class Class:
            __slots__ = ("slot",)

        class Sneaky:
            borrowed = Class.slot

        def f(o):
            o.borrowed

        o = Sneaky()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            with self.assertRaises(TypeError):
                f(o)

    def test_store_borrowed_slot_should_not_crash(self):
        class Class:
            __slots__ = ("slot",)

        class Sneaky:
            borrowed = Class.slot

        def f(o):
            o.borrowed = 42

        o = Sneaky()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            with self.assertRaises(TypeError):
                f(o)


class TestLoadMethodCache(unittest.TestCase):
    def test_descriptor_added_after_optimization(self):
        class Descriptor:
            pass

        class Class:
            attribute = Descriptor()

        def __get__(self, instance, owner):
            return lambda: False

        def __set__(self, instance, value):
            return None

        def attribute():
            return True

        instance = Class()
        instance.attribute = attribute

        def f():
            return instance.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Descriptor.__get__ = __get__
        Descriptor.__set__ = __set__

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_metaclass_descriptor_added_after_optimization(self):
        class Descriptor:
            pass

        class Metaclass(type):
            attribute = Descriptor()

        class Class(metaclass=Metaclass):
            def attribute():
                return True

        def __get__(self, instance, owner):
            return lambda: False

        def __set__(self, instance, value):
            return None

        def f():
            return Class.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Descriptor.__get__ = __get__
        Descriptor.__set__ = __set__

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_metaclass_descriptor_shadows_class_attribute(self):
        class Metaclass(type):
            @property
            def attribute(self):
                return lambda: True

        class Class(metaclass=Metaclass):
            def attribute():
                return False

        def f():
            return Class.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

    def test_metaclass_set_descriptor_after_optimization(self):
        class Metaclass(type):
            pass

        class Class(metaclass=Metaclass):
            def attribute():
                return True

        @property
        def attribute(self):
            return lambda: False

        def f():
            return Class.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Metaclass.attribute = attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_metaclass_del_descriptor_after_optimization(self):
        class Metaclass(type):
            @property
            def attribute(self):
                return lambda: True

        class Class(metaclass=Metaclass):
            def attribute():
                return False

        def f():
            return Class.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        del Metaclass.attribute

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())

    def test_type_descriptor_shadows_attribute_method(self):
        class Class:
            def mro():
                return ["Spam", "eggs"]

        def f():
            return Class.mro()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertEqual(f(), ["Spam", "eggs"])

    def test_type_descriptor_shadows_attribute_member(self):
        class Class:
            def __base__():
                return "Spam"

        def f():
            return Class.__base__()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertNotEqual(f(), "Spam")

    def test_metaclass_getattribute(self):
        class Metaclass(type):
            def __getattribute__(self, name):
                return lambda: True

        class Class(metaclass=Metaclass):
            def attribute():
                return False

        def f():
            return Class.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

    def test_metaclass_swap(self):
        class OldMetaclass(type):
            @property
            def attribute(self):
                return lambda: True

        class NewMetaclass(type):
            @property
            def attribute(self):
                return lambda: False

        class Class(metaclass=OldMetaclass):
            pass

        def f():
            return Class.attribute()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertTrue(f())

        Class.__class__ = NewMetaclass

        for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
            self.assertFalse(f())


class InitTakesArg:
    def __init__(self, arg):
        self.arg = arg


class TestCallCache(TestBase):
    def test_too_many_defaults_0(self):
        def f():
            pass

        f.__defaults__ = (None,)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            f()

    def test_too_many_defaults_1(self):
        def f(x):
            pass

        f.__defaults__ = (None, None)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            f(None)
            f()

    def test_too_many_defaults_2(self):
        def f(x, y):
            pass

        f.__defaults__ = (None, None, None)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            f(None, None)
            f(None)
            f()

    @requires_specialization
    def test_assign_init_code(self):
        class MyClass:
            def __init__(self):
                pass

        def instantiate():
            return MyClass()

        # Trigger specialization
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            instantiate()
        self.assert_specialized(instantiate, "Call.Init")

        def count_args(self, *args):
            self.num_args = len(args)

        # Set MyClass.__init__.__code__ to a code object that uses different
        # args
        MyClass.__init__.__code__ = count_args.__code__
        instantiate()

    @requires_specialization
    def test_push_init_frame_fails(self):
        def instantiate():
            return InitTakesArg()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            with self.assertRaises(TypeError):
                instantiate()
        # An __init__ that takes another number of arguments is not exact:
        # the generic call binds it and raises
        self.assert_specialized(instantiate, "Call.Generic")

        with self.assertRaises(TypeError):
            instantiate()

    def test_recursion_check_for_general_calls(self):
        def test(default=None):
            return test()

        with self.assertRaises(RecursionError):
            test()

    def test_dont_specialize_custom_vectorcall(self):
        def f():
            raise Exception("no way")

        _testinternalcapi.set_vectorcall_nop(f)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            f()

    @requires_specialization
    def test_specialize_call_function_ex_py(self):
        def ex_py(*args, **kwargs):
            return 1

        def instantiate():
            args = (1, 2, 3)
            kwargs = {}
            return ex_py(*args, **kwargs)

        # Trigger specialization
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            instantiate()
        self.assert_specialized(instantiate, "CallEx.Py")

    @requires_specialization
    def test_specialize_call_function_ex_py_fail(self):
        def ex_py(*args, **kwargs):
            return 1

        def instantiate():
            args = (1, 2, 3)
            kwargs = {}
            return ex_py(*args, **kwargs)

        _testinternalcapi.set_vectorcall_nop(ex_py)
        # Trigger specialization
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            instantiate()
        self.assert_no_opcode(instantiate, "CallEx.Py")
        self.assert_specialized(instantiate, "CallEx.NonPy")

def make_deferred_ref_count_obj():
    """Create an object that uses deferred reference counting.

    Only objects that use deferred refence counting may be stored in inline
    caches in free-threaded builds. This constructs a new class named Foo,
    which uses deferred reference counting.
    """
    return type("Foo", (object,), {})


@threading_helper.requires_working_threading()
class TestRacesDoNotCrash(TestBase):
    # Careful with these. Bigger numbers have a higher chance of catching bugs,
    # but you can also burn through a *ton* of type/dict/function versions:
    ITEMS = 1400
    LOOPS = 4
    WRITERS = 2

    def assert_races_do_not_crash(
        self, opname, get_items, read, write, *, check_items=False
    ):
        # This might need a few dozen loops in some cases:
        for _ in range(self.LOOPS):
            items = get_items()
            # Reset:
            if check_items:
                for item in items:
                    reset_code(item)
            else:
                reset_code(read)
            # Specialize:
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                read(items)
            if check_items:
                for item in items:
                    self.assert_specialized(item, opname)
            else:
                self.assert_specialized(read, opname)
            # Create writers:
            writers = []
            for _ in range(self.WRITERS):
                writer = threading.Thread(target=write, args=[items])
                writers.append(writer)
            # Run:
            for writer in writers:
                writer.start()
            read(items)  # BOOM!
            for writer in writers:
                writer.join()

    @unittest.skip("GetItem has no arm for a Python __getitem__ yet: it needs a split "
                   "Generic arm that can enter a frame")
    @requires_specialization
    def test_binary_subscr_getitem(self):
        def get_items():
            class C:
                __getitem__ = lambda self, item: None

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item[None]
                except TypeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.__getitem__
                except AttributeError:
                    pass
                type(item).__getitem__ = lambda self, item: None

        opname = "BINARY_OP_SUBSCR_GETITEM"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_binary_subscr_list_int(self):
        def get_items():
            items = []
            for _ in range(self.ITEMS):
                item = [None]
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item[0]
                except IndexError:
                    pass

        def write(items):
            for item in items:
                item.clear()
                item.append(None)

        opname = "GetItem.ListIndex"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @unittest.skip("ForIter.Generator returns with SY's runtime switch")
    @requires_specialization
    def test_for_iter_gen(self):
        def get_items():
            def g():
                yield
                yield

            items = []
            for _ in range(self.ITEMS):
                item = g()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    for _ in item:
                        break
                except ValueError:
                    pass

        def write(items):
            for item in items:
                try:
                    for _ in item:
                        break
                except ValueError:
                    pass

        opname = "ForIter.Generator"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_for_iter_list(self):
        def get_items():
            items = []
            for _ in range(self.ITEMS):
                item = [None]
                items.append(item)
            return items

        def read(items):
            for item in items:
                for item in item:
                    break

        def write(items):
            for item in items:
                item.clear()
                item.append(None)

        opname = "ForIter.List"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_class(self):
        def get_items():
            class C:
                a = make_deferred_ref_count_obj()

            items = []
            for _ in range(self.ITEMS):
                item = C
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.a
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.a
                except AttributeError:
                    pass
                item.a = make_deferred_ref_count_obj()

        opname = "GetAttr.Class"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_class_with_metaclass_check(self):
        def get_items():
            class Meta(type):
                pass

            class C(metaclass=Meta):
                a = make_deferred_ref_count_obj()

            items = []
            for _ in range(self.ITEMS):
                item = C
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.a
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.a
                except AttributeError:
                    pass
                item.a = make_deferred_ref_count_obj()

        opname = "GetAttr.Class"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_getattribute_overridden(self):
        def get_items():
            class C:
                __getattribute__ = lambda self, name: None

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.a
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.__getattribute__
                except AttributeError:
                    pass
                type(item).__getattribute__ = lambda self, name: None

        opname = "GetAttr.GetattributeOverridden"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_instance_value(self):
        def get_items():
            class C:
                pass

            items = []
            for _ in range(self.ITEMS):
                item = C()
                item.a = None
                items.append(item)
            return items

        def read(items):
            for item in items:
                item.a

        def write(items):
            for item in items:
                item.__dict__[None] = None

        opname = LOAD_ATTR_INSTANCE
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_method_lazy_dict(self):
        def get_items():
            class C(Exception):
                m = lambda self: None

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.m()
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.m
                except AttributeError:
                    pass
                type(item).m = lambda self: None

        opname = "GetMethod.LazyDict"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_method_no_dict(self):
        def get_items():
            class C:
                __slots__ = ()
                m = lambda self: None

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.m()
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.m
                except AttributeError:
                    pass
                type(item).m = lambda self: None

        opname = "GetMethod.NoDict"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_method_with_values(self):
        def get_items():
            class C:
                m = lambda self: None

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.m()
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del item.m
                except AttributeError:
                    pass
                type(item).m = lambda self: None

        opname = "GetMethod.MethodValues"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_module(self):
        def get_items():
            # Share one module across the batch (like test_load_attr_class shares
            # one class) so GetAttr.Module stays monomorphic on one dict version
            # instead of turning megamorphic across self.ITEMS distinct dicts.
            item = types.ModuleType("<item>")
            return [item] * self.ITEMS

        def read(items):
            for item in items:
                try:
                    item.__name__
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                d = item.__dict__.copy()
                item.__dict__.clear()
                item.__dict__.update(d)

        opname = "GetAttr.Module"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_property(self):
        def get_items():
            class C:
                a = property(lambda self: None)

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item.a
                except AttributeError:
                    pass

        def write(items):
            for item in items:
                try:
                    del type(item).a
                except AttributeError:
                    pass
                type(item).a = property(lambda self: None)

        opname = "GetAttr.Property"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_slot(self):
        def get_items():
            class C:
                __slots__ = ["a", "b"]

            items = []
            for i in range(self.ITEMS):
                item = C()
                item.a = i
                item.b = i + self.ITEMS
                items.append(item)
            return items

        def read(items):
            for item in items:
                item.a
                item.b

        def write(items):
            for item in items:
                item.a = 100
                item.b = 200

        opname = "GetAttr.ValueSlot"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_attr_with_hint(self):
        def get_items():
            class C:
                pass

            items = []
            for _ in range(self.ITEMS):
                item = C()
                item.a = None
                # Resize into a combined unicode dict:
                for i in range(_testinternalcapi.SHARED_KEYS_MAX_SIZE - 1):
                    setattr(item, f"_{i}", None)
                items.append(item)
            return items

        def read(items):
            for item in items:
                item.a

        def write(items):
            for item in items:
                item.__dict__[None] = None

        opname = "GetAttr.Hint"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_load_global_module(self):
        if not have_dict_key_versions():
            raise unittest.SkipTest("Low on dict key versions")
        def get_items():
            items = []
            for _ in range(self.ITEMS):
                item = eval("lambda: x", {"x": None})
                items.append(item)
            return items

        def read(items):
            for item in items:
                item()

        def write(items):
            for item in items:
                item.__globals__[None] = None

        opname = "GlobalRead.Module"
        self.assert_races_do_not_crash(
            opname, get_items, read, write, check_items=True
        )

    @requires_specialization
    def test_store_attr_instance_value(self):
        def get_items():
            class C:
                pass

            items = []
            for _ in range(self.ITEMS):
                item = C()
                items.append(item)
            return items

        def read(items):
            for item in items:
                item.a = None

        def write(items):
            for item in items:
                item.__dict__[None] = None

        opname = "AttrWrite.Instance"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_store_attr_with_hint(self):
        def get_items():
            class C:
                pass

            items = []
            for _ in range(self.ITEMS):
                item = C()
                # Resize into a combined unicode dict:
                for i in range(_testinternalcapi.SHARED_KEYS_MAX_SIZE - 1):
                    setattr(item, f"_{i}", None)
                items.append(item)
            return items

        def read(items):
            for item in items:
                item.a = None

        def write(items):
            for item in items:
                item.__dict__[None] = None

        opname = "AttrWrite.Hint"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_store_attr_with_hint_materialized_dict(self):
        def get_items():
            class C:
                pass

            items = []
            for _ in range(self.ITEMS):
                item = C()
                item.a = None
                # A split dict that shares the inline values:
                vars(item)
                items.append(item)
            return items

        def read(items):
            for item in items:
                item.a = None

        def write(items):
            for item in items:
                item.__dict__[None] = None

        opname = "AttrWrite.Hint"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_store_subscr_list_int(self):
        def get_items():
            items = []
            for _ in range(self.ITEMS):
                item = [None]
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    item[0] = None
                except IndexError:
                    pass

        def write(items):
            for item in items:
                item.clear()
                item.append(None)

        opname = "SetItem.ListIndex"
        self.assert_races_do_not_crash(opname, get_items, read, write)

    @requires_specialization
    def test_unpack_sequence_list(self):
        def get_items():
            items = []
            for _ in range(self.ITEMS):
                item = [None]
                items.append(item)
            return items

        def read(items):
            for item in items:
                try:
                    [_] = item
                except ValueError:
                    pass

        def write(items):
            for item in items:
                item.clear()
                item.append(None)

        opname = "Unpack.List"
        self.assert_races_do_not_crash(opname, get_items, read, write)

class C:
    pass

@requires_specialization
class TestInstanceDict(unittest.TestCase):

    def setUp(self):
        c = C()
        c.a, c.b, c.c = 0,0,0

    def test_values_on_instance(self):
        c = C()
        c.a = 1
        C().b = 2
        c.c = 3
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c),
            (1, '<NULL>', 3)
        )

    def test_dict_materialization(self):
        c = C()
        c.a = 1
        c.b = 2
        c.__dict__
        self.assertEqual(c.__dict__, {"a":1, "b": 2})

    def test_dict_dematerialization(self):
        c = C()
        c.a = 1
        c.b = 2
        c.__dict__
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            c.a
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c),
            (1, 2, '<NULL>')
        )

    def test_dict_dematerialization_multiple_refs(self):
        c = C()
        c.a = 1
        c.b = 2
        d = c.__dict__
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            c.a
        self.assertIs(c.__dict__, d)

    def test_dict_dematerialization_copy(self):
        c = C()
        c.a = 1
        c.b = 2
        c2 = copy.copy(c)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            c.a
            c2.a
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c),
            (1, 2, '<NULL>')
        )
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c2),
            (1, 2, '<NULL>')
        )
        c3 = copy.deepcopy(c)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            c.a
            c3.a
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c),
            (1, 2, '<NULL>')
        )
        #NOTE -- c3.__dict__ does not de-materialize

    def test_dict_dematerialization_pickle(self):
        c = C()
        c.a = 1
        c.b = 2
        c2 = pickle.loads(pickle.dumps(c))
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            c.a
            c2.a
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c),
            (1, 2, '<NULL>')
        )
        self.assertEqual(
            _testinternalcapi.get_object_dict_values(c2),
            (1, 2, '<NULL>')
        )

    def test_dict_dematerialization_subclass(self):
        class D(dict): pass
        c = C()
        c.a = 1
        c.b = 2
        c.__dict__ = D(c.__dict__)
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            c.a
        self.assertIs(
            _testinternalcapi.get_object_dict_values(c),
            None
        )
        self.assertEqual(
            c.__dict__,
            {'a':1, 'b':2}
        )

    def test_125868(self):

        def make_special_dict():
            """Create a dictionary an object with a this table:
            index | key | value
            ----- | --- | -----
              0   | 'b' | 'value'
              1   | 'b' | NULL
            """
            class A:
                pass
            a = A()
            a.a = 1
            a.b = 2
            d = a.__dict__.copy()
            del d['a']
            del d['b']
            d['b'] = "value"
            return d

        class NoInlineAorB:
            pass
        for i in range(ord('c'), ord('z')):
            setattr(NoInlineAorB(), chr(i), i)

        c = NoInlineAorB()
        c.a = 0
        c.b = 1
        self.assertFalse(_testinternalcapi.has_inline_values(c))

        def f(o, n):
            for i in range(n):
                o.b = i
        # Prime f to store to dict slot 1
        f(c, _testinternalcapi.SPECIALIZATION_THRESHOLD)

        test_obj = NoInlineAorB()
        test_obj.__dict__ = make_special_dict()
        self.assertEqual(test_obj.b, "value")

        #This should set x.b = 0
        f(test_obj, 1)
        self.assertEqual(test_obj.b, 0)


class TestSpecializer(TestBase):

    @cpython_only
    @requires_specialization
    def test_binary_op(self):
        def binary_op_add_int():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1, 2
                c = a + b
                self.assertEqual(c, 3)

        binary_op_add_int()
        if int_producers:
            self.assert_specialized(binary_op_add_int, "Add.Int")

        def binary_op_int_wide_inline():
            # Outside int32 but inside the inline int51 range, so the int
            # handlers take it (pyvalue.md section 1.3).
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 10000000000, 3
                c = a + b
                self.assertEqual(c, 10000000003)
                c = a - b
                self.assertEqual(c, 9999999997)
                c = a * b
                self.assertEqual(c, 30000000000)

        binary_op_int_wide_inline()
        if int_producers:
            self.assert_specialized(binary_op_int_wide_inline, "Add.Int")
            self.assert_specialized(binary_op_int_wide_inline, "Binary.Int_NB_SUBTRACT")
            self.assert_specialized(binary_op_int_wide_inline, "Binary.Int_NB_MULTIPLY")

        def binary_op_int_boxed():
            # Outside the inline int51 range, so the int is a box, which the
            # int handlers do not take.
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 10000000000000000, 1
                c = a + b
                self.assertEqual(c, 10000000000000001)
                c = a - b
                self.assertEqual(c, 9999999999999999)
                c = a * b
                self.assertEqual(c, 10000000000000000)

        binary_op_int_boxed()
        self.assert_no_opcode(binary_op_int_boxed, "Add.Int")
        self.assert_no_opcode(binary_op_int_boxed, "Binary.Int_NB_SUBTRACT")
        self.assert_no_opcode(binary_op_int_boxed, "Binary.Int_NB_MULTIPLY")

        def binary_op_add_unicode():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = "foo", "bar"
                c = a + b
                self.assertEqual(c, "foobar")

        binary_op_add_unicode()
        self.assert_specialized(binary_op_add_unicode, "Add.Text")

        def binary_op_add_extend():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 6, 3.0
                c = a + b
                self.assertEqual(c, 9.0)
                c = b + a
                self.assertEqual(c, 9.0)
                c = a - b
                self.assertEqual(c, 3.0)
                c = b - a
                self.assertEqual(c, -3.0)
                c = a * b
                self.assertEqual(c, 18.0)
                c = b * a
                self.assertEqual(c, 18.0)
                c = a / b
                self.assertEqual(c, 2.0)
                c = b / a
                self.assertEqual(c, 0.5)
                c = a
                c += b
                self.assertEqual(c, 9.0)
                c = b
                c += a
                self.assertEqual(c, 9.0)
                c = a
                c -= b
                self.assertEqual(c, 3.0)
                c = b
                c -= a
                self.assertEqual(c, -3.0)
                c = a
                c *= b
                self.assertEqual(c, 18.0)
                c = b
                c *= a
                self.assertEqual(c, 18.0)
                c = a
                c /= b
                self.assertEqual(c, 2.0)
                c = b
                c /= a
                self.assertEqual(c, 0.5)

        binary_op_add_extend()
        # Float arithmetic takes an int operand.
        if int_producers:
            self.assert_specialized(binary_op_add_extend, "Add.Float")
            # Binary.Float has an arm per operator
            for op in ("NB_SUBTRACT", "NB_MULTIPLY", "NB_TRUE_DIVIDE", "NB_INPLACE_ADD",
                       "NB_INPLACE_SUBTRACT", "NB_INPLACE_MULTIPLY",
                       "NB_INPLACE_TRUE_DIVIDE"):
                self.assert_specialized(binary_op_add_extend, f"Binary.Float_{op}")
        self.assert_no_opcode(binary_op_add_extend, "Binary.Extended")

        def binary_op_add_extend_sequences():
            l1 = [1, 2]
            l2 = [None]
            t1 = (1, 2)
            t2 = (None,)
            for _ in range(100):
                list_sum = l1 + l2
                self.assertEqual(list_sum, [1, 2, None])
                tuple_sum = t1 + t2
                self.assertEqual(tuple_sum, (1, 2, None))

        binary_op_add_extend_sequences()
        self.assert_specialized(binary_op_add_extend_sequences, "Add.Extended")

        def binary_op_zero_division():
            def compactlong_lhs(arg):
                42 / arg
            def float_lhs(arg):
                42.0 / arg

            with self.assertRaises(ZeroDivisionError):
                compactlong_lhs(0)
            with self.assertRaises(ZeroDivisionError):
                compactlong_lhs(0.0)
            with self.assertRaises(ZeroDivisionError):
                float_lhs(0.0)
            with self.assertRaises(ZeroDivisionError):
                float_lhs(0)

            self.assert_no_opcode(compactlong_lhs, "Binary.Extended")
            self.assert_no_opcode(float_lhs, "Binary.Extended")

        binary_op_zero_division()

        def binary_op_nan():
            def compactlong_lhs(arg):
                return (
                    42 + arg,
                    42 - arg,
                    42 * arg,
                    42 / arg,
                )
            def compactlong_rhs(arg):
                return (
                    arg + 42,
                    arg - 42,
                    arg * 2,
                    arg / 42,
                )
            nan = float('nan')
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                self.assertEqual(compactlong_lhs(1.0), (43.0, 41.0, 42.0, 42.0))
            for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
                self.assertTrue(all(filter(lambda x: x is nan, compactlong_lhs(nan))))
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                self.assertEqual(compactlong_rhs(42.0), (84.0, 0.0, 84.0, 1.0))
            for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
                self.assertTrue(all(filter(lambda x: x is nan, compactlong_rhs(nan))))

            self.assert_no_opcode(compactlong_lhs, "Binary.Extended")
            self.assert_no_opcode(compactlong_rhs, "Binary.Extended")

        binary_op_nan()

        def binary_op_bitwise_extend():
            for _ in range(100):
                a, b = 2, 7
                x = a | b
                self.assertEqual(x, 7)
                y = a & b
                self.assertEqual(y, 2)
                z = a ^ b
                self.assertEqual(z, 5)
                a, b = 3, 9
                a |= b
                self.assertEqual(a, 11)
                a, b = 11, 9
                a &= b
                self.assertEqual(a, 9)
                a, b = 3, 9
                a ^= b
                self.assertEqual(a, 10)

        binary_op_bitwise_extend()
        if int_producers:
            # The in-place forms share the rest arm
            for opname in ("Binary.Int_NB_AND", "Binary.Int_NB_OR", "Binary.Int_NB_XOR",
                           "Binary.Int"):
                self.assert_specialized(binary_op_bitwise_extend, opname)
        self.assert_no_opcode(binary_op_bitwise_extend, "Binary.Extended")

        def binary_op_int_division_and_shifts():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = -7, 2
                self.assertEqual(a // b, -4)
                self.assertEqual(a % b, 1)
                self.assertEqual(a << b, -28)
                self.assertEqual(a >> b, -2)

        binary_op_int_division_and_shifts()
        if int_producers:
            for opname in ("Binary.Int_NB_FLOOR_DIVIDE", "Binary.Int_NB_REMAINDER",
                           "Binary.Int_NB_LSHIFT", "Binary.Int_NB_RSHIFT"):
                self.assert_specialized(binary_op_int_division_and_shifts, opname)

    @cpython_only
    @requires_specialization
    def test_load_super_attr(self):
        """Ensure that LOAD_SUPER_ATTR is specialized as expected."""

        class A:
            def __init__(self):
                meth = super().__init__
                super().__init__()

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            A()

        # `super().__init__()` is the method form
        self.assert_specialized(A.__init__, "SuperAttr.Builtin")
        self.assert_specialized(A.__init__, "SuperMethod.Builtin")

        # Temporarily replace super() with something else.
        real_super = super

        def fake_super():
            def init(self):
                pass

            return init

        # Force unspecialize
        globals()['super'] = fake_super
        try:
            # Should be unspecialized after enough calls.
            for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
                A()
        finally:
            globals()['super'] = real_super

        # The arm stays installed and misses to Generic while super is
        # replaced; the guard, not unspecialization, keeps A() correct.

    @cpython_only
    @requires_specialization
    def test_load_super_method(self):
        """The method form keeps an unbound method's receiver as its self."""

        class A:
            def f(self, x):
                return (type(self).__name__, x)

            @classmethod
            def c(cls, x):
                return (cls.__name__, x)

            @staticmethod
            def s(x):
                return x

        class B(A):
            def f(self, x):
                return super().f(x)

            def c(self, x):
                return super().c(x)

            def s(self, x):
                return super().s(x)

            def explicit(self, x):
                return super(B, self).f(x)

        class Custom(B):
            # A type with its own getattro binds the method itself
            def __getattribute__(self, name):
                return object.__getattribute__(self, name)

        for obj in (B(), Custom()):
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD * 2):
                self.assertEqual(obj.f(1), (type(obj).__name__, 1))
                self.assertEqual(obj.c(2), ("Custom" if type(obj) is Custom else "B", 2))
                self.assertEqual(obj.s(3), 3)
                self.assertEqual(obj.explicit(4), (type(obj).__name__, 4))
        self.assert_specialized(B.f, "SuperMethod.Builtin")
        self.assert_specialized(B.explicit, "SuperMethodExplicit.Builtin")

    @cpython_only
    @requires_specialization
    def test_contain_op(self):
        def contains_op_dict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1, {1: 2, 2: 5}
                self.assertTrue(a in b)
                self.assertFalse(3 in b)

        contains_op_dict()
        self.assert_specialized(contains_op_dict, "Contains.Dict")
        self.assert_no_opcode(contains_op_dict, "Contains.Generic")

        def contains_op_frozen_dict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1, frozendict({1: 2, 2: 5})
                self.assertTrue(a in b)
                self.assertFalse(3 in b)

        contains_op_frozen_dict()
        self.assert_specialized(contains_op_frozen_dict, "Contains.Dict")
        self.assert_no_opcode(contains_op_frozen_dict, "Contains.Generic")

        def contains_op_frozen_dict_subclass():
            class MyFrozenDict(frozendict):
                pass
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1, MyFrozenDict({1: 2, 2: 5})
                self.assertTrue(a in b)
                self.assertFalse(3 in b)

        contains_op_frozen_dict_subclass()
        self.assert_no_opcode(contains_op_frozen_dict_subclass, "Contains.Dict")

        def contains_op_set():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1, {1, 2}
                self.assertTrue(a in b)
                self.assertFalse(3 in b)

        contains_op_set()
        self.assert_specialized(contains_op_set, "Contains.Set")
        self.assert_no_opcode(contains_op_set, "Contains.Generic")

    @cpython_only
    @requires_specialization
    def test_store_attr_slot(self):
        class C:
            __slots__ = ['x']

        def set_slot(n):
            c = C()
            for i in range(n):
                c.x = i

        set_slot(_testinternalcapi.SPECIALIZATION_THRESHOLD)

        self.assert_specialized(set_slot, "AttrWrite.Slot")

        # Adding a property for 'x' must make the stores reach its setter.
        # The arm stays installed and misses to Generic until the site is
        # nominated again, as the load arms do.
        calls = []
        C.x = property(lambda self: None, lambda self, x: calls.append(x))
        set_slot(_testinternalcapi.SPECIALIZATION_COOLDOWN)
        self.assertEqual(len(calls), _testinternalcapi.SPECIALIZATION_COOLDOWN)

    @cpython_only
    @requires_specialization
    def test_store_attr_instance_value(self):
        class C:
            pass

        @reset_code
        def set_value(n):
            c = C()
            for i in range(n):
                c.x = i

        set_value(_testinternalcapi.SPECIALIZATION_THRESHOLD)

        self.assert_specialized(set_value, STORE_ATTR_INSTANCE)

        # Adding a property for 'x' must make the stores reach its setter.
        calls = []
        C.x = property(lambda self: None, lambda self, x: calls.append(x))
        set_value(_testinternalcapi.SPECIALIZATION_COOLDOWN)
        self.assertEqual(len(calls), _testinternalcapi.SPECIALIZATION_COOLDOWN)

    @cpython_only
    @requires_specialization
    def test_store_attr_with_hint(self):
        class C:
            pass

        c = C()
        for i in range(_testinternalcapi.SHARED_KEYS_MAX_SIZE - 1):
            setattr(c, f"_{i}", None)

        @reset_code
        def set_value(n):
            for i in range(n):
                c.x = i

        set_value(_testinternalcapi.SPECIALIZATION_THRESHOLD)

        self.assert_specialized(set_value, "AttrWrite.Hint")

        # Adding a property for 'x' must make the stores reach its setter.
        calls = []
        C.x = property(lambda self: None, lambda self, x: calls.append(x))
        set_value(_testinternalcapi.SPECIALIZATION_COOLDOWN)
        self.assertEqual(len(calls), _testinternalcapi.SPECIALIZATION_COOLDOWN)

    @cpython_only
    @requires_specialization
    def test_attr_materialized_dict(self):
        class C:
            def __init__(self):
                self.x = 0

        c = C()
        d = vars(c)
        self.assertTrue(_testinternalcapi.has_inline_values(c))

        @reset_code
        def get_value(n):
            for _ in range(n):
                c.x

        @reset_code
        def set_value(n):
            for i in range(n):
                c.x = i

        n = _testinternalcapi.SPECIALIZATION_THRESHOLD
        get_value(n)
        self.assert_specialized(get_value, "GetAttr.Instance")

        set_value(n)
        self.assert_specialized(set_value, "AttrWrite.Hint")
        self.assertTrue(_testinternalcapi.has_inline_values(c))
        self.assertIs(vars(c), d)
        self.assertEqual(d, {"x": n - 1})
        d["x"] = "y"
        self.assertEqual(c.x, "y")

    @cpython_only
    @requires_specialization
    def test_to_bool(self):
        # UNARY_NOT and the conditional jumps test truth themselves, so
        # TO_BOOL remains only for "not not x"
        def to_bool_value(elems):
            return [not not e for e in elems]

        cases = (("BOOL", [True, False]), ("INT", [0, 1, 2**40]),
                 ("LIST", [[], [1]]), ("NONE", [None]), ("STR", ["", "a"]))
        for kind, values in cases:
            with self.subTest(kind=kind):
                f = types.FunctionType(to_bool_value.__code__.replace(), {})
                elems = values * _testinternalcapi.SPECIALIZATION_THRESHOLD
                self.assertEqual(f(elems), [bool(e) for e in elems])
                self.assert_specialized(f, f"Truth.{kind.capitalize()}")
                self.assert_no_opcode(f, "Truth.Generic")

    def assert_jump_specialized(self, f, kind):
        # Either sense, each its own member arm: the layout of the blocks may
        # invert a jump
        names = adaptive_names(f)
        arm = f"BranchTruth.{kind.capitalize()}"
        self.assertTrue({f"{arm}_BRANCH_IF_FALSE", f"{arm}_BRANCH_IF_TRUE"} & names, names)
        self.assertNotIn("BranchTruth.Generic", names)

    @cpython_only
    @requires_specialization
    def test_pop_jump_if(self):
        # The conditional jumps test truth, and specialise as TO_BOOL does
        def to_bool_bool():
            true_cnt, false_cnt = 0, 0
            elems = [e % 2 == 0 for e in range(_testinternalcapi.SPECIALIZATION_THRESHOLD)]
            for e in elems:
                if e:
                    true_cnt += 1
                else:
                    false_cnt += 1
            d, m = divmod(_testinternalcapi.SPECIALIZATION_THRESHOLD, 2)
            self.assertEqual(true_cnt, d + m)
            self.assertEqual(false_cnt, d)

        to_bool_bool()
        self.assert_jump_specialized(to_bool_bool, "BOOL")

        def to_bool_int():
            count = 0
            for i in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                if i:
                    count += 1
                else:
                    count -= 1
            self.assertEqual(count, _testinternalcapi.SPECIALIZATION_THRESHOLD - 2)

        to_bool_int()
        self.assert_jump_specialized(to_bool_int, "INT")

        def to_bool_list():
            count = 0
            elems = list(range(_testinternalcapi.SPECIALIZATION_THRESHOLD))
            while elems:
                count += elems.pop()
            self.assertEqual(elems, [])
            self.assertEqual(count, sum(range(_testinternalcapi.SPECIALIZATION_THRESHOLD)))

        to_bool_list()
        self.assert_jump_specialized(to_bool_list, "LIST")

        def to_bool_none():
            count = 0
            elems = [None] * _testinternalcapi.SPECIALIZATION_THRESHOLD
            for e in elems:
                if not e:
                    count += 1
            self.assertEqual(count, _testinternalcapi.SPECIALIZATION_THRESHOLD)

        to_bool_none()
        self.assert_jump_specialized(to_bool_none, "NONE")

        def to_bool_str():
            count = 0
            elems = [""] + ["foo"] * (_testinternalcapi.SPECIALIZATION_THRESHOLD - 1)
            for e in elems:
                if e:
                    count += 1
            self.assertEqual(count, _testinternalcapi.SPECIALIZATION_THRESHOLD - 1)

        to_bool_str()
        self.assert_jump_specialized(to_bool_str, "STR")

    @cpython_only
    @requires_specialization
    def test_unpack_sequence(self):
        def unpack_sequence_two_tuple():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                t = 1, 2
                a, b = t
                self.assertEqual(a, 1)
                self.assertEqual(b, 2)

        unpack_sequence_two_tuple()
        self.assert_specialized(unpack_sequence_two_tuple,
                                "Unpack.Tuple")
        self.assert_no_opcode(unpack_sequence_two_tuple, "Unpack.Generic")

        def unpack_sequence_tuple():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b, c, d = 1, 2, 3, 4
                self.assertEqual(a, 1)
                self.assertEqual(b, 2)
                self.assertEqual(c, 3)
                self.assertEqual(d, 4)

        unpack_sequence_tuple()
        self.assert_specialized(unpack_sequence_tuple, "Unpack.Tuple")
        self.assert_no_opcode(unpack_sequence_tuple, "Unpack.Generic")

        def unpack_sequence_list():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = [1, 2]
                self.assertEqual(a, 1)
                self.assertEqual(b, 2)

        unpack_sequence_list()
        self.assert_specialized(unpack_sequence_list, "Unpack.List")
        self.assert_no_opcode(unpack_sequence_list, "Unpack.Generic")

    @cpython_only
    @requires_specialization
    def test_binary_subscr(self):
        def binary_subscr_list_int():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = [1, 2, 3]
                for idx, expected in enumerate(a):
                    self.assertEqual(a[idx], expected)

        binary_subscr_list_int()
        self.assert_specialized(binary_subscr_list_int,
                                "GetItem.ListIndex")

        def binary_subscr_tuple_int():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = (1, 2, 3)
                for idx, expected in enumerate(a):
                    self.assertEqual(a[idx], expected)

        binary_subscr_tuple_int()
        self.assert_specialized(binary_subscr_tuple_int,
                                "GetItem.TupleIndex")

        def binary_subscr_dict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = {1: 2, 2: 3}
                self.assertEqual(a[1], 2)
                self.assertEqual(a[2], 3)

        binary_subscr_dict()
        self.assert_specialized(binary_subscr_dict, "GetItem.Dict")

        def binary_subscr_frozen_dict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = frozendict({1: 2, 2: 3})
                self.assertEqual(a[1], 2)
                self.assertEqual(a[2], 3)

        binary_subscr_frozen_dict()
        self.assert_specialized(binary_subscr_frozen_dict, "GetItem.Dict")

        def binary_subscr_frozen_dict_subclass():
            class MyFrozenDict(frozendict):
                pass
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = MyFrozenDict({1: 2, 2: 3})
                self.assertEqual(a[1], 2)
                self.assertEqual(a[2], 3)

        binary_subscr_frozen_dict_subclass()
        self.assert_specialized(binary_subscr_frozen_dict_subclass, "GetItem.Dict")

        def binary_subscr_defaultdict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = collections.defaultdict(lambda: 42, {1: 2, 2: 3})
                self.assertEqual(a[1], 2)
                self.assertEqual(a[2], 3)
                self.assertEqual(a[7], 42)

        binary_subscr_defaultdict()
        self.assert_specialized(binary_subscr_defaultdict, "GetItem.Dict")

        def binary_subscr_counter():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = collections.Counter('abcdeabcdabcaba')
                self.assertEqual(a['a'], 5)
                self.assertEqual(a['b'], 4)
                self.assertEqual(a['m'], 0)

        binary_subscr_counter()
        self.assert_specialized(binary_subscr_counter, "GetItem.Dict")

        def binary_subscr_dict_subclass_override():
            class MyDict(dict):
                def __getitem__(self, key):
                    return 42

            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = MyDict()
                self.assertEqual(a['a'], 42)
                self.assertEqual(a['b'], 42)

        binary_subscr_dict_subclass_override()
        self.assert_no_opcode(binary_subscr_dict_subclass_override, "GetItem.Dict")

        def binary_subscr_str_int():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = "foobar"
                for idx, expected in enumerate(a):
                    self.assertEqual(a[idx], expected)

        binary_subscr_str_int()
        self.assert_specialized(binary_subscr_str_int, "GetItem.Ascii")

        def binary_subscr_str_int_non_compact():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = "바이트코드_특수화"
                for idx, expected in enumerate(a):
                    self.assertEqual(a[idx], expected)

        binary_subscr_str_int_non_compact()
        self.assert_specialized(binary_subscr_str_int_non_compact, "GetItem.UnicodeAsciiChar")
        self.assert_no_opcode(binary_subscr_str_int_non_compact, "GetItem.Ascii")

        def binary_subscr_getitems():
            class C:
                def __init__(self, val):
                    self.val = val
                def __getitem__(self, item):
                    return self.val

            items = [C(i) for i in range(_testinternalcapi.SPECIALIZATION_THRESHOLD)]
            for i in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                self.assertEqual(items[i][i], i)

        # A Python __getitem__ runs in GetItem.Generic: no arm enters its frame
        binary_subscr_getitems()
        self.assert_no_opcode(binary_subscr_getitems, "GetItem.PyMethod")

    @cpython_only
    @requires_specialization
    def test_store_subscr(self):
        def store_subscr_dict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = {1: 2, 2: 3}
                a[1] = 4
                self.assertEqual(a[1], 4)

        store_subscr_dict()
        self.assert_specialized(store_subscr_dict, "SetItem.Dict")
        self.assert_no_opcode(store_subscr_dict, "SetItem.Generic")

        def store_subscr_frozen_dict():
            dicts = [{1: 2}, frozendict({1: 2})]
            for i in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 1):
                d = dicts[i == _testinternalcapi.SPECIALIZATION_THRESHOLD]
                d[1] = 3

        with self.assertRaises(TypeError):
            store_subscr_frozen_dict()
        self.assert_specialized(store_subscr_frozen_dict, "SetItem.Dict")
        self.assert_no_opcode(store_subscr_frozen_dict, "SetItem.Generic")

        def store_subscr_defaultdict():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = collections.defaultdict(int)
                a[1] = 4
                self.assertEqual(a[1], 4)

        store_subscr_defaultdict()
        self.assert_specialized(store_subscr_defaultdict, "SetItem.Dict")
        self.assert_no_opcode(store_subscr_defaultdict, "SetItem.Generic")

        def store_subscr_dict_subclass_override():
            class MyDict(dict):
                def __setitem__(self, key, value):
                    super().__setitem__(key, value * 2)

            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a = MyDict()
                a['x'] = 5
                self.assertEqual(a['x'], 10)

        store_subscr_dict_subclass_override()
        self.assert_no_opcode(store_subscr_dict_subclass_override, "SetItem.Dict")

    @cpython_only
    @requires_specialization
    def test_compare_op(self):
        def compare_op_int():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1, 2
                c = a == b
                self.assertFalse(c)

        compare_op_int()
        self.assert_specialized(compare_op_int, "Compare.Int_EQ")
        self.assert_no_opcode(compare_op_int, "Compare.Generic")

        def compare_op_float():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = 1.0, 2.0
                c = a == b
                self.assertFalse(c)

        compare_op_float()
        self.assert_specialized(compare_op_float, "Compare.Float_EQ")
        self.assert_no_opcode(compare_op_float, "Compare.Generic")

        def compare_op_str():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                a, b = "spam", "ham"
                c = a == b
                self.assertFalse(c)

        compare_op_str()
        self.assert_specialized(compare_op_str, "Compare.Str_EQ")
        self.assert_no_opcode(compare_op_str, "Compare.Generic")


    @cpython_only
    @requires_specialization
    def test_for_iter(self):
        L = list(range(10))
        def for_iter_list():
            for i in L:
                self.assertIn(i, L)

        for_iter_list()
        self.assert_specialized(for_iter_list, "ForIter.List")
        self.assert_no_opcode(for_iter_list, "ForIter.Generic")

        t = tuple(range(10))
        def for_iter_tuple():
            for i in t:
                self.assertIn(i, t)

        for_iter_tuple()
        self.assert_specialized(for_iter_tuple, "ForIter.Tuple")
        self.assert_no_opcode(for_iter_tuple, "ForIter.Generic")

        s = "abcdefghij"
        def for_iter_str():
            for i in s:
                self.assertIn(i, s)

        for_iter_str()
        self.assert_specialized(for_iter_str, "ForIter.Indexed")
        self.assert_no_opcode(for_iter_str, "ForIter.Generic")

        r = range(10)
        def for_iter_range():
            for i in r:
                self.assertIn(i, r)

        for_iter_range()
        if int_producers:
            self.assert_specialized(for_iter_range, "ForIter.Range")
            self.assert_no_opcode(for_iter_range, "ForIter.Generic")

        # ForIter.Generator returns with SY's runtime switch

    @cpython_only
    @requires_specialization
    def test_get_iter(self):
        L = list(range(10))
        def get_iter_list():
            n = 10
            while n:
                n -= 1
                for i in L:
                    break
        get_iter_list()
        self.assert_specialized(get_iter_list, "IterOpen.Indexed")
        self.assert_no_opcode(get_iter_list, "IterOpen.Generic")

        def get_iter_gen():
            n = 10
            while n:
                n -= 1
                for i in (i for i in range(10)):
                    break
        get_iter_gen()
        self.assert_specialized(get_iter_gen, "IterOpen.Self")
        self.assert_no_opcode(get_iter_gen, "IterOpen.Generic")

    @cpython_only
    @requires_specialization
    def test_call_list_append_memory_error(self):
        # gh-151818: if a specialized list.append fails to resize the list,
        # the argument must be released exactly once.
        _testcapi = import_module("_testcapi")

        class Holder:
            pass

        def list_append(l, holder):
            # holder.item is pushed as a new reference, which
            # the append steals.
            l.append(holder.item)

        holder = Holder()
        holder.item = item = object()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            list_append([], holder)
        self.assert_specialized(list_append, "Call.BoundMethod2")

        refcount = sys.getrefcount(item) if not Py_GC else None
        # A 4-element list fills the inline embedded capacity with no spare
        # slots, so append() must allocate to resize it.
        lst = [0, 1, 2, 3]
        with self.assertRaises(MemoryError):
            _testcapi.set_nomemory(0)
            try:
                list_append(lst, holder)
            finally:
                _testcapi.remove_mem_hooks()
        self.assertEqual(lst, [0, 1, 2, 3])
        if not Py_GC:
            self.assertEqual(sys.getrefcount(item), refcount)

    @cpython_only
    @requires_specialization
    def test_load_attr_module_with_getattr(self):
        module = types.ModuleType("test_module_with_getattr")
        module.__dict__["some_attr"] = "foo"

        def module_getattr(name):
            if name == "missing_attr":
                return 42
            raise AttributeError(f"module has no attribute {name}")

        module.__dict__["__getattr__"] = module_getattr

        import sys
        sys.modules.pop("test_module_with_getattr", None)
        sys.modules["test_module_with_getattr"] = module
        try:
            def load_module_attr_present():
                import test_module_with_getattr
                return test_module_with_getattr.some_attr

            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                self.assertEqual(load_module_attr_present(), "foo")

            self.assert_specialized(load_module_attr_present, "GetAttr.Module")

            def load_module_attr_missing():
                import test_module_with_getattr
                return test_module_with_getattr.missing_attr

            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                self.assertEqual(load_module_attr_missing(), 42)

            self.assert_no_opcode(load_module_attr_missing, "GetAttr.Module")
        finally:
            sys.modules.pop("test_module_with_getattr", None)

    @cpython_only
    @requires_specialization
    def test_load_attr_module_method_position(self):
        # A call of a module's function loads the attribute with the method
        # bit set: the module arm serves it, with no self.
        module = types.ModuleType("test_module_method_position")
        module.__dict__["double"] = lambda x: 2 * x

        def call_module_function():
            return module.double(21)

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertEqual(call_module_function(), 42)
        self.assert_specialized(call_module_function, "GetMethod.Module")

        # A rebinding of the name changes the dictionary's keys version
        # only when keys are added; a new value is read through the entry.
        module.__dict__["double"] = lambda x: 3 * x
        self.assertEqual(call_module_function(), 63)
        module.__dict__["extra"] = 1
        self.assertEqual(call_module_function(), 63)
        del module.__dict__["double"]
        with self.assertRaises(AttributeError):
            call_module_function()

    @cpython_only
    @requires_specialization
    def test_load_attr_module_subclass_with_data_descriptor(self):
        # gh-156399: a types.ModuleType subclass inherits
        # PyModule_Type.tp_getattro, so guarding specialization on tp_getattro
        # alone let subclasses take GetAttr.Module. That reads the module
        # dict directly, silently bypassing a data descriptor defined on the
        # subclass once the instruction had specialized.
        class Descriptor:
            def __get__(self, instance, owner=None):
                return "from descriptor"

            def __set__(self, instance, value):
                instance.__dict__["attr"] = value

        class Module(types.ModuleType):
            attr = Descriptor()

        module = Module("test_module_subclass")
        module.__dict__["attr"] = "from dict"

        def load_module_attr():
            return module.attr

        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            self.assertEqual(load_module_attr(), "from descriptor")

        self.assert_no_opcode(load_module_attr, "GetAttr.Module")

    @cpython_only
    @requires_specialization
    def test_specialized_iter_doesnt_skip_send_check(self):
        def gen_func(seq):
            yield from seq
        gen = gen_func(list(range(10)))
        for _ in range(3):
            gen.send(None)
        with self.assertRaises(AttributeError):
            gen.send(1)


    @cpython_only
    @requires_specialization
    def test_load_attr_enum(self):
        import enum

        class Color(enum.IntEnum):
            RED = 1
            GREEN = 2
            BLUE = 3

        def load_enum_member():
            for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
                x = Color.RED
                assert x == 1

        load_enum_member()
        self.assert_specialized(load_enum_member,
                                "GetAttr.Class")


@cpython_only
class TestFeedback(TestBase):
    """The typed feedback entries of Include/internal/pycore_feedback.h."""

    # The feedback kind of the words of each family
    KINDS = {
        "Resume": "COUNTER", "Jump": "COUNTER",
        "Truth": "UNARY", "Unpack": "UNARY", "ForIter": "UNARY",
        "IterOpen": "UNARY", "Send": "UNARY",
        "Add": "BINARY", "Compare": "COMPARE",
        "Contains": "CONTAINS", "SetItem": "BINARY",
        "GetAttr": "ATTR", "AttrWrite": "ATTR", "SuperAttr": "UNARY",
        "GlobalRead": "GLOBAL",
        "Call": "CALL", "CallKw": "CALL", "CallEx": "CALL",
        "BranchTruth": "UNARY",
    }

    def feedback(self, func, *families):
        return [_testinternalcapi.get_feedback(func.__code__, i.offset)
                for i in dis.get_instructions(func) if i.family in families]

    def test_kinds(self):
        class C:
            def m(self, o, a, b, *args, **kw):
                for x in [a, b]:
                    if x in o and not a or a < b:
                        o.y = a + b
                        o[x] = o.z
                        a, b = o
                print(len(args), *args, **kw)
                print(a, end=not not b)
                both = (a < b, a in o)  # not followed by a jump
                return super().m

        def g(it):
            yield from it

        # No handler of the register IR reads a COUNTER entry, so it has none
        no_entry = {op for op, kind in self.KINDS.items() if kind == "COUNTER"}
        seen = set()
        for func in C.m, g:
            for instr in dis.get_instructions(func):
                entry = _testinternalcapi.get_feedback(func.__code__,
                                                       instr.offset)
                name = instr.family
                # A branch keeps the type version of its operand in a
                # unary entry, as TO_BOOL does (BranchTruth's Fb<Truth>),
                # and one that tests a compare or a contains has the
                # feedback of the test (TestBranch)
                if name == "TestBranch":
                    continue
                if name in ("Compare", "Contains"):
                    # The word has an entry, unless a TestBranch took the test
                    if entry is not None:
                        self.assertEqual(entry[0], self.KINDS[name])
                        seen.add(name)
                    continue
                if instr.fb is None or name in no_entry:
                    self.assertIsNone(entry, instr.arm)
                    continue
                kind, state, *_ = entry
                self.assertEqual(kind, self.KINDS[name], instr.arm)
                self.assertEqual(state, "COLD", instr.arm)
                seen.add(name)
        self.assertEqual(seen, set(self.KINDS) - no_entry)

    @requires_specialization
    def test_poly_and_mega(self):
        _testcapi = import_module("_testcapi")

        class C:
            def __init__(self):
                self.x = 1

        # One type more than a poly table holds
        classes = [type(f"C{i}", (C,), {}) for i in range(5)]
        objects = [cls() for cls in classes]

        def f(o):
            return o.x

        handler = _testinternalcapi.arm_handlers()[LOAD_ATTR_INSTANCE]
        # A row's aux field holds the shape of the object, if it has one.
        aux = _testinternalcapi.get_object_shape(objects[0]) if Py_SHAPES else 0
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            f(objects[0])
        self.assert_specialized(f, LOAD_ATTR_INSTANCE)
        [(kind, state, type_version, _, rows)] = self.feedback(f, "GetAttr", "GetMethod")
        self.assertEqual((kind, state, rows), ("ATTR", "MONO", []))
        self.assertEqual(type_version, _testcapi.type_get_version(classes[0]))

        for n in range(1, len(classes)):
            for _ in range(_testinternalcapi.SPECIALIZATION_COOLDOWN):
                f(objects[n])
            [(_, state, type_version, _, rows)] = self.feedback(f, "GetAttr", "GetMethod")
            self.assertEqual(type_version,
                             _testcapi.type_get_version(classes[n]))
            expected = [(_testcapi.type_get_version(cls), aux, handler)
                        for cls in classes[:n + 1]]
            if n < 4:
                self.assertEqual(state, "POLY")
                self.assertEqual(rows, expected)
            else:
                self.assertEqual(state, "MEGA")
                self.assertEqual(rows, expected[:4])

    @requires_specialization
    def test_operand_versions(self):
        _testcapi = import_module("_testcapi")

        def mul(a, b):
            return a * b

        def g():
            pass

        def call(f):
            return f()

        # Operands of two types that specialise.  Not str * int: the int is
        # inline, and BINARY_OP_EXTEND is only nominated for two objects.
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD):
            mul(2.5, 3)
            call(g)
        [(kind, state, lhs, rhs, _)] = self.feedback(mul, "Add", "Binary")
        self.assertEqual((kind, state), ("BINARY", "MONO"))
        self.assertEqual(lhs, _testcapi.type_get_version(float))
        self.assertEqual(rhs, _testcapi.type_get_version(int))
        [(kind, state, func_version, callable_type, _)] = self.feedback(call, "Call")
        self.assertEqual((kind, state), ("CALL", "MONO"))
        self.assertNotEqual(func_version, 0)
        self.assertEqual(callable_type,
                         _testcapi.type_get_version(types.FunctionType))


class TestBinaryPyMethod(TestBase):
    """Add.PyMethod and Binary.PyMethod run the left operand's dunder in a
    frame of their own; the results are those of the operator"""

    def warm(self, f, *args):
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            result = f(*args)
        return result

    @requires_specialization
    def test_same_type(self):
        class A:
            def __init__(self, v):
                self.v = v
            def __add__(self, o):
                return A(self.v + o.v)
            def __sub__(self, o):
                return A(self.v - o.v)
            def __mul__(self, o):
                return A(self.v * o.v)

        def add(a, b):
            return a + b

        def sub(a, b):
            return a - b

        def mul(a, b):
            return a * b

        x, y = A(5), A(3)
        self.assertEqual(self.warm(add, x, y).v, 8)
        self.assertEqual(self.warm(sub, x, y).v, 2)
        self.assertEqual(self.warm(mul, x, y).v, 15)
        self.assert_specialized(add, "Add.PyMethod")
        self.assert_specialized(sub, "Binary.PyMethod")
        self.assert_specialized(mul, "Binary.PyMethod")
        self.assertEqual(add(A(1), A(2)).v, 3)

    @requires_specialization
    def test_inline_number_on_the_right(self):
        # An inline int or float is a right operand of a known type: the
        # guard checks its tag, and another kind misses
        class A:
            def __init__(self, v):
                self.v = v
            def __add__(self, o):
                return A(self.v + o)
            def __mul__(self, o):
                return A(self.v * o)

        def add(a, b):
            return a + b

        def mul(a, b):
            return a * b

        x = A(5)
        self.assertEqual(self.warm(add, x, 3).v, 8)
        self.assertEqual(self.warm(mul, x, 1.5).v, 7.5)
        self.assert_specialized(add, "Add.PyMethod")
        self.assert_specialized(mul, "Binary.PyMethod")
        self.assertEqual(add(x, 2.5).v, 7.5)
        self.assertEqual(add(x, 1 << 70).v, 5 + (1 << 70))
        self.assertEqual(mul(x, 4).v, 20)
        self.assertEqual(add(x, 3).v, 8)

    @requires_specialization
    def test_in_place_without_an_in_place_method(self):
        class A:
            def __init__(self, v):
                self.v = v
            def __add__(self, o):
                return A(self.v + o.v)

        class B(A):
            def __iadd__(self, o):
                self.v += o.v
                return self

        # A list item keeps the target out of a local's text append
        def inplace(a, b):
            box = [a]
            box[0] += b
            return box[0]

        x = A(1)
        self.assertEqual(self.warm(inplace, x, A(2)).v, 3)
        self.assert_specialized(inplace, "Binary.PyMethod")
        # The in-place method of the type runs first: another site
        def inplace2(a, b):
            box = [a]
            box[0] += b
            return box[0]

        y = B(1)
        self.assertEqual(self.warm(inplace2, y, B(2)).v, 1 + 2 * (_testinternalcapi.SPECIALIZATION_THRESHOLD + 2))
        self.assertNotIn("Binary.PyMethod", adaptive_names(inplace2))

    @requires_specialization
    def test_not_implemented_runs_the_dunder_once(self):
        calls = []

        class A:
            def __add__(self, o):
                calls.append(o)
                return NotImplemented

        def add(a, b):
            return a + b

        a = A()
        for operand in (A(), 1.5, 3, "s", None):
            with self.subTest(type(operand).__name__):
                for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
                    calls.clear()
                    with self.assertRaises(TypeError) as ctx:
                        add(a, operand)
                    self.assertEqual(len(calls), 1)
                self.assertEqual(
                    str(ctx.exception),
                    f"unsupported operand type(s) for +: 'A' and '{type(operand).__name__}'")

    @requires_specialization
    def test_not_implemented_goes_on_to_the_right_slot(self):
        class A:
            def __mul__(self, o):
                return NotImplemented

        class Scalar(float):
            pass

        class B:
            def __rmul__(self, o):
                return "reflected"

        def mul(a, b):
            return a * b

        # The right type's slot differs from the left's: float's is tried
        # after the dunder returned NotImplemented, and then its error
        a = A()
        for _ in range(_testinternalcapi.SPECIALIZATION_THRESHOLD + 2):
            with self.assertRaises(TypeError):
                mul(a, 2.0)
        # A right operand whose type has the same dunder slot reflects inside
        # the left slot: the arm is not nominated, the result is the protocol's
        def mul2(a, b):
            return a * b

        class C:
            def __mul__(self, o):
                return NotImplemented

            def __rmul__(self, o):
                return "reflected"

        self.assertEqual(self.warm(mul2, C(), B()), "reflected")
        self.assertNotIn("Binary.PyMethod", adaptive_names(mul2))

    @requires_specialization
    def test_subclass_on_the_right_is_not_nominated(self):
        class A:
            def __add__(self, o):
                return "A.__add__"

        class B(A):
            def __radd__(self, o):
                return "B.__radd__"

        def add(a, b):
            return a + b

        self.assertEqual(self.warm(add, A(), B()), "B.__radd__")
        self.assertNotIn("Add.PyMethod", adaptive_names(add))

    @requires_specialization
    def test_dunder_replaced_after_specialization(self):
        class A:
            def __add__(self, o):
                return 1

        def add(a, b):
            return a + b

        a, b = A(), A()
        self.assertEqual(self.warm(add, a, b), 1)
        self.assert_specialized(add, "Add.PyMethod")
        A.__add__ = lambda self, o: 2
        self.assertEqual(add(a, b), 2)
        def three(self, o):
            return 3
        A.__add__ = three
        self.assertEqual(add(a, b), 3)
        three.__code__ = (lambda self, o: 4).__code__
        self.assertEqual(add(a, b), 4)
        del A.__add__
        with self.assertRaises(TypeError):
            add(a, b)

    @requires_specialization
    def test_dunder_raises(self):
        class A:
            def __add__(self, o):
                if o is None:
                    raise ValueError("none")
                return 1

        def add(a, b):
            return a + b

        a = A()
        self.assertEqual(self.warm(add, a, a), 1)
        self.assert_specialized(add, "Add.PyMethod")
        # assertRaises drops the traceback, which this test reads
        try:
            add(a, None)
        except ValueError as exc:
            names = [frame.name for frame in traceback.extract_tb(exc.__traceback__)]
        self.assertEqual(add(a, a), 1)
        self.assertEqual(names, ["test_dunder_raises", "add", "__add__"])


if __name__ == "__main__":
    unittest.main()
