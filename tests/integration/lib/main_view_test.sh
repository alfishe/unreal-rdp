#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# main_view.py fails, and does not hang, when the client dumped nothing: the
# callers' picture size from ffprobe is 0 then, and the stream file is
# missing (window_flicker.sh hung for its whole timeout on that).
# usage: main_view_test.sh  (ctest: main_view)
set -u
here=$(cd "$(dirname "$0")" && pwd)
d=$(mktemp -d)
trap 'rm -rf "$d"' EXIT
fail=0
for size in 0 4096; do
    timeout 10 python3 "$here/main_view.py" "$d" "*" "$d/out" "$size" -pix_fmt gray >/dev/null 2>&1
    rc=$?
    if [ "$rc" -eq 124 ]; then echo "FAIL: size $size, no dump: hangs"; fail=1
    elif [ "$rc" -eq 0 ]; then echo "FAIL: size $size, no dump: succeeds"; fail=1
    else echo "ok: size $size, no dump: fails ($rc)"; fi
done
exit $fail
