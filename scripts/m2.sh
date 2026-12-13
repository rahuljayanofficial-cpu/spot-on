#!/bin/sh
# Spot On, milestone 2: one counted fault run under the supervisor, with the view on port 8080.
#   eye:      a 0.9 mm jump at 0.5 s, a blink at 1.0 s, a second jump at 1.5 s
#   tracker:  stalls (sends nothing) at 2.0 s, freezes (resends one old frame) at 2.5 s,
#             crashes at 3.5 s; the supervisor starts it again
#   rogue:    at about 3 s, tries the laser's private channel, sends "fire now" and fake frames
#   gate:     crashes on purpose right after shot 1200 fires; the supervisor starts it again
# Expects the binaries and view.html in /tmp/spoton/bin; writes logs to /tmp/spoton/m2.
# Simulation, not a medical device.
B=/tmp/spoton/bin
D=/tmp/spoton
L=$D/m2
N=${N:-2000}
# stop an earlier run: the supervisor first, so it restarts nothing, then its children
for n in super gate tracker view; do
    [ -f $D/$n.pid ] && kill -9 $(cat $D/$n.pid) 2>/dev/null
done
mkdir -p $L
rm -f $D/gate.addr $D/done $D/score.txt $D/super.txt $D/*.pid $L/*
rm -f /dev/shmem/spoton_state
uname -a > $L/uname.log

$B/spoton-world $D/world 2000 jump 500 900 0 30 blink 1000 150 jump 1500 -700 300 25 > $L/world.log
cp $D/world $L/run.world
$B/spoton-super -o $L -l ${LINGER:-1200} \
    -g "$B/spoton-gate -r -n $N -o $L/run -T 60 -k 1200" \
    -t "$B/spoton-tracker -w $D/world -s 2000:150 -z 2500:100 -x 3500" \
    -v "$B/spoton-view -p 8080 -f $B/view.html" < /dev/null > $L/super.log 2>&1 &

sleep 5                                  # the scenario clock is now near 3 s
if [ -f $D/done ]; then echo "FAILED: the pattern finished before the rogue ran"; exit 1; fi
$B/spoton-rogue > $L/rogue.log 2>&1
echo "rogue exit status $?" >> $L/rogue.log
sleep 1
for n in super gate tracker view; do echo "== $n"; pidin -p $(cat $D/$n.pid); done > $L/pidin.log 2>&1
i=0
while [ ! -f $D/done ] && [ $i -lt 60 ]; do sleep 1; i=$((i+1)); done
[ -f $D/done ] || echo "FAILED: the pattern did not finish"
$B/spoton-score $L/run.world $L/run.shots.csv $N > $L/score.log
cp $L/score.log $D/score.txt
grep SUMMARY $L/gate.log
cat $L/score.log $D/super.txt
