#!/bin/sh
#
# Measure what a slow MongoDB does to everything else a worker serves.
#
# usage: ci/blocking.sh <nginx binary>
#
#     BLOCKING_EXPECT      blocks (the default) or does-not-block
#     BLOCKING_DELAY       seconds every find and getMore reply is held
#                          back, 2 by default
#     BLOCKING_RUNS        how often each measurement is taken, 5
#     BLOCKING_PORT        nginx, 18560 by default
#     BLOCKING_PROXY_PORT  the slow proxy, 18561 by default
#     MONGO_PORT           the real mongod of ci/mongodb.sh, 17017
#
# Needs the MongoDB ci/mongodb.sh sets up, and python3 for the proxy.
#
# One worker, two locations: /slow/ reads GridFS through ci/slowmongo.py,
# which holds every reply to a query back for BLOCKING_DELAY seconds, and
# /alive answers with a return and asks nobody anything.  A download is
# started, the test waits until the proxy says it holds that download's
# query, and only then asks /alive.  The time /alive takes is the number
# this is about.
#
# The handler calls libmongoc in the worker and libmongoc blocks, so
# today /alive waits until the download is through.  That is what
# BLOCKING_EXPECT=blocks says, and the run fails if /alive comes back
# quickly: the measurement then no longer describes the module, and
# whoever changed that has to change the expectation with it.  Once the
# reads are off the event loop the workflow sets does-not-block, and the
# same run then fails on a worker that stalls again.
#
# The verdict per run is drawn at half the delay.  /alive takes a few
# milliseconds when nothing is in its way and at least the rest of one held
# reply when something is, so the two outcomes are a whole delay apart and
# a slow machine does not move one into the other.

set -eu

NGINX=${1:?path to the nginx binary missing}
SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CI_WORK:-$SRC/ci-work}/blocking
MONGO=${CI_WORK:-$SRC/ci-work}/mongodb
PORT=${BLOCKING_PORT:-18560}
PROXY_PORT=${BLOCKING_PROXY_PORT:-18561}
MONGO_PORT=${MONGO_PORT:-17017}
DB=${MONGO_DB:-ngxtest}
DELAY=${BLOCKING_DELAY:-2}
RUNS=${BLOCKING_RUNS:-5}
EXPECT=${BLOCKING_EXPECT:-blocks}

case $EXPECT in
blocks|does-not-block) ;;
*)
	echo "ci/blocking.sh: BLOCKING_EXPECT is blocks or does-not-block," >&2
	echo "ci/blocking.sh: not \"$EXPECT\"" >&2
	exit 2
	;;
esac

command -v curl > /dev/null || { echo "curl(1) is needed" >&2; exit 2; }
command -v python3 > /dev/null || { echo "python3 is needed" >&2; exit 2; }

[ -r "$MONGO/paths.env" ] || {
	echo "ci/blocking.sh: $MONGO/paths.env is not there" >&2
	echo "ci/blocking.sh: run ci/mongodb.sh first" >&2
	exit 2
}
# shellcheck source=/dev/null
. "$MONGO/paths.env"

SMALL_ID=${MONGO_SMALL_ID:?no object id for small.txt in paths.env}

rm -rf "$WORK"
mkdir -p "$WORK/conf" "$WORK/logs" "$WORK/out" "$WORK/tmp"

# milliseconds from curl's seconds, and the threshold in the same unit
ms() { awk -v s="$1" 'BEGIN { printf "%d", s * 1000 + 0.5 }'; }
half=$(awk -v d="$DELAY" 'BEGIN { printf "%d", d * 500 }')

# ---------------------------------------------------------- the slow proxy

PROXY_LOG=$WORK/proxy.log
: > "$PROXY_LOG"
python3 -I "$SRC/ci/slowmongo.py" "$PROXY_PORT" "$MONGO_PORT" "$DELAY" \
	"$PROXY_LOG" > "$WORK/proxy.out" 2>&1 &
proxy_pid=$!

ngx_started=
# Waits for the master to be gone, so that a run straight after this one
# does not find the port still taken.
cleanup() {
	if [ -n "$ngx_started" ] && [ -f "$WORK/logs/nginx.pid" ]; then
		_pid=$(cat "$WORK/logs/nginx.pid")
		kill -QUIT "$_pid" 2>/dev/null || true
		_w=0
		while kill -0 "$_pid" 2>/dev/null && [ "$_w" -lt 400 ]; do
			sleep 0.05
			_w=$((_w + 1))
		done
	fi
	kill "$proxy_pid" 2>/dev/null || true
}
trap cleanup EXIT INT TERM

# wait_for <seconds> <command...>: poll until the command succeeds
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

proxy_up() { grep -q '^listening ' "$PROXY_LOG"; }
wait_for 10 proxy_up || {
	echo "ci/blocking.sh: the proxy did not come up" >&2
	cat "$WORK/proxy.out" >&2
	exit 1
}

# --------------------------------------------------------------- the nginx

