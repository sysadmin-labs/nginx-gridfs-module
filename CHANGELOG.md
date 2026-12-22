# Changelog

Newest first.  Dates are release dates.

## v0.9.2 (2026-12-22)

### Changed

- `socketTimeoutMS` is 30 seconds where the URI does not say.  libmongoc's
  own default is five minutes, and a read in a thread holds that thread,
  and a reload, as long as it waits; libmongoc retries a read that timed
  out once, so `socketTimeoutMS=500` answered 503 after 1013 ms.  A value
  in the URI is kept as it stands.
- `ci/build.sh` builds nginx `--with-threads`, and without when
  `CI_NO_THREADS` is set.  The Blocking workflow expects
  `does-not-block` with the thread pool and `blocks` with
  `gridfs_thread_pool off` and without threads.

### Fixed

- CI: a worker that exited with an error code passed every driver.  They
  looked for a worker that died by a signal, and ThreadSanitizer ends one
  with exit code 66, which nginx logs as a notice: with `blocked++` taken
  out of the post, ThreadSanitizer took two workers down and
  `ci/blocking.sh` was green.  `ci/gridfs.sh`, `ci/memory.sh`,
  `ci/blocking.sh` and `ci/reload.sh` fail on it now.
- A request held as much memory as the part of the file it asked for.
  Every chunk was read into a new buffer and handed on whether or not the
  client had taken the previous one, so a slow client made the worker hold
  the whole file: serving 16.8 MB to a client reading 2 MB/s, the worker
  grew by 16740 kB.  A request now has one buffer, and the next chunk is
  read into it once the client has taken all of it; the same download
  grows the worker by 584 to 732 kB.  `ci/memory.sh` measures that through
  the worker's peak resident size and fails above four chunk sizes, and
  `ci/gridfs.sh` sends a file to a slow client, through `limit_rate`, and
  to one that hangs up halfway, where the error log now says how much of
  the body was read.
- Every request sent two `listIndexes` to MongoDB before it looked for the
  file: `mongoc_client_get_gridfs()` makes sure of the GridFS indexes on
  each call, and on a collection that does not exist it creates it, so a
  GET to a location with a misspelt `root_collection` left two new
  collections with their indexes in the database.  The module reads
  `<root>.files` and `<root>.chunks` itself now, and a one-chunk file
  costs exactly two commands, a `find` on each; `ci/blocking.sh` counts
  them and `ci/gridfs.sh` checks with `mongodump` that the 404 for an
  empty root collection created nothing.
- A record whose `length` is larger than its chunks hold held the worker
  inside libmongoc: with `length` set to 1000000 for 840000 bytes, the
  worker was still waiting in `mongoc_gridfs_file_readv()` seven minutes
  later, serving nothing else, when it was killed.  Every chunk is now
  checked against the record as it is read, its number and its size, and
  the response stops at the first one that does not fit, with the chunk
  named in the error log.  `ci/gridfs.sh` asks for such a record and
  checks that what arrives is a true beginning of the file.
- CI: the "file of many chunks" in `ci/gridfs.sh` was a file of one.
  `large.bin` from `ci/mongodb.sh` was 120000 bytes and GridFS chunks are
  261120, so reading across a chunk boundary and a range that starts in a
  later chunk were never asked.  It is 840000 bytes now, three whole
  chunks and a short fourth, `ci/mongodb.sh` refuses to go on if the
  record says otherwise, and `ci/gridfs.sh` asks eight ranges that start
  or end on either side of a boundary and compares each with the same
  slice of the file on disk.  All of them passed against the module as
  it was.
- CI: the Test::Nginx cache is now keyed by the Perl build, not just by
  the runner OS.  When the hosted image moved to Ubuntu 26.04 the cached
  `~/perl5` tree was restored against a new interpreter and every test
  file died before its first assertion with `loadable library and perl
  binaries are mismatched`, taking Build & Test, A/UBSan and Valgrind
  down together.

### Added

- `gridfs_thread_pool <name>|off`, at http, server and location level:
  the lookup of a file and every read of its chunks are made in a thread
  of nginx's thread pool, `default` unless another is named, and the
  worker goes on serving everything else meanwhile.  This is the default
  in an nginx built with threads; `off` keeps the reads in the worker.
  Behind a MongoDB that holds every reply two seconds, `/alive` in another
  location of the same worker came back in 1 ms instead of 3955 ms, and
  two downloads at once took 4016 and 4018 ms instead of 4016 and
  8029 ms.  A lookup that finds the queue full is answered 503 at once; a
  read later in a file is tried again 50 ms later.  A client that hangs
  up while its chunk is being read leaves that read the last one, where
  the synchronous path read one more; a reload with
  `worker_shutdown_timeout 2s` during such a download had the old worker
  gone after 5.3 to 5.7 s, where with `off` it served the file to its end
  first, 9.2 s.  A connection of the URI's pool is taken per lookup or
  read, not per request, so a slow client holds none.  An nginx built
  without threads builds the module as before, accepts only `off` and
  logs once per configuration read that MongoDB is asked in the worker.
