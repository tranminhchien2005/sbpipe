#!/usr/bin/env bash
set -Eeuo pipefail
export LC_ALL=C
cd -- "$(dirname -- "$0")"
if (( EUID != 0 )); then
    echo 'Hay chay trong may ao: sudo bash ./run_tests.sh' >&2
    exit 2
fi
umask 022
mkdir -p logs
log=$(mktemp -d "logs/$(date +%Y%m%d-%H%M%S)-XXXXXX")
exec 3>&1
exec > >(tee "$log/tests.log") 2>&1
logger_pid=$!
module=""
watch_pid=""
stage="preflight"
tag="sbpipe-tests-$$-$RANDOM"
diag='(^|[^[:alnum:]_])(oops|bug|warning|warn_on|kasan|kcsan|ubsan|kfence)([^[:alnum:]_]|$)|kernel panic|soft lockup|hard lockup|debug_locks_warn_on|suspicious rcu usage|possible circular locking|possible recursive locking|sleeping function called from invalid context|scheduling while atomic|held lock freed|inconsistent lock state|general protection fault|unable to handle kernel|blocked for more than'
echo "Log directory: $log"

die() {
    echo "FAIL $stage: $*" >&2
    exit 1
}

marker() {
    local label="$tag-$1" i
    for ((i=1; i<=60; i++)); do
        kill -0 "$watch_pid" 2>/dev/null || return 1
        if (( i % 10 == 1 )); then
            printf '<6>%s\n' "$label" > /dev/kmsg || return 1
        fi
        if grep -Fq -- "$label" "$log/dmesg-test.log"; then return 0; fi
        sleep 0.05
    done
    return 1
}

