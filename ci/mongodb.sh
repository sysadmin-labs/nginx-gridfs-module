#!/bin/sh
#
# Put a MongoDB where the tests can reach it, with the test files in GridFS.
#
# usage: ci/mongodb.sh
#
#     MONGO_PORT   port to listen on, 17017 by default
#     MONGO_DB     database to use, ngxtest by default
#     MONGO_FROM_PATH
#                  when set, take mongod and the tools from PATH on Linux
#                  too, instead of the pinned Ubuntu archives
#
# On Linux the server and the tools come from MongoDB's own archives,
# pinned by digest in .github/versions.env and unpacked under ci-work/, so
# there is nothing to install and nothing of the host's to disturb: Ubuntu
# dropped MongoDB over the licence change.  MongoDB publishes no FreeBSD
# archive, so there the installed ones are used -- databases/mongodb70 and
# databases/mongodb-tools.
#
# MONGO_FROM_PATH is for a Linux the Ubuntu build is not made for, such as
# a RHEL 9 or Rocky 9 machine: put MongoDB's own archives for that system
# on PATH and the rest of this runs unchanged.  The continuous integration
# never sets it.
#
# It leaves an already running server on that port alone.

set -eu

PORT=${MONGO_PORT:-17017}
DB=${MONGO_DB:-ngxtest}
SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CI_WORK:-$SRC/ci-work}/mongodb

PINS=$SRC/.github/versions.env
[ -r "$PINS" ] || {
	echo "ci/mongodb.sh: cannot read $PINS" >&2
	exit 1
}
# shellcheck source=../.github/versions.env
. "$PINS"

if command -v nc > /dev/null 2>&1 && nc -z 127.0.0.1 "$PORT" 2>/dev/null; then
	echo "ci/mongodb.sh: something already listens on port $PORT"
	exit 0
fi

rm -rf "$WORK"
mkdir -p "$WORK/data" "$WORK/dl"

# Where the server and the tools come from.  MongoDB publishes archives for
# Linux, macOS and Windows and none for FreeBSD, so this takes the pinned
# archives where they exist and what is installed where they do not --
# FreeBSD has the server in its ports tree, databases/mongodb70 and newer
# with databases/mongodb-tools beside it.  Either way the server runs out
# of ci-work/ on a port of its own and nothing of the host's is touched.
if [ "$(uname -s)" = Linux ] && [ -z "${MONGO_FROM_PATH:-}" ]; then
	base=https://fastdl.mongodb.org

	"$SRC/ci/fetch-verify.sh" \
		"$base/linux/mongodb-linux-x86_64-ubuntu2204-$MONGODB_VERSION.tgz" \
		"$MONGODB_SHA256" "$WORK/dl/mongodb.tgz"

	"$SRC/ci/fetch-verify.sh" \
		"$base/tools/db/mongodb-database-tools-ubuntu2204-x86_64-$MONGOTOOLS_VERSION.tgz" \
		"$MONGOTOOLS_SHA256" "$WORK/dl/mongotools.tgz"

	tar xzf "$WORK/dl/mongodb.tgz" -C "$WORK"
	tar xzf "$WORK/dl/mongotools.tgz" -C "$WORK"

	MONGOD=$WORK/mongodb-linux-x86_64-ubuntu2204-$MONGODB_VERSION/bin/mongod
	TOOLS=$WORK/mongodb-database-tools-ubuntu2204-x86_64-$MONGOTOOLS_VERSION/bin
	MONGOFILES=$TOOLS/mongofiles
	MONGOEXPORT=$TOOLS/mongoexport
	MONGOIMPORT=$TOOLS/mongoimport
	MONGODUMP=$TOOLS/mongodump