- CI: `ci/blocking.sh` also measures two slow downloads at once, a thread
  pool with a full queue, a client that hangs up while its chunk is being
  read, `socketTimeoutMS` against a reply held longer, and a reload during
  a download, each with a deadline; the Blocking workflow runs it with the
  thread pool, with `gridfs_thread_pool off`, and in an nginx built
  without threads.  `t/threads.t` and `t/nothreads.t` check the directive
  and the defaults on either kind of build, Build & Test builds one nginx
  without threads, and GridFS runs its drivers on both.
- CI: a ThreadSanitizer job in the sanitizer workflow, over `t/`,
  `ci/gridfs.sh` and `ci/blocking.sh`.  `ci/tsan.suppress` leaves out
  nginx's own thread pool, whose spinlock ThreadSanitizer cannot follow,
  and the two libraries built without ThreadSanitizer, each with the
  reason, and nothing of the module.  Taking `blocked++` out of the post,
  so that a request can be freed while its read is in a thread, gave
  five races in the module and two crashes.  The A/UBSan job and the Valgrind workflow run `ci/gridfs.sh`
  and `ci/blocking.sh` too now, the latter through
  `ci/valgrind-nginx.sh`, so the reads themselves are under the
  sanitizers and valgrind and not only the configuration.
- CI: `ci/blocking.sh` and the Blocking workflow measure what a slow
  MongoDB does to the rest of a worker.  `ci/slowmongo.py` sits between
  nginx and mongod and holds every reply to a `find` or `getMore` back
  for two seconds; with one worker, a `return 200` in another location
  then waited 3938 to 3968 ms on Rocky Linux 9, the whole four seconds of
  the download it queued behind, in every one of 13 runs, and 3500 to
  3519 ms after the client of that download had already hung up.  Two
  downloads at once took 4 and 8 seconds.  The workflow expects this,
  `BLOCKING_EXPECT=blocks`, and fails when the measurement says otherwise
  in either direction; the change that takes the reads off the event
  loop turns the expectation round in the same commit.
- CI: `ci/mongodb.sh` takes `mongod` and the tools from `PATH` when
  `MONGO_FROM_PATH` is set, for a Linux the pinned Ubuntu archives are
  not built for.  The continuous integration does not set it.

## v0.9.1 (2026-10-13)

### Fixed

- A `gridfs` without a `mongo` directive was refused while the
  configuration was read.  The module this replaces defaulted to a mongod
  on this machine -- `ngx_conf_merge_str_value(child->mongo, parent->mongo,
  "127.0.0.1:27017")` -- and its documentation says the port defaults to
  27017, so a configuration written against that would no longer start.
  It means that server again, built through the same path as a configured
  one, so a user, a password or a replica set named further out still
  reach the URI.

## v0.9 (2026-10-13)

### Changed

- **The driver layer is rewritten for libmongoc.**  What it replaces talked
  to the legacy mongo-c-driver, which this module carried as a git
  submodule: that driver has not existed for years, the submodule pointed at
  a `git://` URL GitHub stopped serving in 2021, and the directory it should
  have filled was empty.  Nothing here could be built any more.

  libmongoc does by itself what roughly half of this file used to do by
  hand -- connecting, reconnecting, authenticating, finding the primary of a
  replica set, keeping connections for reuse.  All of that is gone, behind a
  connection URI and a client pool, and the module is about half the size it
  was.

  The directives are unchanged, so a configuration written for the old
  module needs no edit.  The URI is built from them, with the user and the
  password percent-encoded -- a password with an `@` or a `/` in it used to
  end the userinfo or the host part early, and the failure looked like a
  connection problem rather than a quoting one.

- The body is sent as it is read rather than collected first.  Each chunk
  goes out as soon as it arrives, so a client starts receiving before the
  whole file has been fetched.

### Fixed

- A content type was only looked for in the file's `contentType` field,
  which the GridFS specification deprecated in 2019 together with md5 and
  aliases.  What a driver is told about a content type belongs in the
  file's metadata document since then, and a tool may well drop it
  altogether: `mongofiles --type` accepts one and writes it nowhere, which
  is what the empty `metadata` and the missing `contentType` of every
  record say in the output `ci/mongodb.sh` now prints.  Both places are
  read now, the deprecated field first, because a file written when this
  module was new has it there and nowhere else.

- The content type and the md5 went into a header the way they came out of
  the database.  Neither is written by this module: whoever can put a file
  into the collection decided what a `Content-Type` and an `ETag` line
  said, and a value with a CR and an LF in it ended the header and began
  one of its own -- or, with a blank line, a body of its own.  A content
  type carrying a control character is refused now and the default type is
  used in its place, with a line in the error log; an md5 that is not
  thirty-two hex digits gets no ETag.