ngx_user=
if [ "$(id -u)" = 0 ]; then
	ngx_user="user root $(id -gn);"
fi

ngx_load=
if [ -n "${GRIDFS_LOAD_MODULE:-}" ]; then
	ngx_load="load_module $GRIDFS_LOAD_MODULE;"
fi

# socketTimeoutMS well above what the proxy holds a reply for, so that the
# driver waits instead of giving up and the download comes back whole.
cat > "$WORK/conf/nginx.conf" <<EOF
$ngx_load
$ngx_user
daemon on;
master_process on;
worker_processes 1;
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

        location /slow/ {
            mongo mongodb://127.0.0.1:$PROXY_PORT/?serverSelectionTimeoutMS=5000&socketTimeoutMS=60000;
            gridfs $DB field=_id type=objectid;
        }

        location /fast/ {
            mongo mongodb://127.0.0.1:$MONGO_PORT/?serverSelectionTimeoutMS=5000;
            gridfs $DB field=_id type=objectid;
        }

        location = /alive {
            return 200 'alive';
        }
    }
}
EOF

"$NGINX" -t -c "$WORK/conf/nginx.conf" -p "$WORK" > "$WORK/out/t.log" 2>&1 ||
	{ cat "$WORK/out/t.log"; exit 1; }
"$NGINX" -c "$WORK/conf/nginx.conf" -p "$WORK"
ngx_started=1