finish() {
    local status=$? scan=0 grep_status=0
    trap - EXIT INT TERM
    set +e
    if (( status != 0 )); then echo "Stopped at $stage, exit=$status"; fi
    exec 8>&-
    if [[ -n "$module" && -d "/sys/module/$module" ]]; then
        rmmod "$module" || status=1
    fi
    if [[ -n "$watch_pid" ]]; then
        marker END || scan=1
        kill "$watch_pid" 2>/dev/null || scan=1
        wait "$watch_pid" 2>/dev/null
        if [[ -s "$log/dmesg-monitor.err" ]]; then
            cat "$log/dmesg-monitor.err"
            scan=1
        fi
        dmesg --color=never > "$log/dmesg.log" || scan=1
        grep -Ein "$diag" "$log/dmesg-test.log" > "$log/diagnostics.log"
        grep_status=$?
        if (( grep_status != 1 )); then
            cat "$log/diagnostics.log"
            scan=1
        fi
        if (( scan != 0 )); then
            echo "FAIL T18: kernel diagnostic or incomplete dmesg capture"
            status=1
        else
            echo "PASS T18: no kernel diagnostics during the run"
        fi
    fi
    if (( status == 0 )); then echo 'ALL PASS'; else echo 'SUITE FAILED'; fi
    echo "Saved logs: $log"
    exec 1>&3 2>&1 3>&-
    wait "$logger_pid" || status=1
    if [[ ${SUDO_UID:-} =~ ^[0-9]+$ && ${SUDO_GID:-} =~ ^[0-9]+$ ]]; then
        chown -h -- "$SUDO_UID:$SUDO_GID" "$log"/* "$log" || status=1
    fi
    exit "$status"
}
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

for tool in insmod rmmod dmesg stdbuf grep timeout stat awk nproc uname; do
    command -v "$tool" > /dev/null || die "missing command: $tool"
done
uname -a
echo "kernel=$(uname -r) arch=$(uname -m) CPUs=$(nproc)"
(( $(nproc) >= 2 )) || die 'use at least two CPUs'
[[ $(uname -m) == x86_64 && $(uname -r) == 7.0.* ]] || die 'target: Ubuntu x86_64, kernel 7.0.x'
grep -Eq '^ID="?ubuntu"?$' /etc/os-release || die 'expected Ubuntu guest'
[[ -r ./sbpipe.ko && -r ./tests/negative/sbpipe_bad.ko ]] || die 'build both modules first (make)'
[[ -x ./tests/test_sbpipe && -x ./tests/stress ]] || die 'build tests and check execute permissions'
[[ -d /proc/self/task && -d /sys/class && -w /dev/kmsg ]] || die 'need /proc, /sys and writable /dev/kmsg'
[[ ! -d /sys/module/sbpipe && ! -d /sys/module/sbpipe_bad ]] || die 'module already loaded; close files and unload it first'
[[ ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 && ! -e /sys/class/sbpipe ]] || die 'existing device or class'
: > "$log/dmesg-test.log"
stdbuf -oL dmesg --follow-new --color=never > "$log/dmesg-test.log" 2> "$log/dmesg-monitor.err" &
watch_pid=$!
marker BEGIN || die 'cannot start dmesg monitoring'

load_driver() {
    local name=$1 file=$2 expected=$3 i
    shift 3
    insmod "$file" "$@"
    module=$name
    for ((i=0; i<100; i++)); do
        if [[ -c /dev/sbpipe0 && -c /dev/sbpipe1 ]]; then break; fi
        sleep 0.05
    done
    [[ -c /dev/sbpipe0 && -c /dev/sbpipe1 ]] || die 'device node missing'
    [[ $(<"/sys/module/$name/parameters/capacity") == "$expected" ]] || die 'wrong capacity'
}

check_removed() {
    local name=$1 i
    for ((i=0; i<100; i++)); do
        if [[ ! -e /dev/sbpipe0 && ! -e /dev/sbpipe1 && ! -e /sys/class/sbpipe && ! -e /sys/module/$name ]]; then
            awk '$2=="sbpipe" {found=1} END {exit found ? 1 : 0}' /proc/devices || die 'major still registered'
            return 0
        fi
        sleep 0.05
    done
    die 'device, class or module remains after unload'
}

unload_driver() {
    local name=$module
    rmmod "$name"
    module=""
    check_removed "$name"
}

run_case() {
    stage="$1 (capacity=$2)"
    echo "RUN $stage"
    timeout --kill-after=3s 20s ./tests/test_sbpipe "$1" "$2" || die "test exit=$?"
}

stage=T01
load_driver sbpipe ./sbpipe.ko 4096
major=$(awk '$2=="sbpipe" {print $1}' /proc/devices)
[[ $major =~ ^[1-9][0-9]*$ ]] || die 'missing or ambiguous dynamic major'
for i in 0 1; do
    [[ $(<"/sys/class/sbpipe/sbpipe$i/dev") == "$major:$i" ]] || die 'sysfs mismatch'
    [[ $(stat -c '%t:%T' "/dev/sbpipe$i") == "$(printf '%x:%x' "$major" "$i")" ]] || die 'dev_t mismatch'
done
echo "PASS T01: major=$major minors=0,1 default capacity=4096"

for t in T10 T02 T03 T04 T05 T06 T07 T08 T09 T11 T12 T13; do
    run_case "$t" 4096
done
stage=T14
unload_driver
load_driver sbpipe ./sbpipe.ko 257 capacity=257
echo 'RUN T14 capacity=257 (forces 64-byte records across the ring boundary)'
timeout --kill-after=5s 150s ./tests/stress || die "stress exit=$?"

stage=T15
exec 8<> /dev/sbpipe0
if rmmod sbpipe; then die 'rmmod succeeded with an open fd'; fi
[[ -d /sys/module/sbpipe ]] || die 'module disappeared'
exec 8>&-
unload_driver
echo 'PASS T15: busy while open, removed after close, no leftover nodes/class/major'

stage=T16
if insmod ./sbpipe.ko capacity=63; then
    module=sbpipe
    die 'accepted impossible atomic-write capacity'
fi
check_removed sbpipe
for cap in 64 97; do
    stage="T16 (capacity=$cap)"
    load_driver sbpipe ./sbpipe.ko "$cap" "capacity=$cap"
    for t in T10 T03 T08 T11; do run_case "$t" "$cap"; done
    stage=T16
    unload_driver
done
echo 'PASS T16: capacity=63 rejected, 64 and 97 verified'

stage=T17
echo 'RUN T17: negative control, the following T05 must fail with ETIMEDOUT'
load_driver sbpipe_bad ./tests/negative/sbpipe_bad.ko 4096
code=0
timeout --kill-after=3s 15s ./tests/test_sbpipe T05 4096 > "$log/negative.log" 2>&1 || code=$?
cat "$log/negative.log"
unload_driver
[[ $code == 42 ]] || die "unexpected negative-control result: exit=$code (need 42)"
echo "Negative exit=$code"
echo 'PASS T17: same T05 passed on sbpipe and exposed the lock error on sbpipe_bad'
stage=T18
