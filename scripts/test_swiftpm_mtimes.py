#!/usr/bin/env python3
"""Tests for swiftpm-mtimes.py: python3 -m unittest discover -s scripts -p 'test_swiftpm_mtimes.py'"""

import contextlib
import importlib.util
import io
import json
import os
import tempfile
import unittest

_HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location("swiftpm_mtimes", os.path.join(_HERE, "swiftpm-mtimes.py"))
sm = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(sm)

OLD = 1_600_000_000_000_000_000
NEW = 1_700_000_000_000_000_000


class SwiftPMMtimesTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.mac = os.path.join(self._tmp.name, "mac")
        self.manifest = os.path.join(self.mac, ".build", ".src-mtimes.json")
        for rel, body in {
            "Package.swift": "// swift-tools-version:6.2\n",
            "Package.resolved": "{}\n",
            "Sources/App/main.swift": "print(1)\n",
            "Tests/AppTests/T.swift": "import XCTest\n",
            "vendor/Lib/Sources/Lib/L.swift": "let x = 1\n",
            ".build/release/App.o": "obj",
        }.items():
            self.write(rel, body, OLD)

    def tearDown(self):
        self._tmp.cleanup()

    def path(self, rel):
        return os.path.join(self.mac, *rel.split("/"))

    def write(self, rel, body, mtime_ns=None):
        p = self.path(rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "w") as f:
            f.write(body)
        if mtime_ns is not None:
            os.utime(p, ns=(mtime_ns, mtime_ns))

    def mtime(self, rel):
        return os.stat(self.path(rel)).st_mtime_ns

    def run_cmd(self, cmd):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(sm.main(["swiftpm-mtimes.py", cmd, self.mac, self.manifest]), 0)
        return out.getvalue()

    def checkout(self):
        """What actions/checkout does: same bytes, every mtime set to now."""
        for rel in sm.sources(self.mac):
            os.utime(self.path(rel), ns=(NEW, NEW))

    def test_record_lists_sources_only(self):
        self.run_cmd("record")
        with open(self.manifest) as f:
            files = json.load(f)["files"]
        self.assertEqual(sorted(files), [
            "Package.resolved", "Package.swift", "Sources/App/main.swift", "Tests/AppTests/T.swift",
            "vendor/Lib/Sources/Lib/L.swift",
        ])
        self.assertEqual(files["Package.swift"]["mtime_ns"], OLD)

    def test_unchanged_files_get_recorded_mtime_back(self):
        self.run_cmd("record")
        self.checkout()
        out = self.run_cmd("restore")
        for rel in sm.sources(self.mac):
            self.assertEqual(self.mtime(rel), OLD, rel)
        self.assertIn("restored 5/5 unchanged files (0 changed/new)", out)

    def test_changed_bytes_keep_fresh_mtime(self):
        self.run_cmd("record")
        self.checkout()
        self.write("Sources/App/main.swift", "print(2)\n", NEW)
        out = self.run_cmd("restore")
        self.assertEqual(self.mtime("Sources/App/main.swift"), NEW)
        self.assertEqual(self.mtime("Package.swift"), OLD)
        self.assertIn("restored 4/5 unchanged files (1 changed/new)", out)

    def test_same_length_change_is_caught(self):
        self.run_cmd("record")
        self.checkout()
        self.write("vendor/Lib/Sources/Lib/L.swift", "let x = 2\n", NEW)
        self.run_cmd("restore")
        self.assertEqual(self.mtime("vendor/Lib/Sources/Lib/L.swift"), NEW)

    def test_new_file_untouched(self):
        self.run_cmd("record")
        self.checkout()
        self.write("Sources/App/new.swift", "print(3)\n", NEW)
        out = self.run_cmd("restore")
        self.assertEqual(self.mtime("Sources/App/new.swift"), NEW)
        self.assertIn("restored 5/6 unchanged files (1 changed/new)", out)

    def test_never_moves_mtime_forward(self):
        self.run_cmd("record")
        earlier = OLD - 10**9
        os.utime(self.path("Package.swift"), ns=(earlier, earlier))
        self.run_cmd("restore")
        self.assertEqual(self.mtime("Package.swift"), earlier)

    def test_missing_manifest_is_a_no_op(self):
        self.checkout()
        self.assertIn("no manifest", self.run_cmd("restore"))
        self.assertEqual(self.mtime("Package.swift"), NEW)

    def test_corrupt_manifest_is_a_no_op(self):
        self.checkout()
        for body in ("{not json", "[]", '{"files": []}', '{"files": {"Package.swift": {"sha256": 1, "mtime_ns": "x"}}}'):
            with open(self.manifest, "w") as f:
                f.write(body)
            self.run_cmd("restore")
            self.assertEqual(self.mtime("Package.swift"), NEW, body)

    def test_build_dir_and_escaping_paths_ignored(self):
        outside = os.path.join(self._tmp.name, "outside.swift")
        with open(outside, "w") as f:
            f.write("x")
        os.utime(outside, ns=(NEW, NEW))
        self.write(".build/release/App.o", "obj", NEW)
        entry = {"sha256": sm._sha256(outside), "mtime_ns": OLD}
        obj = {"sha256": sm._sha256(self.path(".build/release/App.o")), "mtime_ns": OLD}
        with open(self.manifest, "w") as f:
            json.dump({"files": {"../outside.swift": entry, "Sources/../../outside.swift": entry,
                                 outside: entry, ".build/release/App.o": obj}}, f)
        self.run_cmd("restore")
        self.assertEqual(os.stat(outside).st_mtime_ns, NEW)
        self.assertEqual(self.mtime(".build/release/App.o"), NEW)

    def test_symlinks_ignored(self):
        outside = os.path.join(self._tmp.name, "outside.swift")
        with open(outside, "w") as f:
            f.write("x")
        os.symlink(outside, self.path("Sources/App/link.swift"))
        os.symlink(self._tmp.name, self.path("Sources/linkdir"))
        self.run_cmd("record")
        with open(self.manifest) as f:
            files = json.load(f)["files"]
        self.assertNotIn("Sources/App/link.swift", files)
        self.assertFalse(any(k.startswith("Sources/linkdir") for k in files))
        self.assertIsNone(sm._inside(self.mac, "Sources/App/link.swift"))


if __name__ == "__main__":
    unittest.main()