else
	for t in mongod mongofiles mongoexport mongoimport mongodump; do
		command -v "$t" > /dev/null 2>&1 || {
			if [ -n "${MONGO_FROM_PATH:-}" ]; then
				echo "ci/mongodb.sh: MONGO_FROM_PATH is set and $t is not on PATH" >&2
				exit 2
			fi
			echo "ci/mongodb.sh: MongoDB publishes no archive for $(uname -s)," >&2
			echo "ci/mongodb.sh: and $t is not installed either, so this cannot" >&2
			echo "ci/mongodb.sh: run here.  The module builds and the suite in t/" >&2
			echo "ci/mongodb.sh: runs; only this script needs a server.  On FreeBSD:" >&2
			echo "ci/mongodb.sh: pkg install mongodb70 mongodb-tools" >&2
			exit 2
		}
	done

	MONGOD=$(command -v mongod)
	MONGOFILES=$(command -v mongofiles)
	MONGOEXPORT=$(command -v mongoexport)
	MONGOIMPORT=$(command -v mongoimport)
	MONGODUMP=$(command -v mongodump)
fi

[ -x "$MONGOD" ] || { echo "ci/mongodb.sh: no mongod at $MONGOD" >&2; exit 1; }
[ -x "$MONGOFILES" ] || {
	echo "ci/mongodb.sh: no mongofiles at $MONGOFILES" >&2
	exit 1
}
[ -x "$MONGOEXPORT" ] || {
	echo "ci/mongodb.sh: no mongoexport at $MONGOEXPORT" >&2
	exit 1
}
[ -x "$MONGOIMPORT" ] || {
	echo "ci/mongodb.sh: no mongoimport at $MONGOIMPORT" >&2
	exit 1
}
[ -x "$MONGODUMP" ] || {
	echo "ci/mongodb.sh: no mongodump at $MONGODUMP" >&2
	exit 1
}

"$MONGOD" --version | sed -n '1s/^/ci\/mongodb.sh: /p'

"$MONGOD" \
	--dbpath "$WORK/data" \
	--bind_ip 127.0.0.1 \
	--port "$PORT" \
	--logpath "$WORK/mongod.log" \
	--pidfilepath "$WORK/mongod.pid" \
	--fork > "$WORK/fork.log" 2>&1 || {
	cat "$WORK/fork.log" >&2
	tail -40 "$WORK/mongod.log" >&2 2>/dev/null || true
	exit 1
}

echo "ci/mongodb.sh: mongod is up on port $PORT"

# ----------------------------------------------------------------- the files
#
# One small enough to live in a single GridFS chunk and one far bigger, so
# that reading across chunk boundaries is part of what the tests ask.  The
# contents are generated rather than random: a comparison has to be able to
# say which byte went wrong.
#
# large.bin is 840000 bytes, three whole chunks of mongofiles' 261120 and
# a short fourth one.  It used to be 120000, which is less than one chunk:
# the "file of many chunks" in ci/gridfs.sh was a file of exactly one, and
# neither reading across a chunk boundary nor a range starting in a later
# chunk was ever asked.  The size is checked against the record further
# down, so a tool with a different default chunk size cannot quietly turn
# it back into a one-chunk file.

seq 1 100 > "$WORK/small.txt"

# big.bin, 16.8 MB, is for ci/memory.sh: big enough that a worker holding
# all of it for one slow client shows, next to the two buffers it is
# supposed to hold.
awk 'BEGIN {
	for (i = 0; i < 280000; i++)
		printf "%07d-the quick brown fox jumps over the lazy dog-%07d\n", i, i
}' > "$WORK/big.bin"
awk 'BEGIN {
	for (i = 0; i < 14000; i++)
		printf "%07d-the quick brown fox jumps over the lazy dog-%07d\n", i, i
}' > "$WORK/large.bin"

# The database is named with --db and not in the path of the URI.
# mongofiles with a URI that carries a database wrote its files somewhere
# else -- "mongofiles list" through the same URI listed them happily, while
# mongoexport and the module, both looking in $DB, found an empty
# collection.  That was the reason every lookup answered 404.  mongoexport
# refuses --db together with a database in the URI, so neither gets one.
uri="mongodb://127.0.0.1:$PORT"

