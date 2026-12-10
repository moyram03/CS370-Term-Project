#!/bin/bash
PID=$1
while kill -0 "$PID" 2>/dev/null; do
  RSS=$(awk '/VmRSS/{print $2}' /proc/$PID/status)
  CPU=$(ps -o cputime= -p "$PID" | tr -d ' ')
  RECS=$(./molddet --dump soak.log | tail -1)
  SIZE=$(stat -c %s soak.log)
  echo "$(date -Iseconds) HEARTBEAT pid=$PID alive=yes rss_kb=$RSS cpu=$CPU $RECS log_bytes=$SIZE"
  sleep 3600
done
echo "$(date -Iseconds) HEARTBEAT pid=$PID alive=no"