alive_answers() {
	[ "$(curl -s --max-time 2 "http://127.0.0.1:$PORT/alive" 2>/dev/null)" = alive ]
}
wait_for 10 alive_answers || {
	echo "ci/blocking.sh: nginx does not answer on port $PORT" >&2
	cat "$WORK/logs/error.log" >&2
	exit 1
}

# One curl for /alive, its time in milliseconds on stdout.  The ceiling is
# generous: a worker that never comes back is a finding too, and it must
# come out as a number and not as a hung job.
alive_ms() {
	out=$(curl -s -o "$WORK/out/alive.body" -w '%{http_code} %{time_total}' \
		--max-time $((DELAY * 10 + 10)) "http://127.0.0.1:$PORT/alive" ||
		true)
	if [ "${out%% *}" != 200 ] ||
		[ "$(cat "$WORK/out/alive.body" 2>/dev/null)" != alive ]
	then
		echo "ci/blocking.sh: /alive answered \"$out\"" >&2
		echo 999999
		return
	fi
	ms "${out#* }"
}

holds() { grep -c '^hold ' "$PROXY_LOG" || true; }

# start_slow <name>: a download through the proxy in the background,
# code and time written to out/<name>.res
start_slow() {
	curl -s -o "$WORK/out/$1.bin" -w '%{http_code} %{time_total}\n' \
		--max-time $((DELAY * 20 + 20)) \
		"http://127.0.0.1:$PORT/slow/$SMALL_ID" > "$WORK/out/$1.res" \
		2>/dev/null &
}

# the download whose query the proxy holds now has come further than <n>
held_beyond() { [ "$(holds)" -gt "$1" ]; }

fail=0
note() {
	echo "  $1" >&2
	fail=1
}

summary=$WORK/summary.md
{
	echo "### GridFS: one worker, MongoDB answering queries after ${DELAY} s"
	echo
	echo "Expected: $EXPECT"
	echo
	echo "| measurement | ms |"
	echo "|---|---|"
} > "$summary"

row() { echo "| $1 | $2 |" >> "$summary"; }

# ---------------------------------------------------------------- the runs

echo "--- /alive with nothing else to do ---"
i=1
while [ "$i" -le "$RUNS" ]; do
	t=$(alive_ms)
	echo "  run $i: $t ms"
	row "idle /alive, run $i" "$t"
	i=$((i + 1))
done

echo "--- the same file straight from mongod, no delay ---"
out=$(curl -s -o "$WORK/out/fast.bin" -w '%{http_code} %{time_total}' \
	--max-time 30 "http://127.0.0.1:$PORT/fast/$SMALL_ID" || true)
if [ "${out%% *}" = 200 ] && cmp -s "$WORK/out/fast.bin" "$MONGO_SMALL"; then
	echo "  $(ms "${out#* }") ms"
	row "direct download" "$(ms "${out#* }")"
else
	note "the direct download answered \"$out\""
fi

echo "--- round trips one download costs ---"
before=$(wc -l < "$PROXY_LOG")
out=$(curl -s -o "$WORK/out/count.bin" -w '%{http_code} %{time_total}' \
	--max-time $((DELAY * 20 + 20)) \
	"http://127.0.0.1:$PORT/slow/$SMALL_ID" || true)
if [ "${out%% *}" = 200 ] && cmp -s "$WORK/out/count.bin" "$MONGO_SMALL"; then
	tail -n +"$((before + 1))" "$PROXY_LOG" | grep '^ask ' |
		grep -v -E '^ask (hello|isMaster|ismaster) ' > "$WORK/out/asks.txt" ||
		true
	n=$(wc -l < "$WORK/out/asks.txt" | tr -d ' ')
	held=$(grep -c -E '^ask (find|getMore) ' "$WORK/out/asks.txt" || true)
	echo "  $(ms "${out#* }") ms, $n commands, $held of them held:"
	sed 's/^ask /    /' "$WORK/out/asks.txt"
	row "slow download alone ($n commands, $held held)" "$(ms "${out#* }")"
	# One record, one chunk: the file is looked up and its only chunk is
	# read, and nothing else is asked.  mongoc_client_get_gridfs() used to
	# send a listIndexes for each of the two collections first, on every
	# request, which on a distant MongoDB is two round trips before the
	# first byte.
	want=$(printf 'ask find fs.files\nask find fs.chunks')
	if [ "$(cat "$WORK/out/asks.txt")" != "$want" ]; then
		note "expected exactly a find on fs.files and one on fs.chunks"
	fi
else
	note "the slow download answered \"$out\""
fi

echo "--- /alive while a slow download is stuck in the database ---"
blocked=0
free=0
i=1
while [ "$i" -le "$RUNS" ]; do
	h=$(holds)
	start_slow "run$i"
	slow_pid=$!
	if ! wait_for $((DELAY * 5 + 10)) held_beyond "$h"; then
		note "run $i: the proxy never held a query of this download"
		wait "$slow_pid" || true
		i=$((i + 1))
		continue
	fi
	t=$(alive_ms)
	wait "$slow_pid" || true
	res=$(cat "$WORK/out/run$i.res" 2>/dev/null || true)
	if [ "${res%% *}" != 200 ] || ! cmp -s "$WORK/out/run$i.bin" "$MONGO_SMALL"
	then
		note "run $i: the slow download itself answered \"$res\""
	fi
	slow=$(ms "${res#* }")
	if [ "$t" -gt "$half" ]; then
		verdict=blocked
		blocked=$((blocked + 1))
	else
		verdict=free
		free=$((free + 1))
	fi
	echo "  run $i: /alive $t ms, the download $slow ms, $verdict"
	row "/alive during a slow download, run $i ($verdict)" "$t"
	row "that slow download, run $i" "$slow"
	i=$((i + 1))
done

echo "--- two slow downloads at once ---"
start_slow par1
p1=$!
start_slow par2
p2=$!
wait "$p1" || true
wait "$p2" || true
r1=$(cat "$WORK/out/par1.res" 2>/dev/null || true)
r2=$(cat "$WORK/out/par2.res" 2>/dev/null || true)
if [ "${r1%% *}" = 200 ] && [ "${r2%% *}" = 200 ]; then
	a=$(ms "${r1#* }")
	b=$(ms "${r2#* }")
	echo "  $a ms and $b ms"
	row "two at once, the first" "$a"
	row "two at once, the second" "$b"
else
	note "two at once answered \"$r1\" and \"$r2\""
fi

echo "--- /alive after the client of a slow download has hung up ---"
h=$(holds)
curl -s -o /dev/null --max-time "$(awk -v d="$DELAY" 'BEGIN { print d / 4 }')" \
	"http://127.0.0.1:$PORT/slow/$SMALL_ID" 2>/dev/null &
gone_pid=$!
if wait_for $((DELAY * 5 + 10)) held_beyond "$h"; then
	wait "$gone_pid" || true
	t=$(alive_ms)
	echo "  $t ms after the client was gone"
	row "/alive after the client hung up" "$t"
else
	wait "$gone_pid" || true
	note "the proxy never held a query of the abandoned download"
fi

# ---------------------------------------------------------------- verdict

echo "--- verdict, at ${half} ms ---"
echo "  $blocked of $RUNS runs blocked, $free did not, expected: $EXPECT"
{
	echo
	echo "$blocked of $RUNS runs blocked /alive beyond ${half} ms."
} >> "$summary"

case $EXPECT in
blocks)
	if [ "$blocked" -ne "$RUNS" ]; then
		note "expected every run to block, $free did not"
		note "if the module no longer blocks, set BLOCKING_EXPECT=does-not-block"
	fi
	;;
does-not-block)
	if [ "$free" -ne "$RUNS" ]; then
		note "expected no run to block, $blocked did"
	fi
	;;
esac

if grep -E '\[alert\]|\[emerg\]|exited on signal' "$WORK/logs/error.log"; then
	note "the log carries an alert, an emerg or a worker that died"
fi

if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
	cat "$summary" >> "$GITHUB_STEP_SUMMARY"
fi

if [ "$fail" -ne 0 ]; then
	echo >&2
	echo "--- the error log, last 40 lines ---" >&2
	tail -40 "$WORK/logs/error.log" >&2 2>/dev/null || true
	echo "--- the proxy log, last 40 lines ---" >&2
	tail -40 "$PROXY_LOG" >&2 2>/dev/null || true
fi

exit $fail
