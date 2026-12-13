#!/bin/sh
# Spot On, milestone 1: three runs on a QNX 8.0 target. Simulation, not a medical device.
# Expects the binaries in /tmp/spoton/bin; writes logs to /tmp/spoton/m1.
B=/tmp/spoton/bin
D=/tmp/spoton
L=$D/m1
mkdir -p $L
rm -f $D/gate.addr $L/*

echo "== run 1: still eye, 100 shots"
$B/spoton-world $D/world 2500 > $L/run1.world.log
cp $D/world $L/run1.world
$B/spoton-gate -n 100 -o $L/run1 > $L/run1.gate.log 2>&1 &
G=$!
sleep 1
$B/spoton-tracker -w $D/world > $L/run1.tracker.log 2>&1 &
T=$!
wait $G
kill $T; wait $T
$B/spoton-score $L/run1.world $L/run1.shots.csv 100 > $L/run1.score.log
cat $L/run1.score.log

echo "== run 2: a 0.9 mm jump at 200 ms and a blink at 450 ms, 300 shots"
$B/spoton-world $D/world 2500 jump 200 900 0 30 blink 450 120 > $L/run2.world.log
cp $D/world $L/run2.world
$B/spoton-gate -n 300 -o $L/run2 > $L/run2.gate.log 2>&1 &
G=$!
sleep 1
$B/spoton-tracker -w $D/world > $L/run2.tracker.log 2>&1 &
T=$!
wait $G
kill $T; wait $T
$B/spoton-score $L/run2.world $L/run2.shots.csv 300 > $L/run2.score.log
cat $L/run2.score.log

echo "== run 3: the tracker crashes at 300 ms, a rogue process tries to fire, the tracker restarts; 300 shots"
$B/spoton-world $D/world 2500 > $L/run3.world.log
cp $D/world $L/run3.world
$B/spoton-gate -n 300 -o $L/run3 > $L/run3.gate.log 2>&1 &
G=$!
sleep 1
$B/spoton-tracker -w $D/world -x 300 > $L/run3.tracker1.log 2>&1 &
T=$!
wait $T
echo "tracker exit status $?" >> $L/run3.tracker1.log
$B/spoton-rogue > $L/run3.rogue.log 2>&1
echo "rogue exit status $?" >> $L/run3.rogue.log
sleep 1
$B/spoton-tracker -w $D/world > $L/run3.tracker2.log 2>&1 &
T=$!
wait $G
kill $T; wait $T
$B/spoton-score $L/run3.world $L/run3.shots.csv 300 > $L/run3.score.log
cat $L/run3.score.log
echo "== done"