# --local is what names the file on disk; the first argument is the name it
# gets in GridFS.  Handing the path over as the name, which is what
# "mongofiles put <path>" does, stores the whole path -- and then nothing
# can be asked for by a sensible name.
#
# None of them is given a --type.  mongofiles accepts the option and
# writes the content type nowhere -- the records below say so themselves,
# with an empty metadata document and no contentType field -- and it is
# why the content-type case was answered with the default type for a
# while.  The records that need one get their field written straight into
# them further down, each in the place its own case is about.  plain.txt
# keeps none at all, so that the location's default_type has to be used.
for name in small.txt plain.txt meta.txt evil.txt; do
	"$MONGOFILES" --uri "$uri" --db "$DB" --quiet \
		put "$name" --local "$WORK/small.txt" > /dev/null
done

"$MONGOFILES" --uri "$uri" --db "$DB" --quiet \
	put large.bin --local "$WORK/large.bin" > /dev/null

"$MONGOFILES" --uri "$uri" --db "$DB" --quiet \
	put big.bin --local "$WORK/big.bin" > /dev/null

# The same bytes once more, under a record that is made to lie about them
# further down.
"$MONGOFILES" --uri "$uri" --db "$DB" --quiet \
	put lies.bin --local "$WORK/large.bin" > /dev/null

echo "ci/mongodb.sh: database $DB holds:"
"$MONGOFILES" --uri "$uri" --db "$DB" --quiet list | sed 's/^/ci\/mongodb.sh:   /'

# The object ids are read back rather than chosen.  "mongofiles put_id"
# takes an id, but what it makes of one is its business and not something to
# rely on; mongoexport prints what is actually in fs.files, and an ObjectId
# comes out as {"$oid":"..."} -- which also says it is an ObjectId and not a
# string that looks like one.
# The whole document rather than selected fields, and stderr kept: a
# mongoexport that refuses an option would otherwise say so into /dev/null
# and look like an empty collection.
# --out rather than stdout: mongoexport writes its documents to the file it
# is given, and asking for stdout inside a command substitution came back
# empty with nothing on stderr either.
"$MONGOEXPORT" --uri "$uri" --db "$DB" --collection fs.files \
	--out "$WORK/files.json" > "$WORK/mongoexport.log" 2>&1 || {
	echo "ci/mongodb.sh: mongoexport failed" >&2
	sed 's/^/ci\/mongodb.sh:   /' "$WORK/mongoexport.log" >&2 2>/dev/null || true
	exit 1
}

files_json=$(cat "$WORK/files.json" 2>/dev/null)

if [ -z "$files_json" ]; then
	echo "ci/mongodb.sh: mongoexport wrote no documents for fs.files" >&2
	sed 's/^/ci\/mongodb.sh:   /' "$WORK/mongoexport.log" >&2 2>/dev/null || true
	exit 1
fi

oid_of() {
	printf '%s\n' "$files_json" |
		grep -F "\"filename\":\"$1\"" |
		sed -n 's/.*"\$oid":"\([0-9a-f]*\)".*/\1/p' |
		head -1
}

small_id=$(oid_of small.txt)
large_id=$(oid_of large.bin)
plain_id=$(oid_of plain.txt)
meta_id=$(oid_of meta.txt)
evil_id=$(oid_of evil.txt)
lies_id=$(oid_of lies.bin)
big_id=$(oid_of big.bin)

for pair in "small.txt:$small_id" "large.bin:$large_id" \
	"plain.txt:$plain_id" "meta.txt:$meta_id" "evil.txt:$evil_id" \
	"lies.bin:$lies_id" "big.bin:$big_id"
do
	if [ -z "${pair#*:}" ]; then
		echo "ci/mongodb.sh: no object id for ${pair%%:*} in fs.files" >&2
		printf '%s\n' "$files_json" | sed 's/^/ci\/mongodb.sh:   /' >&2
		exit 1
	fi
