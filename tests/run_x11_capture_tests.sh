#!/bin/sh
set -eu

xvfb=$1
test_binary=$2
display_file=$(mktemp)
log_file=$(mktemp)
pid=

stop_server() {
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
        pid=
    fi
}
cleanup() {
    stop_server
    rm -f -- "$display_file" "$log_file"
}
trap cleanup EXIT

start_server() {
    geometry=$1
    depth=$2
    shift 2
    : > "$display_file"
    "$xvfb" -displayfd 3 -screen 0 "$geometry"x"$depth" -nolisten tcp "$@" 3>"$display_file" >"$log_file" 2>&1 &
    pid=$!
    count=0
    while [ ! -s "$display_file" ]; do
        if ! kill -0 "$pid" 2>/dev/null || [ "$count" -ge 100 ]; then
            cat "$log_file" >&2
            exit 1
        fi
        count=$((count + 1))
        sleep 0.05
    done
    DISPLAY=:$(cat "$display_file")
    export DISPLAY
}

if [ "${3:-}" = "--benchmark" ]; then
    start_server 2560x1440 24
    "$test_binary" --benchmark
    exit
fi

start_server 131x97 24
"$test_binary"
stop_server
start_server 131x97 16
"$test_binary"
stop_server
start_server 131x97 24 -extension DAMAGE
"$test_binary" --no-damage
stop_server
start_server 131x97 24 -extension MIT-SHM
"$test_binary" --no-shm
stop_server
start_server 131x97 24
CAPTURER_TEST_XSERVER_PID=$pid "$test_binary" --disconnect
stop_server
start_server 131x97 24
CAPTURER_TEST_XSERVER_PID=$pid "$test_binary" --disconnect-wait
