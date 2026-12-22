#!/bin/sh
#
# An nginx under valgrind, for the drivers that start nginx themselves:
#
#     VALGRIND_NGINX=/tmp/nginx/sbin/nginx VALGRIND_LOG=/tmp/vglog \
#         ci/gridfs.sh ci/valgrind-nginx.sh
#
# Every process, the master and the worker it starts, writes its report to
# a file of its own in VALGRIND_LOG, vg.<pid>; a child stays under valgrind
# without --trace-children, which would follow an exec.  The workflow
# greps those files, not the exit code: an nginx that valgrind found
# something in still has to serve the rest of the run.  No leak check,
# nginx frees its pools at exit and leaves the rest to the kernel by
# design.

set -eu

: "${VALGRIND_NGINX:?the nginx to run under valgrind}"
: "${VALGRIND_LOG:?a directory for the reports}"

mkdir -p "$VALGRIND_LOG"

exec valgrind --quiet --error-exitcode=0 --leak-check=no --num-callers=30 \
	--log-file="$VALGRIND_LOG/vg.%p" "$VALGRIND_NGINX" "$@"
