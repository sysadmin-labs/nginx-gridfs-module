# vi:ft=perl
#
# An nginx built without threads: the module builds, reads in the worker
# as it always has, and says so once when it starts.  t/threads.t is the
# same for an nginx built with threads.

use Test::Nginx::Socket;

my $V = `$Test::Nginx::Util::NginxBinary -V 2>&1`;

if ($V =~ /--with-threads/) {
    plan(skip_all => 'nginx is built with threads, see t/threads.t');

} else {
    plan('no_plan');
}

# Once: what is said at the start is said by the first of two runs only,
# the second runs on the same nginx.
repeat_each(1);

run_tests();

__DATA__

=== TEST 1: said once at the start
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
gridfs: nginx is built without threads, so MongoDB is asked in the worker



=== TEST 2: and not without a gridfs location
--- config
    location = /t {
        return 200 "ok\n";
    }
--- request
GET /t
--- response_body
ok
--- no_error_log
built without threads



=== TEST 3: off is what there is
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
[emerg]
in a thread for



=== TEST 4: a pool cannot be named
--- config
    location /f/ {
        gridfs_thread_pool default;
        mongo mongodb://127.0.0.1:17017/;
        gridfs ngxtest;
    }
--- must_die
--- error_log
"gridfs_thread_pool default" needs an nginx built with --with-threads
