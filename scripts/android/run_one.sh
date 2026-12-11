#!/system/bin/sh
# One measurement on the phone. scripts/bench_android.py pushes this file next to
# the binaries and runs it over adb, once per measurement.
#
# Starts tcp_server pinned to SERVER_CPUS, waits until it is listening, then runs
# load_client pinned to CLIENT_CPUS against it. The client samples the server's CPU
# time and the clock of the server's cores over the measured window. Finally the
# server is stopped and the client's JSON line is printed.
#
# usage: run_one.sh PORT SERVER_CPUS IO_THREADS CLIENT_CPUS CLIENT_THREADS CONNS DURATION WARMUP RATE SIZE
# A RATE of 0 means as fast as the server answers.
#
# POSIX sh only: it runs under Android's mksh as well as dash or bash.

cd "$(dirname "$0")" || exit 1
if [ $# -ne 10 ]; then
  echo "usage: $0 PORT SERVER_CPUS IO_THREADS CLIENT_CPUS CLIENT_THREADS CONNS DURATION WARMUP RATE SIZE" >&2
  exit 2
fi
port=$1 scpus=$2 io=$3 ccpus=$4 cthreads=$5 conns=$6 dur=$7 warm=$8 rate=$9 size=${10}

rm -f server.log client.json client.err
# SIGTERM, not SIGINT, stops it later: a shell starts background jobs with SIGINT ignored.
./tcp_server --bind 127.0.0.1 --port "$port" --io-threads "$io" --cpus "$scpus" > server.log 2>&1 &
spid=$!

tries=0
while ! grep -q "^listening" server.log 2>/dev/null; do
  tries=$((tries + 1))
  if [ "$tries" -gt 200 ] || ! kill -0 "$spid" 2>/dev/null; then
    echo "tcp_server did not start:" >&2
    cat server.log >&2
    kill -TERM "$spid" 2>/dev/null
    exit 1
  fi
  sleep 0.05 2>/dev/null || sleep 1
done

./load_client --port "$port" --conns "$conns" --threads "$cthreads" --duration "$dur" --warmup "$warm" \
  --size "$size" --rate "$rate" --cpus "$ccpus" --server-pid "$spid" --sample-cpus "$scpus" --json \
  > client.json 2> client.err
rc=$?

kill -TERM "$spid" 2>/dev/null
wait "$spid" 2>/dev/null
grep "^note:" server.log >&2
cat client.err >&2
if [ "$rc" -ne 0 ]; then
  echo "load_client exited with $rc; server log:" >&2
  cat server.log >&2
fi
cat client.json
exit "$rc"
