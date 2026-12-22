#!/bin/sh
#
# Measure how much memory a worker takes for a client that is slower than
# MongoDB.
#
# usage: ci/memory.sh <nginx binary>
#
#     MEMORY_PORT   nginx, 18570 by default
#     MEMORY_RATE   what curl reads per second, --limit-rate, 2M
#     MEMORY_THREADS  threads of the pool the reads are made in, 1; only
#                   for an nginx built with threads
#     MONGO_PORT    the mongod of ci/mongodb.sh, 17017
#
# Needs the MongoDB ci/mongodb.sh sets up, and Linux: the numbers come out
# of /proc.
#
# One worker serves big.bin, 16.8 MB, to a client that reads two megabytes
# a second.  MongoDB on the same machine hands the file over in a fraction
# of that, so a module that reads on regardless of the client ends up
# holding the whole file in the worker, and one that waits for the client
# holds what it is sending and no more.  The peak resident size of the
# worker during that one download, VmHWM, is compared with its size just
# before, and the growth may be at most four chunk sizes, about 1 MB.
#
# The module itself holds one buffer of one chunk per request.  While a
# read runs, libmongoc holds the reply that chunk arrives in as well, once
# as it comes off the socket and once more as the reply document, and the
# allocator keeps some of that around.  Measured on Rocky Linux 9, the
# growth was 584 to 732 kB, 2.3 to 2.9 chunks; reading on regardless of
# the client, it was 16740 kB, the whole file.  Four chunks lies between
# the two with room on both sides.
#
# With threads the reads are made in a thread pool of one thread.  glibc
# gives every thread that allocates its own arena, and an arena keeps what
# libmongoc freed in it for the next allocation, about two chunks.  So a
# worker grows once by about that much for every thread of the pool that
# has made a read: measured 768 kB with one thread, 1028 with two, 1792
# with four, 4160 with eight and 16680 with thirty-two, and 17232 kB with
# thirty-two for a file twice as big.  That is bounded by the threads, not
# by the file, but with the default pool of 32 threads it is as big as
# this file and the measurement could not tell the two apart.
#
# VmHWM is reset through /proc/<pid>/clear_refs right before the download,
# so the figure is the peak of this download and nothing else, measured by
# the kernel and not sampled.  The worker is warmed up first with a few
# small downloads, so that connecting to MongoDB and the first allocations
# of the pool do not count as the download's.

set -eu

NGINX=${1:?path to the nginx binary missing}
SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CI_WORK:-$SRC/ci-work}/memory
MONGO=${CI_WORK:-$SRC/ci-work}/mongodb
PORT=${MEMORY_PORT:-18570}
RATE=${MEMORY_RATE:-2M}
MONGO_PORT=${MONGO_PORT:-17017}
DB=${MONGO_DB:-ngxtest}

command -v curl > /dev/null || { echo "curl(1) is needed" >&2; exit 2; }
[ -r /proc/self/status ] || {
	echo "ci/memory.sh: needs /proc, this measures Linux only" >&2
	exit 2
}

[ -r "$MONGO/paths.env" ] || {
	echo "ci/memory.sh: $MONGO/paths.env is not there" >&2
	echo "ci/memory.sh: run ci/mongodb.sh first" >&2
	exit 2
}
# shellcheck source=/dev/null
. "$MONGO/paths.env"

BIG_ID=${MONGO_BIG_ID:?no big.bin in paths.env, run ci/mongodb.sh again}
SMALL_ID=${MONGO_SMALL_ID:?no object id for small.txt in paths.env}
CS=${MONGO_CHUNK_SIZE:?no chunk size in paths.env}

rm -rf "$WORK"
mkdir -p "$WORK/conf" "$WORK/logs" "$WORK/out" "$WORK/tmp"

ngx_user=
if [ "$(id -u)" = 0 ]; then
	ngx_user="user root $(id -gn);"
fi

# A pool of its own, so that the number of threads is known, see above.
ngx_pool=
loc_pool=
if "$NGINX" -V 2>&1 | grep -q -- --with-threads; then
	ngx_pool="thread_pool gridfsmem threads=${MEMORY_THREADS:-1};"
	loc_pool="gridfs_thread_pool gridfsmem;"
fi

ngx_load=
if [ -n "${GRIDFS_LOAD_MODULE:-}" ]; then
	ngx_load="load_module $GRIDFS_LOAD_MODULE;"
fi

