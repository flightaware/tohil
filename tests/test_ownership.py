"""Lifetime, conversion and mutation contracts on the Python side of Tohil."""
import __main__
from collections import UserDict
from decimal import Decimal
import gc
import sys
import unittest
import weakref

import tohil as t


class ConversionFailure(Exception):
    pass


class BadString:
    def __str__(self):
        raise ConversionFailure("cannot format")


class OwnershipTests(unittest.TestCase):
    def setUp(self):
        t.eval("namespace eval ::ownership {}")

    def tearDown(self):
        t.eval("namespace delete ::ownership")

    def test_balanced_references(self):
        cap = __main__._tohil_interp
        obj = t.tclobj("item")
        source = t.tclobj("a b")
        bound = t.tclvar("::ownership::v")
        # Observe both runtimes. One iteration can leave the Python owner
        # pinned even when its underlying Tcl reference count is unchanged.
        def counts():
            return (sys.getrefcount(cap), sys.getrefcount(obj),
                    sys.getrefcount(source), obj._refcount, source._refcount)

        def exercise():
            t.tclobj()
            t.tcldict()
            list(source)
            next(iter(source))
            t.convert({"k": obj})
            t.convert([obj], to=list)
            t.convert(["k", obj], to=dict)
            t.tclobj(["k", obj]).as_dict()
            t.tclobj([obj]).pop()
            t.tclobj().extend([obj])
            self.assertFalse(source == [obj])
            bound.set(obj)
            t.unset("::ownership::v")
            d = t.tcldict()
            d["k"] = obj
            next(iter(d))

        exercise()
        gc.collect()
        before = counts()
        for _ in range(30):
            exercise()
        gc.collect()
        self.assertEqual(counts(), before)

    def test_failed_callbacks_release_frames_and_exceptions(self):
        class Marker:
            pass

        refs = []

        def callback():
            marker = Marker()
            refs.append(weakref.ref(marker))
            raise ConversionFailure("expected")

        t.register_callback("::ownership::fail", callback)
        def counts():
            return (sys.getrefcount(t.TclError), sys.getrefcount(t.handle_exception))

        before = counts()
        for _ in range(10):
            with self.assertRaises(t.TclError) as exc:
                t.call("::ownership::fail")
            self.assertEqual(exc.exception.errorcode[:2], ["PYTHON", "ConversionFailure"])
            del exc
        gc.collect()
        self.assertEqual(counts(), before)
        self.assertTrue(all(ref() is None for ref in refs))

    def test_callback_removal_and_returned_wrapper(self):
        class Callable:
            def __call__(self, name):
                t.call("rename", name, "")
                return t.tclobj("temporary")

        callback = Callable()
        ref = weakref.ref(callback)
        name = "::ownership::once"
        t.register_callback(name, callback)
        del callback
        self.assertEqual(t.call(name, name, to=str), "temporary")
        gc.collect()
        self.assertIsNone(ref())

    def test_converter_cycles(self):
        class Converter:
            def __call__(self, value):
                return str(value)

        for factory in (t.tclobj, t.tcldict):
            conv = Converter()
            obj = factory("a b", to=conv)
            conv.source = obj
            conv.cursor = iter(obj)
            ref = weakref.ref(conv)
            del obj, conv
            gc.collect()
            self.assertIsNone(ref())

    def test_partial_conversions_and_recovery(self):
        marker = t.tclobj("first")
        before = marker._refcount
        bad = BadString()
        for value in (bad, [marker, bad], {"first": marker, "second": bad},
                      {bad: marker}, {bad}, [marker, [bad]]):
            with self.assertRaises(ConversionFailure):
                t.convert(value)
            with self.assertRaises(ConversionFailure):
                t.call("list", marker, value)
            self.assertEqual(marker._refcount, before)
        with self.assertRaises(UnicodeEncodeError):
            t.convert(["ok", "\ud800"])
        recursive = []
        recursive.append(recursive)
        with self.assertRaises(RecursionError):
            t.convert(recursive)
        self.assertEqual(t.expr("40+2", to=int), 42)

    def test_failing_return_and_formatting(self):
        class Unprintable(Exception):
            def __str__(self):
                raise ValueError("secondary")

        def bad_error():
            raise Unprintable()

        t.register_callback("::ownership::bad", lambda: [1, BadString()])
        t.register_callback("::ownership::format", bad_error)
        for name in ("bad", "format"):
            with self.assertRaises(t.TclError):
                t.call("::ownership::" + name)
            self.assertEqual(t.eval("expr 42", to=int), 42)

    def test_unicode_and_nul(self):
        text = "a\x00猫🪶"
        for target in (list, tuple, set):
            self.assertEqual(t.convert([text], to=target), target([text]))
        self.assertEqual(t.convert(["a", "1", text, "2"], to=dict), {"a": "1", text: "2"})
        self.assertEqual(t.convert(text, to=str), text)
        self.assertEqual(t.tclobj(text) + "!", text + "!")
        self.assertIn("\\x00", repr(t.tclobj(text)))
        t.register_callback("::ownership::size", len)
        self.assertEqual(t.call("::ownership::size", text, to=int), len(text))
        with self.assertRaises(t.TclError) as err:
            t.call("error", text)
        self.assertEqual(err.exception.result, text)
        name = "::ownership::猫🪶"
        obj = t.tclobj(text)
        obj.setvar(name)
        self.assertTrue(t.exists(name))
        self.assertEqual(str(t.tclvar(name)), text)
        t.setvar(name, "new")
        obj.getvar(name)
        self.assertEqual(str(obj), "new")
        t.unset(name)
        self.assertFalse(t.exists(name))

    def test_callables_and_protocols(self):
        class Converter:
            def __call__(self, obj):
                return str(obj).upper()

        fake_int = type("int", (), {"__init__": lambda self, obj: setattr(self, "text", str(obj))})
        self.assertEqual(t.convert("abc", to=fake_int).text, "abc")
        self.assertEqual(t.convert("abc", to=Converter()), "ABC")
        self.assertEqual(t.convert(UserDict({"a": 2}), to=dict), {"a": "2"})
        self.assertEqual(t.convert(Decimal("2.75"), to=str), "2.75")
        obj = t.tclobj("foo")
        with self.assertRaises(TypeError):
            del obj.to
        with self.assertRaises(TypeError):
            obj.setvar(1)
        with self.assertRaises(TypeError):
            t.unset(None)
        for operation in (lambda: t.setvar("x\x00y", 1),
                          lambda: t.unset("x\x00y"),
                          lambda: t.tclvar("x\x00y")):
            with self.assertRaises(ValueError):
                operation()

    def test_writeback_and_aliases(self):
        name = "::ownership::dict"
        original = t.tcldict("keep 1 remove 2 branch {x 4 y 5}")
        original.setvar(name)
        bound = t.tcldict(var=name)
        key = t.tclobj("remove")
        self.assertIn(key, bound)
        del bound[key]
        self.assertEqual(str(key), "remove")
        self.assertEqual(bound["keep"], "1")
        del bound[["branch", "x"]]
        bound[["branch", "z"]] = 6
        bound["keep"] = 9
        self.assertEqual(t.getvar(name, to=str), "keep 9 branch {y 5 z 6}")
        self.assertEqual(str(original), "keep 1 remove 2 branch {x 4 y 5}")
        with self.assertRaises(ValueError):
            bound[[]] = "invalid"
        with self.assertRaises(ConversionFailure):
            bound[["branch", BadString()]] = 7
        self.assertEqual(str(bound), "keep 9 branch {y 5 z 6}")
        with self.assertRaises(TypeError):
            t.tcldict("odd").get("missing", default="fallback")

    def test_copy_on_write(self):
        a = t.tclobj("one two")
        b = t.tclobj(a)
        a.set(a)
        a[0] = "three"
        self.assertEqual(str(b), "one two")
        self.assertEqual(a._refcount, 1)
        self.assertEqual(b._refcount, 1)
        a.append(a)
        self.assertEqual(str(a), "three two {three two}")
        value = t.tclobj("value")
        before = value._refcount
        with self.assertRaises(RuntimeError):
            t.tclobj("{").extend(value)
        self.assertEqual(value._refcount, before)

    def test_iterators_and_slices(self):
        obj = t.tclobj("1 2 3", to=int)
        cursor = iter(obj)
        obj.append(4)
        self.assertEqual(list(cursor), [1, 2, 3])
        self.assertEqual(list(cursor), [])
        self.assertEqual(obj[1:1], [])
        self.assertEqual(obj[::-2], [4, 2])
        d = t.tcldict("a 1 b 2", to=int)
        self.assertEqual(list(d.values()), [1, 2])
        for it in (iter(d), d.keys(), d.values(), d.items()):
            next(it)
            repr(it)
            self.assertIs(iter(it), it)
            self.assertEqual(len(list(it)), 1)
            self.assertEqual(list(it), [])
        invalid = t.tclobj("1 bad 3", to=int)
        with self.assertRaises(ValueError):
            invalid[:]
        with self.assertRaises(ValueError):
            invalid[::-1]
        with self.assertRaises(ValueError):
            list(t.tcldict("a bad", to=int).items())
        with self.assertRaises(RuntimeError):
            iter(t.tclvar("::ownership::missing"))

    def test_reentrant_converter(self):
        obj = t.tclobj("1 2 3")
        def convert(value):
            obj.set("changed")
            obj.to = str
            return int(value)
        obj.to = convert
        self.assertEqual(obj[:], [1, 2, 3])
        self.assertEqual(str(obj), "changed")

    def test_numeric_operations(self):
        for x, y in ((-7, 3), (7, -3), (-2**63, -1), (2**85 + 1, 37)):
            self.assertEqual(divmod(t.tclobj(x), y), divmod(x, y))
        self.assertEqual(t.tclobj(2**63 - 1) + 1, 2**63)
        self.assertEqual(t.tclobj(3) << 100, 3 << 100)
        with self.assertRaises(ValueError):
            t.tclobj(1) << -1
        name = "::ownership::counter"
        t.setvar(name, 9)
        t.eval("""
            set ::ownership::writes 0
            proc ::ownership::trace args {incr ::ownership::writes}
            trace add variable ::ownership::counter write ::ownership::trace
        """)
        t.incr(name, 2)
        self.assertEqual(t.getvar("::ownership::writes", to=int), 1)
        old = t.getvar(name)
        counter = t.tclvar(name)
        counter //= 2
        self.assertEqual(int(old), 11)
        self.assertEqual(int(counter), 5)
        self.assertEqual(t.getvar(name, to=int), 5)
        self.assertEqual(t.getvar("::ownership::writes", to=int), 2)

    def test_python_helpers(self):
        shadow = t.ShadowDict("::ownership::array")
        shadow["a"] = 42
        self.assertIsInstance(shadow["a"], t.tclobj)
        self.assertIsNone(shadow.get("missing", to=int))
        t.eval("proc ::ownership::zero {} {return 123}")
        proc = t.TclProc("::ownership::zero")
        proc.set_to(int)
        self.assertIsInstance(proc(), int)
        with self.assertRaises(TypeError):
            proc(1)
        t.eval("proc ::ownership::regular {args other} {return [list $args $other]}")
        self.assertEqual(t.TclProc("::ownership::regular")("first", "second", to=list), ["first", "second"])