done

echo "ci/mongodb.sh: small.txt is $small_id, large.bin is $large_id"

# The chunk size is read out of the record too, for the ranges that are
# meant to start and end on either side of a chunk boundary.
chunk_size=$(printf '%s\n' "$files_json" |
	grep -F '"filename":"large.bin"' |
	sed -n 's/.*"chunkSize":\([0-9]*\).*/\1/p' | head -1)
large_len=$(wc -c < "$WORK/large.bin" | tr -d ' ')

if [ -z "$chunk_size" ] || [ "$chunk_size" -le 0 ]; then
	echo "ci/mongodb.sh: no chunkSize for large.bin in fs.files" >&2
	exit 1
fi
if [ "$large_len" -le $((3 * chunk_size)) ]; then
	echo "ci/mongodb.sh: large.bin is $large_len bytes, which is not more" >&2
	echo "ci/mongodb.sh: than three chunks of $chunk_size" >&2
	exit 1
fi
echo "ci/mongodb.sh: large.bin is $large_len bytes in chunks of $chunk_size"

# ------------------------------------------------------- the content types
#
# Each of the three cases needs its content type in a particular place, and
# that is written here rather than left to a tool:
#
#   small.txt  the top-level contentType, deprecated out of the GridFS
#              specification in 2019 and still what a file written before
#              that carries
#   meta.txt   metadata.contentType, where it has belonged since
#   evil.txt   a value with a CR and an LF in it, which has to be refused
#              rather than ending the header and starting one of its own
#
# and lies.bin gets a length of 1000000 for its 840000 bytes.  Its fourth
# chunk then holds 56640 bytes where the record says 216640, and the body
# has to stop there instead of going out with a hole in it.
#
# --mode=merge sets those fields and leaves the rest of each record alone.
# The ids are the ones just read out of fs.files, so there is nothing for
# the upsert to insert.
cat > "$WORK/types.json" <<EOF
{"_id":{"\$oid":"$small_id"},"contentType":"text/plain"}
{"_id":{"\$oid":"$meta_id"},"metadata":{"contentType":"text/csv"}}
{"_id":{"\$oid":"$evil_id"},"contentType":"text/plain\r\nX-Injected: yes"}
{"_id":{"\$oid":"$lies_id"},"length":1000000}
EOF

"$MONGOIMPORT" --uri "$uri" --db "$DB" --collection fs.files \
	--mode=merge --upsertFields _id --file "$WORK/types.json" \
	> "$WORK/mongoimport.log" 2>&1 || {
	echo "ci/mongodb.sh: mongoimport failed" >&2
	sed 's/^/ci\/mongodb.sh:   /' "$WORK/mongoimport.log" >&2 2>/dev/null || true
	exit 1
}

# What is actually in the records now, which is the thing every answer
# below is compared against.
"$MONGOEXPORT" --uri "$uri" --db "$DB" --collection fs.files \
	--out "$WORK/files.json" > "$WORK/mongoexport.log" 2>&1 || {
	echo "ci/mongodb.sh: mongoexport failed" >&2
	sed 's/^/ci\/mongodb.sh:   /' "$WORK/mongoexport.log" >&2 2>/dev/null || true
	exit 1
}
sed 's/^/ci\/mongodb.sh:   /' "$WORK/files.json"

cat > "$WORK/paths.env" <<EOF
MONGO_WORK=$WORK
MONGO_SMALL=$WORK/small.txt
MONGO_LARGE=$WORK/large.bin
MONGO_URI=$uri
MONGO_SMALL_ID=$small_id
MONGO_LARGE_ID=$large_id
MONGO_CHUNK_SIZE=$chunk_size
MONGODUMP=$MONGODUMP
MONGO_PLAIN_ID=$plain_id
MONGO_LIES_ID=$lies_id
MONGO_BIG=$WORK/big.bin
MONGO_BIG_ID=$big_id
EOF
