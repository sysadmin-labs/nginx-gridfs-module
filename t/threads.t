# vi:ft=perl
#
# gridfs_thread_pool, and what it changes about reading the configuration,
# in an nginx built with threads.  t/nothreads.t is the same for one built
# without.  None of this needs a MongoDB: a pool of clients connects only
# when a request asks it to, and the requests here ask a port where
# nothing listens.

use Test::Nginx::Socket;

my $V = `$Test::Nginx::Util::NginxBinary -V 2>&1`;

if ($V !~ /--with-threads/) {
    plan(skip_all => 'nginx is built without threads, see t/nothreads.t');

} elsif ($V !~ /--with-debug/) {
    # socketTimeoutMS is said in the debug log only
    plan(skip_all => 'nginx is built without --with-debug');

} else {
    plan('no_plan');
}

# Once: what is said at the start is said by the first of two runs only,
# the second runs on the same nginx.
repeat_each(1);

run_tests();

__DATA__

=== TEST 1: a URI that says nothing about socketTimeoutMS gets 30 s
# libmongoc's own default is five minutes, and with threads a read that
# waits that long holds a thread of the pool, and a reload with it.
--- config
    location /f/ {
        mongo mongodb://127.0.0.1:17017/;
        gridfs ngxtest;
    }
    location = /t {
        return 200 "ok\n";
    }
--- request
GET /t
--- response_body
ok
--- error_log
gridfs: socketTimeoutMS 30000 for "mongodb://127.0.0.1:17017/"
--- no_error_log
[emerg]
built without threads



=== TEST 2: a socketTimeoutMS of its own is kept
--- config
    location /f/ {
        mongo mongodb://127.0.0.1:17017/?socketTimeoutMS=5000;
        gridfs ngxtest;
    }
    location = /t {
        return 200 "ok\n";
    }
--- request
GET /t
--- response_body
ok
--- error_log
gridfs: socketTimeoutMS 5000 for "mongodb://127.0.0.1:17017/?socketTimeoutMS=5000"



=== TEST 3: a read is made in a thread of the default pool
# Nothing listens on that port, so the lookup fails after the server
# selection timeout and the answer is 503; what matters is where it was
# made.
--- config
    location /f/ {
        mongo mongodb://127.0.0.1:26099/?serverSelectionTimeoutMS=300;
        gridfs ngxtest;
    }
--- request
GET /f/6b2a74783ab5fe519de3fba9
--- error_code: 503
--- error_log
gridfs: lookup in a thread for "6b2a74783ab5fe519de3fba9"



=== TEST 4: and in the worker with gridfs_thread_pool off
--- config
    location /f/ {
        gridfs_thread_pool off;
        mongo mongodb://127.0.0.1:26099/?serverSelectionTimeoutMS=300;
        gridfs ngxtest;
    }
--- request
GET /f/6b2a74783ab5fe519de3fba9
--- error_code: 503
--- no_error_log
in a thread for



=== TEST 5: off is inherited from the server
--- config
    gridfs_thread_pool off;
    location /f/ {
        mongo mongodb://127.0.0.1:26099/?serverSelectionTimeoutMS=300;
        gridfs ngxtest;
    }
--- request
GET /f/6b2a74783ab5fe519de3fba9
--- error_code: 503
--- no_error_log
in a thread for



=== TEST 6: and a location can turn it back on
--- config
    gridfs_thread_pool off;
    location /f/ {
        gridfs_thread_pool default;
        mongo mongodb://127.0.0.1:26099/?serverSelectionTimeoutMS=300;
        gridfs ngxtest;
    }
--- request
GET /f/6b2a74783ab5fe519de3fba9
--- error_code: 503
--- error_log
gridfs: lookup in a thread for "6b2a74783ab5fe519de3fba9"



=== TEST 7: a pool nobody has defined
--- config
    location /f/ {
        gridfs_thread_pool nosuchpool;
        mongo mongodb://127.0.0.1:17017/;
        gridfs ngxtest;
    }
--- must_die
--- error_log
unknown thread pool "nosuchpool"



=== TEST 8: a pool that is defined
--- main_config
    thread_pool gridfstest threads=2 max_queue=8;
--- config
    location /f/ {
        gridfs_thread_pool gridfstest;
        mongo mongodb://127.0.0.1:17017/;
        gridfs ngxtest;
    }
    location = /t {
        return 200 "ok\n";
    }
--- request
GET /t
--- response_body
ok
--- no_error_log
[emerg]
unknown thread pool



=== TEST 9: twice in one location
--- config
    location /f/ {
        gridfs_thread_pool off;
        gridfs_thread_pool default;
        mongo mongodb://127.0.0.1:17017/;
        gridfs ngxtest;
    }
--- must_die
--- error_log
"gridfs_thread_pool" directive is duplicate
