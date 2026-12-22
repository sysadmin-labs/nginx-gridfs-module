# nginx-gridfs-module

[![Build & Test][build-test-badge]][build-test-link]
[![FreeBSD][freebsd-badge]][freebsd-link]
[![GridFS][gridfs-badge]][gridfs-link]
[![A/UBSan][sanitizers-badge]][sanitizers-link]
[![Valgrind][valgrind-badge]][valgrind-link]
[![Reload][reload-badge]][reload-link]
[![Blocking][blocking-badge]][blocking-link]
[![CodeQL][codeql-badge]][codeql-link]
[![Lint][lint-badge]][lint-link]

[build-test-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/build-test.yml/badge.svg
[build-test-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/build-test.yml
[freebsd-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/freebsd.yml/badge.svg
[freebsd-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/freebsd.yml
[gridfs-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/gridfs.yml/badge.svg
[gridfs-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/gridfs.yml
[sanitizers-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/sanitizers.yml/badge.svg
[sanitizers-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/sanitizers.yml
[valgrind-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/valgrind.yml/badge.svg
[valgrind-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/valgrind.yml
[reload-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/reload.yml/badge.svg
[reload-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/reload.yml
[blocking-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/blocking.yml/badge.svg
[blocking-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/blocking.yml
[codeql-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/codeql.yml/badge.svg
[codeql-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/codeql.yml
[lint-badge]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/lint.yml/badge.svg
[lint-link]: https://github.com/sysadmin-labs/nginx-gridfs-module/actions/workflows/lint.yml

Serve files out of MongoDB's GridFS with nginx.  A location names a database
and a field, the rest of the URI is the key, and the file comes back with
the content type it was stored with, a Last-Modified from its upload date
and an ETag from its md5 -- byte ranges included, so a media player can seek
and a download can be resumed.

## Directives

### mongo

**syntax:** `mongo <uri>`

**syntax:** `mongo <host>[:<port>] ...`

**syntax:** `mongo <replica set> <host>[:<port>] ...`

**context:** location

Where MongoDB is.  The port defaults to 27017.

A single argument beginning with `mongodb://` or `mongodb+srv://` is taken
as a connection URI, as it stands:

```nginx
location /files/ {
    mongo mongodb://127.0.0.1:27017/?serverSelectionTimeoutMS=2000;
    gridfs media field=_id type=objectid;
}
```

That is the form to prefer, and the only way to reach everything the driver
can be told -- TLS, read preferences, the authentication source, and above
all the two timeouts.  `serverSelectionTimeoutMS` is 30 seconds by default.
`socketTimeoutMS`, how long one read may wait for an answer, is five
minutes in libmongoc; where the URI does not say, this module sets it to
**30 seconds**, because a read that waits holds a thread of the pool, and
a reload waits for it (see `gridfs_thread_pool`).  libmongoc retries a read
that timed out once, so a read gives up after about twice the value.
`socketTimeoutMS=0` means libmongoc's five minutes, not no limit.

Two or more arguments are a replica set, the first word being its name:

```nginx
location /files/ {
    mongo rs0 db1.example.org db2.example.org db3.example.org;
    gridfs media;
}
```

The database in the path of a URI is ignored: the database to read is the
one the `gridfs` directive names.

### gridfs

**syntax:** `gridfs <database> [root_collection=<name>] [field=_id|filename] [type=objectid|string|int] [user=<user>] [pass=<password>]`

**context:** location

The database to read, and how to read the key out of the request.

- `root_collection` -- the GridFS prefix, `fs` by default, so the
  collections are `fs.files` and `fs.chunks`
- `field` -- `_id`, the default, or `filename`
- `type` -- how to read the key: `objectid` (the default), `string` or
  `int`.  `field=filename` requires `type=string`
- `user`, `pass` -- credentials, when the URI form is not used.  Both are
  percent-encoded into the URI, so a password with an `@` or a `/` in it
  needs no quoting here

```nginx
location /files/ {
    mongo 127.0.0.1:27017;
    gridfs media field=filename type=string root_collection=uploads;
}
```

`GET /files/holiday.jpg` then answers with the file stored under that name
in `uploads.files`.

A key that cannot name a file -- something that is not an object id where
`type=objectid` is set, or not a number where `type=int` is -- answers 404
without asking MongoDB anything.

The module only reads.  A file costs one `find` on `<root>.files` and one
`find` on `<root>.chunks` per read of up to 255 KiB, and nothing else is
asked; in particular the GridFS indexes are not checked or created, that
is the business of whoever writes the files (`mongofiles` and the drivers
create them).  Every chunk is checked against the record: a chunk that is
missing or holds a different number of bytes than the record says ends
the response there, with the chunk named in the error log, rather than
sending a body with a hole in it.

### gridfs_thread_pool

**syntax:** `gridfs_thread_pool <name>|off`

**default:** `gridfs_thread_pool default` in an nginx built
`--with-threads`, `off` otherwise

**context:** http, server, location

The thread pool MongoDB is asked from.  libmongoc is a blocking library,
so the lookup of a file and every read of its chunks are handed to a
thread of this pool, and the worker goes on serving everything else
meanwhile; when a read is back, the worker sends what it read.  The pool
is nginx's own, defined with `thread_pool` in the main context;
`default`, 32 threads with a queue of 65536, needs no definition.

```nginx
thread_pool gridfs threads=8 max_queue=64;

http {
    gridfs_thread_pool gridfs;
    ...
}
```

`off` asks MongoDB in the worker, as the module always did before: a
worker waiting for MongoDB serves nothing else then, not even a location
that never asks MongoDB anything.  An nginx built without threads has
only `off`, and says so in the log once whenever the configuration is
read, at the start and on a reload.

What a thread pool changes:

- A request whose lookup finds the queue full is answered **503** at once,
  and nginx logs the queue overflow.  A read further into a file that
  finds the queue full, or no free connection to MongoDB, is tried again
  50 ms later: the header is out by then, and a moment of congestion is no
  reason to cut a download off.
- A read in flight cannot be called off.  When the client hangs up, the
  module notices while the read is out, and stops once it is back:
  nothing more is read for that request, and the log says how much of the
  body it got.  Until then the thread and one connection to MongoDB are
  taken, at most for `socketTimeoutMS`.
- A reload or a stop waits for the reads in flight in the same way.  With
  `worker_shutdown_timeout`, an old worker closes its downloads after that
  time and is gone once the read in flight is back.
- A connection of the URI's pool is taken for one lookup or one read and
  given back right after, not held for the whole download, so a slow
  client holds no connection to MongoDB at all.  Give `maxPoolSize` at
  least as many as the threads of the pool, so that no thread finds them
  all taken.
- glibc gives each thread that allocates an arena of its own, and an
  arena keeps what was freed in it.  So a worker grows once by about two
  chunks, half a megabyte, for every thread of the pool that has made a
  read, 16 MB with the 32 threads of `default`; that is bounded by the
  threads and does not grow with the files or the requests.
  `MALLOC_ARENA_MAX` limits it, at the price of the threads sharing
  arenas.

## What it does not do

Writing.  This serves files; `mongofiles`, a driver, or anything else puts
them there.

Several ranges in one request.  One `Range: bytes=a-b` is answered with a
206; a header asking for more than one range is ignored and the whole file
is sent, which a server is allowed to do.  Answering it properly means
building a `multipart/byteranges` body out of a file that is read across a
network.

Waiting without a thread.  With `gridfs_thread_pool off`, or in an nginx
built without threads, a worker fetching a file is not serving anything
else meanwhile.  `ci/blocking.sh` measures it: with one worker and a
MongoDB that takes two seconds per query, a request for a location that
never asks MongoDB anything waits the four seconds of the whole download.
With the thread pool it is answered in a millisecond.

Being the simplest way to put GridFS behind nginx.  A small HTTP service
that reads GridFS with any MongoDB driver, with nginx in front of it
through `proxy_pass`, leaves nginx nothing to wait for: proxying is
non-blocking in nginx from the start, and nginx buffers what the service
sends.  Where a separate service is acceptable, that is often the more
straightforward setup, and this module is then not needed.

Memory does not grow with the file.  A request has one buffer of one
chunk, 255 KiB for files written with the default chunk size, and the next
chunk is read into it only once the client has taken the last one.  A slow
client therefore makes the download slow, not the worker big: one client
reading a 16.8 MB file at 2 MB/s grows the worker by about 700 kB, the
module's buffer and the reply libmongoc reads the chunk into.

## Building

Needs libmongoc: `mongo-c-driver` on FreeBSD, `libmongoc-dev` and
`libbson-dev` on Debian and its relatives.  `config` asks `pkg-config` for
`mongoc2` and `bson2` first and falls back to `libmongoc-1.0` and
`libbson-1.0`, so either generation works.

```sh
./configure --add-module=/path/to/nginx-gridfs-module
```

or as a loadable module:

```sh
./configure --with-compat --add-dynamic-module=/path/to/nginx-gridfs-module
```

```nginx
load_module modules/ngx_http_gridfs_module.so;
```

## Testing

```sh
ci/build.sh 1.30.5 /tmp/nginx-gridfs
TEST_NGINX_BINARY=/tmp/nginx-gridfs/sbin/nginx prove -r t/
ci/mongodb.sh
ci/gridfs.sh /tmp/nginx-gridfs/sbin/nginx
ci/memory.sh /tmp/nginx-gridfs/sbin/nginx
ci/blocking.sh /tmp/nginx-gridfs/sbin/nginx
```

`ci/build.sh` builds nginx `--with-threads`; `CI_NO_THREADS=1` builds it
without, and `t/threads.t` and `t/nothreads.t` each skip themselves on the
other.

`t/` needs no database: it asks which configurations are accepted and
refused, and what a request gets for a key that cannot name a file.

`ci/gridfs.sh` is the one that looks at the product.  `ci/mongodb.sh` puts a
server and its files in `ci-work/`: one small enough for a single GridFS
chunk, one of four chunks, one of 16.8 MB, and a record that claims more
bytes than its chunks hold.  The files are then fetched through nginx
and compared byte for byte, with ranges on either side of a chunk
boundary, the content type, the ETag, a HEAD request, a slow client, one
that hangs up, and ten requests at once.

On Linux the server and `mongofiles` come from MongoDB's own archives,
pinned by digest in `.github/versions.env`, because MongoDB is not a
package on Ubuntu -- it was dropped over the licence change.  MongoDB
publishes no FreeBSD archive, so `ci/mongodb.sh` uses an installed server
there instead, `databases/mongodb70` with `databases/mongodb-tools` beside
it; the workflow still runs the end-to-end check on Linux only.  The same
goes for a Linux the Ubuntu build is not made for: with `MONGO_FROM_PATH`
set, `ci/mongodb.sh` takes `mongod` and the tools from `PATH`, which is how
it runs on Rocky Linux 9 with MongoDB's archives for RHEL 9.

`ci/memory.sh` serves a 16.8 MB file to a client that reads 2 MB a second
and compares the worker's peak resident size during that download with
its size before; it needs Linux, the numbers come out of `/proc`.  With
threads it reads through a pool of one thread, for the reason given under
`gridfs_thread_pool`.

`ci/blocking.sh` puts `ci/slowmongo.py` between nginx and that server, a
proxy that holds every reply to a query back, and measures how long an
unrelated request waits behind a download in a single worker, two slow
downloads at once, a full queue, a client that hangs up mid-file,
`socketTimeoutMS`, and a reload during a download.  `BLOCKING_EXPECT`
says whether the worker is expected to block, `does-not-block` with the
thread pool, `blocks` without; `BLOCKING_THREAD_POOL=off` measures `off`
in an nginx with threads.  It needs python3.

The sanitizer workflow runs `t/`, `ci/gridfs.sh` and `ci/blocking.sh`
under ASan and UBSan, and once more under ThreadSanitizer, with what is
left out of that and why in `ci/tsan.suppress`.  The valgrind workflow
runs the same drivers with `ci/valgrind-nginx.sh` in place of nginx.

## License

The module is Michael Dirolf's and is dual licensed under the Apache License
2.0 and the GNU GPL, version 2 or later; see [LICENSE](LICENSE).  The driver
layer was rewritten for libmongoc, and the scaffolding around it is new, but
both are derived work and stay under those terms.
