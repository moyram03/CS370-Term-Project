#!/bin/bash
B=~/CS370-Term-Project/build
cd ~/timing
echo "$(date -Iseconds) IDLE START" > timing-notes.txt
$B/supervisor --bindir $B --log idle.log --interval 2 --heartbeat 60 > idle-output.txt 2>&1 &
P=$!; sleep 600; kill -TERM $P; wait $P
echo "$(date -Iseconds) IDLE END" >> timing-notes.txt
stress-ng --cpu 4 --timeout 660s > stress.txt 2>&1 &
S=$!; sleep 30
echo "$(date -Iseconds) LOADED START (stress-ng --cpu 4)" >> timing-notes.txt
$B/supervisor --bindir $B --log loaded.log --interval 2 --heartbeat 60 > loaded-output.txt 2>&1 &
P=$!; sleep 600; kill -TERM $P; wait $P
echo "$(date -Iseconds) LOADED END" >> timing-notes.txt
wait $S
echo "$(date -Iseconds) DONE" >> timing-notes.txt