cat > "$WORK/conf/nginx.conf" <<EOC
$ngx_load
$ngx_user
daemon on;
master_process on;
worker_processes 1;
$ngx_pool
pid $WORK/logs/nginx.pid;
error_log $WORK/logs/error.log info;
events { worker_connections 64; }
http {
    access_log off;
    client_body_temp_path $WORK/tmp/cb;
    proxy_temp_path $WORK/tmp/px;
    fastcgi_temp_path $WORK/tmp/fc;
    uwsgi_temp_path $WORK/tmp/uw;
    scgi_temp_path $WORK/tmp/sc;
    default_type application/octet-stream;

    server {
        listen 127.0.0.1:$PORT;

        location /id/ {
            mongo mongodb://127.0.0.1:$MONGO_PORT/?serverSelectionTimeoutMS=5000;
            gridfs $DB field=_id type=objectid;
            $loc_pool
        }

        location = /alive {
            return 200 'alive';
        }
    }
}
EOC

"$NGINX" -t -c "$WORK/conf/nginx.conf" -p "$WORK" > "$WORK/out/t.log" 2>&1 ||
	{ cat "$WORK/out/t.log"; exit 1; }
"$NGINX" -c "$WORK/conf/nginx.conf" -p "$WORK"

# Waits for the master to be gone, so that a run straight after this one
# does not find the port still taken.
cleanup() {
	if [ -f "$WORK/logs/nginx.pid" ]; then
		_pid=$(cat "$WORK/logs/nginx.pid")
		kill -QUIT "$_pid" 2>/dev/null || true
		_w=0
		while kill -0 "$_pid" 2>/dev/null && [ "$_w" -lt 200 ]; do
			sleep 0.05
			_w=$((_w + 1))
		done
	fi
}
trap cleanup EXIT INT TERM

wait_for() {
	_limit=$1
	shift
	_w=0
	while ! "$@"; do
		_w=$((_w + 1))
		if [ "$_w" -gt $((_limit * 20)) ]; then
			return 1
		fi
		sleep 0.05
	done
}

alive_answers() {
	[ "$(curl -s --max-time 2 "http://127.0.0.1:$PORT/alive" 2>/dev/null)" = alive ]
}
wait_for 10 alive_answers || {
	echo "ci/memory.sh: nginx does not answer on port $PORT" >&2
	cat "$WORK/logs/error.log" >&2
	exit 1
}

master=$(cat "$WORK/logs/nginx.pid")
worker=$(pgrep -P "$master" -f 'worker process' | head -1)
[ -n "$worker" ] || { echo "ci/memory.sh: no worker" >&2; exit 1; }

# A figure that cannot be read is a failure, not a zero.
kb() {
	_v=$(sed -n "s/^$1:[[:space:]]*\\([0-9][0-9]*\\) kB\$/\\1/p" \
		"/proc/$worker/status")
	if [ -z "$_v" ]; then
		echo "ci/memory.sh: no $1 in /proc/$worker/status" >&2
		exit 1
	fi
	echo "$_v"
}

fail=0
note() {
	echo "  $1" >&2
	fail=1
}

echo "--- warming the worker up ---"
i=0
while [ "$i" -lt 8 ]; do
	curl -s -o /dev/null --max-time 20 "http://127.0.0.1:$PORT/id/$SMALL_ID" ||
		true
	i=$((i + 1))
done
echo "  8 small downloads"

big_len=$(wc -c < "$MONGO_BIG" | tr -d ' ')
limit=$((4 * CS / 1024))

echo "--- one client reading $big_len bytes at $RATE/s ---"
base=$(kb VmRSS)
if ! echo 5 > "/proc/$worker/clear_refs" 2>/dev/null; then
	echo "ci/memory.sh: cannot reset the peak of /proc/$worker" >&2
	exit 2
fi

out=$(curl -s -o "$WORK/out/big.bin" -w '%{http_code} %{time_total}' \
	--limit-rate "$RATE" --max-time 120 \
	"http://127.0.0.1:$PORT/id/$BIG_ID" || true)
peak=$(kb VmHWM)
grew=$((peak - base))

if [ "${out%% *}" = 200 ] && cmp -s "$WORK/out/big.bin" "$MONGO_BIG"; then
	echo "  200 after ${out#* } s, byte for byte"
else
	note "the download answered \"$out\""
fi

echo "  the worker: $base kB before, $peak kB at the peak, $grew kB more"
echo "  allowed: $limit kB, four chunks of $CS bytes; the file is $((big_len / 1024)) kB"

if [ "$grew" -gt "$limit" ]; then
	note "the worker grew by $grew kB for one slow client"
fi

if grep -E '\[alert\]|\[emerg\]|exited on signal|exited with code [1-9]' "$WORK/logs/error.log"; then
	note "the log carries an alert, an emerg or a worker that died"
fi

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
	{
		echo "### GridFS: one client reading ${big_len} bytes at ${RATE}/s"
		echo
		echo "| worker | kB |"
		echo "|---|---|"
		echo "| before | $base |"
		echo "| peak | $peak |"
		echo "| growth | $grew |"
		echo "| allowed | $limit |"
	} >> "$GITHUB_STEP_SUMMARY"
fi

exit $fail
