#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Tests the updater on the host. Needs gcc, python3, unzip, json-c, minizip and
# OpenSSL.
#   sh test.sh KAIHEN_RELEASE_ZIP
set -eu
official=$(realpath "$1")
cd "$(dirname "$0")"
here=$PWD
work=$(mktemp -d)
gcc -std=gnu11 -g -O1 -Wall -Wextra -Wno-deprecated-declarations \
    -Wno-format-truncation -DSD_ROOT='"sd"' -Itests -o "$work/test" \
    tests/host_test.c source/ui.c source/update.c source/http.c -lminizip -ljson-c -lcrypto -lm
cd "$work"
mkdir -p release sd/kaihen/bin/hen sd/kaihen/plugins sd/switch
python3 "$here/tests/test_server.py" make-release "$official" 20991231 release > /dev/null
python3 "$here/tests/test_server.py" serve release 18099 > /dev/null 2>&1 &
server=$!
trap 'kill $server; rm -rf "$work"' EXIT
sleep 1

reset() {
    echo '{"version": "20261201.1"}' > sd/kaihen/system.json
    echo old > sd/kaihen/bin/hen/main
    echo keep > sd/kaihen/plugins/mine.nso
    echo mine > sd/hbmenu.nro
    echo mine > sd/switch/ounceshell.nro
}
# expect NAME TEXT: runs the update; its last line must contain the text.
expect() {
    result=$(./test update http://127.0.0.1:18099 | tail -1)
    check "$@"
}
# The same with a zip on the SD card's root.
expect_zip() {
    result=$(./test zip | tail -1)
    check "$@"
}
check() {
    case "$result" in
        *"$2"*) echo "ok: $1" ;;
        *) echo "FAILED: $1: $result"; exit 1 ;;
    esac
    [ ! -e sd/kaihen/kaihen-updater ] || { echo "FAILED: $1: files left over"; exit 1; }
}
unchanged() {
    [ "$(cat sd/kaihen/bin/hen/main)" = old ] || { echo "FAILED: HEN changed"; exit 1; }
    grep -q 20261201.1 sd/kaihen/system.json
}

reset
expect "installs a newer release" 'result 3 version 20991231 locked 1 error ""'
mkdir check
(cd check && unzip -q ../release/kaiHEN-20991231.zip)
cmp check/bootstrap.bin sd/kaihen/bin/bootstrap.bin
diff -r check/sdcard/kaihen sd/kaihen | grep -v '^Only in sd' && { echo "FAILED: files differ"; exit 1; }
[ "$(cat sd/kaihen/plugins/mine.nso)" = keep ]
[ "$(cd sd && find . -type f -not -path './kaihen/*' | sort | xargs echo)" = "./hbmenu.nro ./switch/ounceshell.nro" ]
[ "$(cat sd/hbmenu.nro sd/switch/ounceshell.nro | sort -u)" = mine ]
echo "ok: changes only kaiHEN's own files"
expect "is up to date afterwards" 'result 1 version 20991231'

rm -rf sd/*
mkdir -p sd/kaihen/bin/hen sd/kaihen/plugins sd/switch
reset
cp release/kaiHEN-20991231.zip sd/switch
echo other > sd/kaiHEN-notes.zip
expect_zip "finds no zip outside the root" 'result 4 '
unchanged
python3 "$here/tests/test_server.py" make-release "$official" 20991231.2 sd > /dev/null
python3 "$here/tests/test_server.py" make-release "$official" 20991231.10 sd > /dev/null
mv sd/kaiHEN-20991231.10.zip "sd/kaihen-20991231.10 (1).zip"
cp release/kaiHEN-20991231.zip sd
expect_zip "installs the newest zip" 'result 3 version 20991231.10 older 0 locked 1 error ""'
cmp check/bootstrap.bin sd/kaihen/bin/bootstrap.bin
cmp check/sdcard/kaihen/bin/hen/main sd/kaihen/bin/hen/main
[ "$(cd sd && ls -d *.zip | sort | xargs echo)" = \
    "kaiHEN-20991231.2.zip kaiHEN-20991231.zip kaiHEN-notes.zip" ]
echo "ok: deletes only that zip"
expect_zip "reports an older zip" 'result 3 version 20991231.2 older 1'
reset
head -c 100000 release/kaiHEN-20991231.zip > sd/kaiHEN-20991231.3.zip
expect_zip "refuses a damaged zip" 'could not be unpacked'
[ -e sd/kaiHEN-20991231.3.zip ]
unchanged

rm -rf sd/*
mkdir -p sd/kaihen/bin/hen sd/kaihen/plugins sd/switch
reset
# A file where a folder is needed stops the installation halfway.
echo file > sd/kaihen/lib
cp -r sd before
expect "puts the old files back" 'The old ones were put back'
find sd -type d -empty -delete
diff -r before sd
echo "ok: nothing changed"

rm -rf sd/*
mkdir -p sd/kaihen/bin/hen sd/kaihen/plugins sd/switch
reset
rm release/*
cp "$official" release/kaiHEN-20991231.zip
expect "refuses another release's version" 'not a kaiHEN release'
unchanged
python3 - "$official" <<'EOF'
import sys, zipfile
with zipfile.ZipFile(sys.argv[1]) as a, zipfile.ZipFile("release/kaiHEN-20991231.zip", "w") as b:
    for e in a.infolist():
        d = a.read(e)
        b.writestr(e, d.replace(b'"20261201.1"', b'"20991231"', 1) if e.filename.endswith("system.json") else d)
EOF
expect "refuses a HEN without hot reload" 'cannot be reloaded without a restart'
unchanged
python3 - <<'EOF'
import zipfile
with zipfile.ZipFile("release/kaiHEN-20991231.zip", "w") as b:
    b.writestr("sdcard/kaihen/../../../../escaped", "x")
EOF
expect "refuses a path outside the SD card" 'could not be unpacked'
[ ! -e escaped ] && [ ! -e ../escaped ] && [ ! -e sd/escaped ]
unchanged
rm release/*
expect "reports a server error" 'error 404'
unchanged
echo "All tests passed."
