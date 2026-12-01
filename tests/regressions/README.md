# Regression tests

One file per bug, named `NNN_Description.cxx` (numbers are
per-repo sequential; the next case takes max+1). Each file opens
with a header comment naming the bug, the failing behavior, and
the fix commit — and the test inside must FAIL on the unfixed code
(teeth-verified by reverting only the fix) and pass with it.

Adding a case needs only the new file: the `crdtcxx_regressions`
target globs this directory at configure time, so no CMake edit.
