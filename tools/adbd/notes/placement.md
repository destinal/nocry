# Where this directory can live

Anywhere: nothing in it names its own place or anything above it.

- The Makefile finds its sources next to itself (`make -C DIR`, or `make -f DIR/Makefile` from
  elsewhere) and writes only under `O` (default: the directory itself).
- The tests find each other by their own location (`tests/`), the sources as `tests/../src`
  (one test compiles the daemon with other defaults, into a temporary directory), and the
  daemon as `tests/../nocry-adbd` unless `NOCRY_ADBD` names it; `make check` sets that. Their
  files go under `$TMPDIR`. Python is run with `-B`: no `__pycache__` in the tree.
- The documents link to each other with relative links inside the directory.

What refers to other trees, and would need a look if those move:

- `docs/adopting-nocry.md` names files of `tools/recovery-build/` and assumes this directory at
  `tools/adbd/`.
- `docs/adopting-nocry-vm.md`, `notes/nocry-vm-launcher.patch` and `notes/nocry-vm-build-adbd.sh`
  are for the nocry-vm repository (paths of its `main`); nocry-vm has taken in the patch and
  the script (2026-12), and they stay here as the record.

The licence is one LICENSE file and the first line of each source file (`SPDX-License-Identifier`).
