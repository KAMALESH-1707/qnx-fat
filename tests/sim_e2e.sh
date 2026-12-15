#!/bin/sh
# End-to-end test of QNX-FAT on Linux using the emulation harness (make sim).
# Runs the real scenario script with the real programs; only the QNX kernel
# services are emulated. Checks: good -> PASS with drill PASS, tight -> FAIL.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
D=/tmp/fatsim-run
export FAT_DIR=$D FAT_SIM_DIR=/tmp/fatsim FAT_SHMEM=/dev/shm
rm -rf $D && mkdir -p $D
cp $ROOT/build-sim/fatio $ROOT/build-sim/fatctl $ROOT/build-sim/logicd $ROOT/build-sim/fatrun \
   $ROOT/build-sim/loadgen $ROOT/build-sim/supervisor $ROOT/config/* $ROOT/scripts/run_scenario.sh $D/
fail=0
for sc in good tight; do
    echo "################ $sc"
    sh $D/run_scenario.sh $sc; rc=$?
    mkdir -p $ROOT/results-sim/$sc && cp $D/out/* $ROOT/results-sim/$sc/
    python3 -I $ROOT/host/qnxfat.py report $ROOT/results-sim/$sc >/dev/null || fail=1
    v=$(python3 -I -c "import json,sys;r=json.load(open(sys.argv[1]));print(r['verdict'],r['drill']['verdict'])" $ROOT/results-sim/$sc/results.json)
    echo "   -> rc=$rc verdict/drill: $v"
    case "$sc:$v" in
        "good:PASS PASS") ;;
        "tight:FAIL PASS") ;;
        *) echo "   UNEXPECTED"; fail=1 ;;
    esac
done
[ $fail = 0 ] && echo "SIM E2E: OK" || echo "SIM E2E: FAILED"
exit $fail