- `ci/mongodb.sh` put its files in a database nobody was looking in.
  `mongofiles` with a URI that carries a database wrote them somewhere else
  -- `mongofiles list` through the same URI listed them happily, while
  `mongoexport` and the module, both looking in `ngxtest`, found an empty
  collection.  That, and not anything in the module, is why every lookup in
  `ci/gridfs.sh` answered 404.  The database is named with `--db` now, for
  both tools, and in neither URI.

- The `bson_error_t` that decides between 404 and 503 was never
  initialised.  libmongoc fills it in when a call fails and leaves it alone
  otherwise -- and `mongoc_gridfs_find_one_with_opts()` also leaves it alone
  when the query worked and matched nothing, which is exactly the case this
  code tells apart from a failure by looking at `error.message`.  So a file
  that is not there was answered with whatever was on the stack, usually
  503 instead of 404, and that same stack went into the error log.

- A key with a NUL byte in it -- `%00` in the request -- was passed to
  `BSON_APPEND_UTF8`, which takes no length and asks `strlen`.  The query
  then asked for a shorter name than the one that arrived, while the log
  lines spoke of the longer one.  The filter is built with the length now,
  like the object-id and integer branches, and a key holding a NUL is
  answered 404 before any of that.

### Added

- `mongo <uri>`: a single argument beginning with `mongodb://` or
  `mongodb+srv://` is taken as a connection URI as it stands.  Without it
  there is no way to reach anything the driver can be told, and one of those
  things matters a great deal here: `serverSelectionTimeoutMS` is thirty
  seconds by default, and libmongoc waits it out **in the worker**, which is
  not serving anything else meanwhile.

- Byte ranges are answered with a `206` and a `Content-Range`, for a single
  `Range: bytes=a-b`, `bytes=a-` or `bytes=-n`; a range that starts past the
  end is a `416` with the size.  The file is seeked to, so only the slice
  asked for is read out of the database.  nginx's own range filter would
  have been less code and would have read the whole file to throw most of it
  away.  More than one range in a header is ignored and the whole file is
  sent, which a server is allowed to do.

- An ETag, from the file's md5, and a Last-Modified from its upload date.
  Both only when the record has them: md5 was taken out of the GridFS
  specification in 2019, so a file written by a recent driver has none.

- A content type from the file's own record, falling back to the location's
  `default_type`.

- Everything a connection needs is decided while the configuration is read,
  not when a worker starts.  A fault found in the worker is written into a
  log nobody is watching: nginx has daemonized by then and whoever started
  it has already been told the start succeeded.  So a `gridfs` without a
  `mongo`, and a URI the driver will not take, are refused by `nginx -t`.

- `t/`, which needs no database: which configurations are accepted and
  refused, and what a request gets for a key that cannot name a file.  A key
  that is not an object id where `type=objectid` is set answers 404 without
  asking MongoDB anything, which is both the faster answer and the one that
  does not depend on a server being up.

- `ci/mongodb.sh` and `ci/gridfs.sh`, with a workflow of their own, for what
  `t/` cannot reach: a server with two files in it -- one small enough for a
  single GridFS chunk and one far bigger -- fetched through nginx and
  compared byte for byte, with the ranges, the content type, a HEAD request,
  a key that is not there, and ten requests at once.

  On Linux mongod and mongofiles come from MongoDB's own archives, pinned
  by digest, because Ubuntu dropped MongoDB over the licence change.
  MongoDB publishes no FreeBSD archive, so an installed server is used
  there -- `databases/mongodb70` with `databases/mongodb-tools` -- while
  the workflow runs this on Linux only.

- The reload gate asks the module without needing a database: it requests a
  well-formed object id from a port nothing listens on and insists on a 503.
  A reload that dropped the module answers 404, one that lost the pool
  answers 500, and only a module that is still there and still trying
  answers 503.

- `config` finds libmongoc through `pkg-config`, asking for `mongoc2` and
  `bson2` first and falling back to `libmongoc-1.0` and `libbson-1.0`.  The
  library changed name between its 1.x and 2.x releases and the headers
  moved with it; the FreeBSD port carries two patches for exactly that, one
  of them replacing the hardcoded include paths this file had.  Neither is
  needed any more.

- The loadable-module case, which the old `config` did not have at all: it
  only ever appended to `HTTP_MODULES` and `NGX_ADDON_SRCS`, so
  `--add-dynamic-module` did not work.  libmongoc goes on this module's own
  link line rather than into `CORE_LIBS`, where every other dynamic module
  of the same build would be linked against it as well.

- The scaffolding the other modules in this organization carry: a version
  and digest pin for every build input, the release matrix, the FreeBSD
  virtual machine, A/UBSan, valgrind, CodeQL, shellcheck and actionlint.

### Removed

- The `mongo-c-driver` submodule and the empty directory it left behind.

- `README.rst`, whose installation instructions were about that submodule.
