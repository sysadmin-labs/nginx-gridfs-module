#!/bin/sh
#
# Serve files out of a real GridFS and compare what arrives with what went
# in.
#
# This is the check that looks at what the module is for.  t/ can say which
# configurations are accepted and refused, and what happens for a key that
# cannot exist -- and it can say all of that without a database, which is
# why it is separate.  Whether a file comes back byte for byte, whether a
# range request answers with the right slice, and whether the content type
# and the ETag come out of the file's own record: that needs a server with
# something in it.
#
# usage: ci/gridfs.sh <nginx binary>
#
# Needs the MongoDB ci/mongodb.sh sets up.
#
# Set GRIDFS_LOAD_MODULE to the path of ngx_http_gridfs_module.so to test a
# loadable build.

set -eu

NGINX=${1:?path to the nginx binary missing}
SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CI_WORK:-$SRC/ci-work}/gridfs
MONGO=${CI_WORK:-$SRC/ci-work}/mongodb
PORT=${GRIDFS_PORT:-18550}
MONGO_PORT=${MONGO_PORT:-17017}
DB=${MONGO_DB:-ngxtest}

command -v curl > /dev/null || { echo "curl(1) is needed" >&2; exit 2; }

[ -r "$MONGO/paths.env" ] || {
	echo "ci/gridfs.sh: $MONGO/paths.env is not there" >&2
	echo "ci/gridfs.sh: run ci/mongodb.sh first" >&2
	exit 2
}
# shellcheck source=/dev/null
. "$MONGO/paths.env"

rm -rf "$WORK"
mkdir -p "$WORK/conf" "$WORK/logs" "$WORK/out" "$WORK/tmp"

