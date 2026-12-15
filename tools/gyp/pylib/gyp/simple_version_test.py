#!/usr/bin/env python3

"""Unit tests for the simple_version.py file."""

import unittest

import gyp.input
from gyp.simple_version import Version


class TestVersion(unittest.TestCase):
    def test_trailing_zeros_are_equal(self):
        self.assertEqual(Version("1"), Version("1.0.0"))
        self.assertEqual(hash(Version("1")), hash(Version("1.0.0")))
        self.assertEqual(Version("0.0"), Version("0"))

    def test_segments_compare_numerically(self):
        self.assertLess(Version("2.9"), Version("2.10"))
        self.assertGreater(Version("2.11.8"), Version("2.11"))
        self.assertEqual(Version("2.16.01"), Version("2.16.1"))
        self.assertGreaterEqual(Version("11.0.0.0.1.1567737322"), Version("11.0"))

    def test_leading_v_and_whitespace(self):
        self.assertEqual(Version(" v1.2 "), Version("1.2"))
        self.assertEqual(Version("V1.2"), Version("1.2"))

    def test_suffixes_are_ignored(self):
        for version in ("2.26rc1", "2.26.post1", "2.26.dev0", "2.26+local"):
            with self.subTest(version=version):
                self.assertEqual(Version(version), Version("2.26"))
        self.assertEqual(Version("13.2.0-ubuntu1"), Version("13.2"))
        self.assertEqual(Version("1.0."), Version("1"))
        self.assertLess(Version("2.25-experimental"), Version("2.26"))
        self.assertGreater(Version("2.38.50.20220707"), Version("2.38"))

    def test_invalid_versions(self):
        for version in ("", "abc", ".1", "rc1", "v"):
            with self.subTest(version=version), self.assertRaises(ValueError):
                Version(version)

    def test_condition_expression(self):
        variables = {"gas_version": "2.38", "nasm_version": "2.10"}
        cond = 'v(gas_version) >= v("2.26") and v(nasm_version) < v("2.11.8")'
        self.assertEqual(
            gyp.input.EvalSingleCondition(
                cond, "true", "false", gyp.input.PHASE_EARLY, variables, "test.gyp"
            ),
            "true",
        )


if __name__ == "__main__":
    unittest.main()
