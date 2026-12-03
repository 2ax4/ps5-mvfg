#!/bin/bash
# Host test of the report bundle (native/one/report.inc): /data/ps5-fg/report.zip built from temporary folders, then
# every zip opened with unzip and with Python's zipfile - names, sizes and contents must be the files'. Needs gcc or
# clang, unzip and python3.
#   bash native/one/tests/run_report_test.sh
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CC=${CC:-cc}
B=$(mktemp -d); trap 'rm -rf "$B"' EXIT
"$CC" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -o "$B/report_test" \
  "$HERE/report_test.c"
mkdir "$B/cases"
"$B/report_test" "$B/cases" | grep -v '^report: '
n=0
for c in "$B"/cases/*/; do
  unzip -tq "$c/fg/report.zip" > "$B/unzip.txt" || { cat "$B/unzip.txt"; echo "FAIL: unzip -t ${c%/}"; exit 1; }
  python3 -I - "$c" <<'PY'
import os, sys, zipfile
case = sys.argv[1]
want = open(os.path.join(case, "expect.txt")).read().split("\n")[:-1]
z = zipfile.ZipFile(os.path.join(case, "fg", "report.zip"))
bad = z.testzip()
assert bad is None, "bad CRC in %s" % bad
got = z.namelist()
assert got == want, "names: %s, expected %s" % (got, want)
for i in z.infolist():
    assert i.compress_type == zipfile.ZIP_STORED and i.compress_size == i.file_size, i.filename
    data = z.read(i.filename)
    assert len(data) == i.file_size, i.filename
    if i.filename == "report.txt":
        assert data.startswith(b"ps5-fg report"), "report.txt"
        continue
    src = os.path.join(case, "fg", "settings.txt") if i.filename == "settings.txt" else os.path.join(case, i.filename)
    assert data == open(src, "rb").read(), "%s differs from %s" % (i.filename, src)
    assert i.date_time[0] >= 2020, "%s: date %s" % (i.filename, i.date_time)
print("  %s: %d files, as expected" % (os.path.basename(case.rstrip("/")), len(got)))
PY
  n=$((n + 1))
done
[ "$n" = 5 ] || { echo "FAIL: $n bundles checked, expected 5"; exit 1; }
echo "PASS ($n bundles opened with unzip and Python's zipfile)"