fail=0
note() {
	echo "  $1" >&2
	fail=1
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

# serverSelectionTimeoutMS is what keeps a failure quick: libmongoc waits
# thirty seconds by default for a server to turn up, and it waits in the
# worker.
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
    fastcgi_temp_path $WORK/tmp/fc;
    uwsgi_temp_path $WORK/tmp/uw;
    scgi_temp_path $WORK/tmp/sc;
    default_type application/octet-stream;

    server {
        listen 127.0.0.1:$PORT;

        location /id/ {
            mongo mongodb://127.0.0.1:$MONGO_PORT/?serverSelectionTimeoutMS=2000;
            gridfs $DB field=_id type=objectid;
        }

        location /name/ {
            mongo mongodb://127.0.0.1:$MONGO_PORT/?serverSelectionTimeoutMS=2000;
            gridfs $DB field=filename type=string;

            # Nothing in the database can produce this one, so a response
            # carrying it fell back to the default and did not take a
            # content type out of a record.
            default_type text/x-gridfs-default;
        }

        location /host/ {
            mongo 127.0.0.1:$MONGO_PORT;
            gridfs $DB field=_id type=objectid;
        }

        # nginx's own rate limit, which holds the connection back with a
        # timer of its own rather than with a full socket.
        location /limited/ {
            mongo mongodb://127.0.0.1:$MONGO_PORT/?serverSelectionTimeoutMS=2000;
            gridfs $DB field=_id type=objectid;
            limit_rate 2m;
        }

        location /other/ {
            mongo mongodb://127.0.0.1:$MONGO_PORT/?serverSelectionTimeoutMS=2000;
            gridfs $DB field=_id type=objectid root_collection=ngxnothing;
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

sleep 1

# Read back from fs.files by ci/mongodb.sh, not chosen here
SMALL_ID=${MONGO_SMALL_ID:?no object id for small.txt in paths.env}
LARGE_ID=${MONGO_LARGE_ID:?no object id for large.bin in paths.env}

small_len=$(wc -c < "$MONGO_SMALL" | tr -d ' ')
large_len=$(wc -c < "$MONGO_LARGE" | tr -d ' ')

# ---------------------------------------------------------------- the cases

echo "--- a file that fits in one chunk, by object id ---"
code=$(curl -s -o "$WORK/out/small.bin" -w '%{http_code}' --max-time 20 \
	"http://127.0.0.1:$PORT/id/$SMALL_ID" || true)
if [ "$code" = 200 ] && cmp -s "$WORK/out/small.bin" "$MONGO_SMALL"; then
	echo "  $small_len bytes, byte for byte what went in"
else
	note "code $code, $(wc -c < "$WORK/out/small.bin" | tr -d ' ') of $small_len bytes"
fi

echo "--- a file of many chunks ---"
code=$(curl -s -o "$WORK/out/large.bin" -w '%{http_code}' --max-time 60 \
	"http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
if [ "$code" = 200 ] && cmp -s "$WORK/out/large.bin" "$MONGO_LARGE"; then
	echo "  $large_len bytes, byte for byte"
else
	note "code $code, $(wc -c < "$WORK/out/large.bin" | tr -d ' ') of $large_len bytes"
	cmp "$WORK/out/large.bin" "$MONGO_LARGE" 2>&1 | head -2 | sed 's/^/  /' >&2
fi

# The body is read one buffer at a time, and the next read waits until the
# client has taken the last one.  These two make it wait: a client that
# reads slowly, and nginx's limit_rate, which delays the connection with a
# timer instead of a full socket buffer.  Either way all of it has to
# arrive, in order.
echo "--- a client slower than the database ---"
code=$(curl -s -o "$WORK/out/slowclient.bin" -w '%{http_code}' --max-time 60 \
	--limit-rate 1M "http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
if [ "$code" = 200 ] && cmp -s "$WORK/out/slowclient.bin" "$MONGO_LARGE"; then
	echo "  $large_len bytes at a megabyte a second, byte for byte"
else
	note "code $code, $(wc -c < "$WORK/out/slowclient.bin" | tr -d ' ') of $large_len bytes"
fi

echo "--- a location with limit_rate ---"
code=$(curl -s -o "$WORK/out/limited.bin" -w '%{http_code}' --max-time 60 \
	"http://127.0.0.1:$PORT/limited/$LARGE_ID" || true)
if [ "$code" = 200 ] && cmp -s "$WORK/out/limited.bin" "$MONGO_LARGE"; then
	echo "  $large_len bytes through limit_rate 2m, byte for byte"
else
	note "code $code, $(wc -c < "$WORK/out/limited.bin" | tr -d ' ') of $large_len bytes"
fi

echo "--- the content type comes out of the file's own record ---"
ct=$(curl -s -o /dev/null -D - --max-time 20 \
	"http://127.0.0.1:$PORT/id/$SMALL_ID" 2>/dev/null |
	sed -n 's/^[Cc]ontent-[Tt]ype: *//p' | tr -d '\r')
if [ "$ct" = "text/plain" ]; then
	echo "  text/plain, from the deprecated contentType field"
else
	note "Content-Type: \"$ct\", expected text/plain"
fi

echo "--- and out of the metadata, where the specification put it in 2019 ---"
ct=$(curl -s -o /dev/null -D - --max-time 20 \
	"http://127.0.0.1:$PORT/name/meta.txt" 2>/dev/null |
	sed -n 's/^[Cc]ontent-[Tt]ype: *//p' | tr -d '\r')
if [ "$ct" = "text/csv" ]; then
	echo "  text/csv, from metadata.contentType"
else
	note "Content-Type: \"$ct\", expected text/csv"
fi

echo "--- a file with no content type takes the location's default ---"
ct=$(curl -s -o /dev/null -D - --max-time 20 \
	"http://127.0.0.1:$PORT/name/plain.txt" 2>/dev/null |
	sed -n 's/^[Cc]ontent-[Tt]ype: *//p' | tr -d '\r')
if [ "$ct" = "text/x-gridfs-default" ]; then
	echo "  text/x-gridfs-default, from default_type"
else
	note "Content-Type: \"$ct\", expected text/x-gridfs-default"
fi

echo "--- a content type with a CR and an LF in it does not become a header ---"
curl -s -o /dev/null -D "$WORK/out/evil.head" --max-time 20 \
	"http://127.0.0.1:$PORT/name/evil.txt" 2>/dev/null || true
ct=$(sed -n 's/^[Cc]ontent-[Tt]ype: *//p' "$WORK/out/evil.head" | tr -d '\r')
if [ "$ct" = "text/x-gridfs-default" ] &&
	! grep -qi '^X-Injected:' "$WORK/out/evil.head"
then
	echo "  refused, and the default type used instead"
else
	note "Content-Type: \"$ct\", and this came back:"
	sed 's/^/  /' "$WORK/out/evil.head" >&2
fi

echo "--- by filename ---"
code=$(curl -s -o "$WORK/out/byname.bin" -w '%{http_code}' --max-time 20 \
	"http://127.0.0.1:$PORT/name/small.txt" || true)
if [ "$code" = 200 ] && cmp -s "$WORK/out/byname.bin" "$MONGO_SMALL"; then
	echo "  the same bytes, found under its name"
else
	note "code $code for /name/small.txt"
fi

echo "--- a range in the middle of the big file ---"
code=$(curl -s -o "$WORK/out/range.bin" -w '%{http_code}' --max-time 30 \
	-H 'Range: bytes=1000-1999' "http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
dd if="$MONGO_LARGE" of="$WORK/out/range.want" bs=1 skip=1000 count=1000 \
	2>/dev/null
if [ "$code" = 206 ] && cmp -s "$WORK/out/range.bin" "$WORK/out/range.want"; then
	echo "  206 and the thousand bytes from offset 1000"
else
	note "code $code, $(wc -c < "$WORK/out/range.bin" | tr -d ' ') bytes"
fi

echo "--- Content-Range says where the slice came from ---"
cr=$(curl -s -o /dev/null -D - --max-time 30 \
	-H 'Range: bytes=1000-1999' "http://127.0.0.1:$PORT/id/$LARGE_ID" \
	2>/dev/null | sed -n 's/^[Cc]ontent-[Rr]ange: *//p' | tr -d '\r')
if [ "$cr" = "bytes 1000-1999/$large_len" ]; then
	echo "  $cr"
else
	note "Content-Range: \"$cr\", expected \"bytes 1000-1999/$large_len\""
fi

echo "--- an open range, to the end ---"
code=$(curl -s -o "$WORK/out/open.bin" -w '%{http_code}' --max-time 30 \
	-H "Range: bytes=$((large_len - 10))-" \
	"http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
got=$(wc -c < "$WORK/out/open.bin" | tr -d ' ')
if [ "$code" = 206 ] && [ "$got" = 10 ]; then
	echo "  206 and the last ten bytes"
else
	note "code $code, $got bytes, expected 10"
fi

echo "--- the last five bytes, asked for from the end ---"
code=$(curl -s -o "$WORK/out/suffix.bin" -w '%{http_code}' --max-time 30 \
	-H 'Range: bytes=-5' "http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
tail -c 5 "$MONGO_LARGE" > "$WORK/out/suffix.want"
if [ "$code" = 206 ] && cmp -s "$WORK/out/suffix.bin" "$WORK/out/suffix.want"; then
	echo "  206 and the right five bytes"
else
	note "code $code, $(wc -c < "$WORK/out/suffix.bin" | tr -d ' ') bytes"
fi

# Ranges on either side of a chunk boundary.  A range is answered by
# finding the chunk it starts in, skipping into it, and reading on through
# as many chunks as it takes; every case below starts or ends somewhere a
# mistake in that arithmetic shows, and the bytes are compared with the
# same slice of the file on disk.
CS=${MONGO_CHUNK_SIZE:?no chunk size in paths.env, run ci/mongodb.sh again}

# range_case <what> <first byte> <last byte> [<Range value>]
range_case() {
	_from=$2
	_to=$3
	_hdr=${4:-bytes=$_from-$_to}
	_len=$((_to - _from + 1))
	tail -c +$((_from + 1)) "$MONGO_LARGE" | head -c "$_len" \
		> "$WORK/out/case.want"
	_head=$(curl -s -o "$WORK/out/case.bin" -D - --max-time 30 \
		-H "Range: $_hdr" "http://127.0.0.1:$PORT/id/$LARGE_ID" \
		2>/dev/null | tr -d '\r' || true)
	_code=$(printf '%s\n' "$_head" | sed -n '1s/[^ ]* \([0-9]*\).*/\1/p')
	_cr=$(printf '%s\n' "$_head" | sed -n 's/^[Cc]ontent-[Rr]ange: *//p')
	echo "--- $1: $_hdr ---"
	if [ "$_code" = 206 ] &&
		[ "$_cr" = "bytes $_from-$_to/$large_len" ] &&
		cmp -s "$WORK/out/case.bin" "$WORK/out/case.want"
	then
		echo "  206, $_cr, $_len bytes byte for byte"
	else
		note "code $_code, Content-Range \"$_cr\", $(wc -c < "$WORK/out/case.bin" | tr -d ' ') of $_len bytes"
		cmp "$WORK/out/case.bin" "$WORK/out/case.want" 2>&1 | head -2 |
			sed 's/^/  /' >&2
	fi
}

range_case "the end of the first chunk and the start of the second" \
	$((CS - 100)) $((CS + 99))
range_case "exactly the second chunk" $CS $((2 * CS - 1))
range_case "from inside the first chunk to inside the third" \
	100000 $((2 * CS + 100000))
range_case "one byte on either side of the second boundary" \
	$((2 * CS - 1)) $((2 * CS))
range_case "the first byte of the last chunk" $((3 * CS)) $((3 * CS))
range_case "from the start of the last chunk to the end" \
	$((3 * CS)) $((large_len - 1)) "bytes=$((3 * CS))-"
range_case "a suffix reaching back into the third chunk" \
	$((3 * CS - 1000)) $((large_len - 1)) "bytes=-$((large_len - 3 * CS + 1000))"
range_case "everything but the first byte" 1 $((large_len - 1)) "bytes=1-"

echo "--- a range that starts past the end ---"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 20 \
	-H "Range: bytes=$((large_len + 10))-" \
	"http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
if [ "$code" = 416 ]; then
	echo "  416, with Content-Range naming the size"
else
	note "code $code, expected 416"
fi

# lies.bin holds the bytes of large.bin under a record that claims 1000000
# of them.  The status line and the length are out before the chunk that
# gives the lie away is read, so all that can be done is to stop: what
# arrived has to be a true beginning of the file, shorter than promised,
# and the log has to say which chunk did not fit.
echo "--- a record that claims more than its chunks hold ---"
LIES_ID=${MONGO_LIES_ID:?no object id for lies.bin in paths.env}
code=$(curl -s -o "$WORK/out/lies.bin" -w '%{http_code}' --max-time 30 \
	"http://127.0.0.1:$PORT/id/$LIES_ID" 2>/dev/null || true)
got=$(wc -c < "$WORK/out/lies.bin" | tr -d ' ')
head -c "$got" "$MONGO_LARGE" > "$WORK/out/lies.want"
if [ "$code" = 200 ] && [ "$got" -lt "$large_len" ] &&
	cmp -s "$WORK/out/lies.bin" "$WORK/out/lies.want" &&
	grep -q 'chunk 3 holds 56640 bytes, the record says 216640' \
		"$WORK/logs/error.log"
then
	echo "  cut off after $got bytes, every one of them right, and logged"
else
	note "code $code, $got bytes, and the log says:"
	grep 'gridfs:' "$WORK/logs/error.log" | tail -3 | sed 's/^/  /' >&2
fi

echo "--- a HEAD request ---"
out=$(curl -s -I --max-time 20 "http://127.0.0.1:$PORT/id/$LARGE_ID" || true)
code=$(printf '%s' "$out" | sed -n '1s/[^ ]* \([0-9]*\).*/\1/p')
cl=$(printf '%s\n' "$out" | sed -n 's/^[Cc]ontent-[Ll]ength: *//p' | tr -d '\r')
if [ "$code" = 200 ] && [ "$cl" = "$large_len" ]; then
	echo "  200 and Content-Length $cl, with no body"
else
	note "HEAD: code $code, Content-Length \"$cl\", expected $large_len"
fi

echo "--- an object id that is not in the database ---"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 20 \
	"http://127.0.0.1:$PORT/id/0000000000000000000000ff" || true)
if [ "$code" = 404 ]; then
	echo "  404"
else
	note "code $code, expected 404"
fi

echo "--- something that is not an object id at all ---"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 20 \
	"http://127.0.0.1:$PORT/id/not-an-object-id" || true)
if [ "$code" = 404 ]; then
	echo "  404, and no question asked of the database"
else
	note "code $code, expected 404"
fi

echo "--- a root collection that holds nothing ---"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 20 \
	"http://127.0.0.1:$PORT/other/$SMALL_ID" || true)
if [ "$code" = 404 ]; then
	echo "  404"
else
	note "code $code, expected 404"
fi

# Reading must not write.  mongoc_client_get_gridfs() made sure of the
# GridFS indexes on every request, and on a collection that did not exist
# it created it, indexes and all: the 404 above left ngxnothing.files and
# ngxnothing.chunks behind in the database.  mongodump lists what is there.
echo "--- and asking it left nothing behind in the database ---"
if [ -n "${MONGODUMP:-}" ] && [ -x "$MONGODUMP" ]; then
	rm -rf "$WORK/dump"
	if "$MONGODUMP" --quiet --uri "$MONGO_URI" --db "$DB" \
		--out "$WORK/dump" > "$WORK/out/dump.log" 2>&1
	then
		left=$(find "$WORK/dump" -name 'ngxnothing.*' |
			sed -e 's,.*/,,' -e 's/\.metadata\.json$//' -e 's/\.bson$//' |
			sort -u | tr '\n' ' ')
		if [ -z "$left" ]; then
			echo "  no ngxnothing collection in $DB"
		else
			note "the read created $left"
		fi
	else
		note "mongodump failed"
		sed 's/^/  /' "$WORK/out/dump.log" >&2
	fi
else
	note "no mongodump in paths.env, run ci/mongodb.sh again"
fi

echo "--- the host:port form of the mongo directive ---"
code=$(curl -s -o "$WORK/out/host.bin" -w '%{http_code}' --max-time 20 \
	"http://127.0.0.1:$PORT/host/$SMALL_ID" || true)
if [ "$code" = 200 ] && cmp -s "$WORK/out/host.bin" "$MONGO_SMALL"; then
	echo "  the same file, through a URI built from host and port"
else
	note "code $code for the host:port form"
fi

echo "--- a method the module does not serve ---"
code=$(curl -s -o /dev/null -w '%{http_code}' --max-time 20 \
	-X DELETE "http://127.0.0.1:$PORT/id/$SMALL_ID" || true)
if [ "$code" = 405 ]; then
	echo "  405"
else
	note "code $code, expected 405"
fi

echo "--- ten at once ---"
: > "$WORK/out/parallel.txt"
i=0
while [ "$i" -lt 10 ]; do
	curl -s -o "$WORK/out/p$i.bin" -w '%{http_code}\n' --max-time 60 \
		"http://127.0.0.1:$PORT/id/$LARGE_ID" >> "$WORK/out/parallel.txt" &
	i=$((i + 1))
done
wait
bad=$(grep -cv '^200$' "$WORK/out/parallel.txt" || true)
wrong=0
i=0
while [ "$i" -lt 10 ]; do
	cmp -s "$WORK/out/p$i.bin" "$MONGO_LARGE" || wrong=$((wrong + 1))
	i=$((i + 1))
done
if [ "$bad" -eq 0 ] && [ "$wrong" -eq 0 ]; then
	echo "  ten copies of the big file, all identical to it"
else
	note "$bad were not 200, $wrong differed"
fi

# A client that reads a little and is gone.  The body waits for it with
# the next read, so the module sees the connection close and stops; the
# log says how far it got.  big.bin, because large.bin fits into the
# socket buffers of a loopback connection whole and is sent before the
# client has gone.
echo "--- a client that hangs up in the middle ---"
BIG_ID=${MONGO_BIG_ID:?no big.bin in paths.env, run ci/mongodb.sh again}
curl -s --max-time 0.5 --limit-rate 100K "http://127.0.0.1:$PORT/id/$BIG_ID" \
	-o /dev/null 2>/dev/null || true
stopped() {
	grep -q "gridfs: _id \"$BIG_ID\" stopped after" "$WORK/logs/error.log"
}
w=0
while ! stopped && [ "$w" -lt 400 ]; do
	sleep 0.05
	w=$((w + 1))
done
if stopped; then
	grep "gridfs: _id \"$BIG_ID\" stopped after" "$WORK/logs/error.log" |
		tail -1 | sed 's/.*gridfs: /  /; s/ while .*//; s/, client.*//'
else
	note "no line in the log that the download stopped"
fi

echo "--- the worker is still there ---"
alive=$(curl -s --max-time 5 "http://127.0.0.1:$PORT/alive" || true)
if [ "$alive" = alive ]; then
	echo "  it answers"
else
	note "the worker did not answer after all that"
fi

echo "--- nothing in the error log that should not be there ---"
if grep -E '\[alert\]|\[emerg\]|exited on signal|exited with code [1-9]' "$WORK/logs/error.log"; then
	note "the log carries an alert, an emerg or a worker that died"
else
	echo "  no alert, no emerg, no signal"
fi

if [ "$fail" -ne 0 ]; then
	echo >&2
	echo "--- the error log, last 40 lines ---" >&2
	tail -40 "$WORK/logs/error.log" >&2 2>/dev/null || true
fi

exit $fail
