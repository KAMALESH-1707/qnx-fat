#!/bin/sh
# Runs one QNX-FAT scenario ON THE QNX TARGET and collects the evidence in
# $FAT_DIR/out. Normally started by the host tool:  python3 host/qnxfat.py run <scenario>
#
#   good   logic at prio 40, CPU hogs at prio 5   -> every row should PASS
#   bad    logic at prio 40, CPU hogs at prio 50  -> misses, flight recorder names loadgen
#   tight  matrix limits below the 10 ms scan     -> FAIL by design (spec problem)
#
# Env: FAT_DIR (default /tmp/fat), FAT_SHMEM (default /dev/shmem)
D=${FAT_DIR:-/tmp/fat}
SHM=${FAT_SHMEM:-/dev/shmem}
export FAT_SHMEM=$SHM
S=${1:-good}
OUT=$D/out
LPRIO=40
MATRIX=$D/matrix.csv
LOAD=""

case "$S" in
  good)  LOAD="0:5"  ;;
  bad)   LOAD="0:50" ;;
  tight) MATRIX=$D/matrix_tight.csv ;;
  *) echo "unknown scenario '$S' (good|bad|tight)"; exit 2 ;;
esac

stop_ours() {
    # stop processes started by an earlier run of this script (pid files)
    for p in supervisor fatio; do
        if [ -f $D/$p.pid ]; then
            kill $(cat $D/$p.pid) >/dev/null 2>&1
            rm -f $D/$p.pid
        fi
    done
    sleep 1
}

mkdir -p $OUT
rm -f $OUT/* $SHM/fat_flight.kev $SHM/fat_flight_drill.kev $SHM/fat_pidin.txt $SHM/supervisor.log
stop_ours

echo "== starting fatio (simulated field I/O resource manager)"
$D/fatio -s 0x4 > $OUT/fatio.log 2>&1 &
echo $! > $D/fatio.pid
sleep 1
if [ ! -e /dev/fat/in ] && [ -z "$FAT_SIM_DIR" ]; then
    echo "fatio did not register /dev/fat/in - see $OUT/fatio.log (run as root?)"
    cat $OUT/fatio.log
    exit 2
fi

echo "== starting logicd under supervisor (SCHED_FIFO prio $LPRIO, 10 ms scan)"
$D/supervisor -- $D/logicd -p $LPRIO -r $D/logic.rules > $OUT/logicd.log 2>&1 &
echo $! > $D/supervisor.pid
sleep 1

LARG=""
[ -n "$LOAD" ] && LARG="-L $LOAD"

echo "== running fatrun [$S]"
$D/fatrun -m $MATRIX -o $OUT/results.json -l "$S" -d -f -P 60 -B $D -K $SHM $LARG \
          -c "logicd_prio=$LPRIO cpu_load=${LOAD:-none} matrix=$(basename $MATRIX)"
RC=$?

for f in fat_flight.kev fat_flight_drill.kev fat_pidin.txt supervisor.log; do
    [ -f $SHM/$f ] && cp $SHM/$f $OUT/
done
uname -a > $OUT/uname.txt
pidin info > $OUT/pidin_info.txt 2>/dev/null

stop_ours
echo "== done RC=$RC (0 = PASS)"
ls $OUT
exit $RC
