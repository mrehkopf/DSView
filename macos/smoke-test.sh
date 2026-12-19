#!/usr/bin/env bash
#
# Start a built DSView.app headless and check that it works on its own:
# devices are listed, the protocol decoders load from the bundle, the demo
# device captures, and an I2C decode of the demo data gives annotations.
#
#   macos/smoke-test.sh build-macos/stage/DSView.app
#
# CI runs it with Homebrew moved away, so a library or Python file the bundle
# still takes from Homebrew fails it. Runs with macOS's own bash 3.2.

set -euo pipefail

app=${1:?usage: smoke-test.sh DSView.app}
dsview=$app/Contents/MacOS/DSView
ctl=$app/Contents/MacOS/dsview-ctl
sock=/tmp/dsview-smoke-$$.sock
log=${TMPDIR:-/tmp}/dsview-smoke-$$.log
work=$(mktemp -d)
pid=

fail() {
    echo "error: $*" >&2
    echo "---- DSView log" >&2
    cat "$log" >&2 || true
    exit 1
}

cleanup() {
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        kill "$pid" 2>/dev/null || true
    fi
    rm -rf "$work" "$sock"
}
trap cleanup EXIT

ctl() { "$ctl" -s "$sock" "$@"; }

"$dsview" --headless --control="$sock" -l4 >"$log" 2>&1 &
pid=$!

up=0
for _ in $(seq 1 60); do
    if ctl devices >"$work/devices.json" 2>/dev/null; then
        up=1
        break
    fi
    kill -0 "$pid" 2>/dev/null || fail "DSView exited during startup"
    sleep 1
done
[ "$up" = 1 ] || fail "DSView's control socket never answered"
cat "$work/devices.json"
grep '"Demo Logic"' "$work/devices.json" >/dev/null || fail "no Demo Logic device"

ctl decoders >"$work/decoders.json" || fail "listing decoders failed"
decoders=$(grep -c '"id":' "$work/decoders.json" || true)
echo "decoders: $decoders"
[ "$decoders" -ge 100 ] || fail "only $decoders protocol decoders loaded"

ctl select "Demo Logic" >/dev/null || fail "selecting Demo Logic failed"
ctl decode add 1:i2c scl=1 sda=0 >/dev/null || fail "adding the I2C decoder failed"
ctl capture --timeout 30 -o "$work/demo.vcd" >/dev/null || fail "demo capture failed"
[ -s "$work/demo.vcd" ] || fail "the VCD export is empty"

ctl decode results 0 addr-data >"$work/i2c.json" || fail "reading I2C results failed"
annotations=$(grep -c '"text":' "$work/i2c.json" || true)
echo "I2C annotations: $annotations"
[ "$annotations" -gt 0 ] || fail "the I2C decoder gave no annotations"

ctl quit >/dev/null || fail "quit failed"
for _ in $(seq 1 20); do
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.5
done
if kill -0 "$pid" 2>/dev/null; then
    fail "DSView didn't quit"
fi
wait "$pid" || fail "DSView exited with status $?"
pid=

if grep -E 'Traceback|Py_Initialize|Fatal Python error' "$log" >/dev/null; then
    fail "Python reported errors"
fi
echo "smoke test passed"
