#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""make check: every test_*.py here.  No root, no network beyond the loopback interface.
TMPDIR chooses where the tests' files go (one of them is a sparse file of 4 GiB)."""
import os
import sys
import unittest

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
import harness  # noqa: E402

if not os.path.exists(harness.DAEMON):
    sys.exit("build the daemon first: make")
if not harness.ADB:
    print("NOTE: no adb client found; the tests with the stock client are skipped")
suite = unittest.defaultTestLoader.discover(here, pattern="test_*.py")
result = unittest.TextTestRunner(verbosity=2, warnings="ignore").run(suite)
sys.exit(0 if result.wasSuccessful() else 1)
