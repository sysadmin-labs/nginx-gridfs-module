/*
 * Copyright 2009-2010 Michael Dirolf
 *
 * Dual Licensed under the Apache License, Version 2.0 and the GNU
 * General Public License, version 2 or (at your option) any later
 * version.
 *
 * -- Apache License
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * -- GNU GPL
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/*
 * Changed on 13 October 2026 by Jochen Neumeister <joneum@FreeBSD.org>:
 * the driver layer of this module was rewritten for libmongoc.  The GPL,
 * one of the two licences above, asks for that sentence with its date; the
 * Apache License asks for the notice without one.
 *
 * What the rewrite replaces talked to the legacy mongo-c-driver, which this
 * module carried as a git submodule: that driver has not existed for years, the submodule
 * pointed at a git:// URL GitHub stopped serving in 2021, and the
 * directory it should have filled was empty.  Nothing here could be built
 * any more.
 *
 * libmongoc does by itself what roughly half of this file used to do by
 * hand -- connecting, reconnecting, authenticating, finding the primary of
 * a replica set, keeping connections for reuse -- all of it behind a
 * connection URI and a client pool.  The directives are unchanged, so a
 * configuration written for the old module needs no edit; the URI is built
 * from them.
 */

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

#include <mongoc/mongoc.h>


#define NGX_HTTP_GRIDFS_FIELD_ID          0
#define NGX_HTTP_GRIDFS_FIELD_FILENAME    1

#define NGX_HTTP_GRIDFS_TYPE_OID          0
#define NGX_HTTP_GRIDFS_TYPE_STRING       1
#define NGX_HTTP_GRIDFS_TYPE_INT          2

/* The chunk size of a file whose record does not say.  GridFS uses 255 KiB
 * by default.
 */
#define NGX_HTTP_GRIDFS_CHUNK_SIZE        261120

/* A chunk is one BSON document, and a document is at most 16 MiB, so a
 * record that claims more than that cannot be read as it says.
 */
#define NGX_HTTP_GRIDFS_CHUNK_MAX         (16 * 1024 * 1024)

/* Files written with small chunks are read several chunks at a time, so a
 * read is at least this big unless the range is smaller.
 */
#define NGX_HTTP_GRIDFS_READ_MIN          262144

/* socketTimeoutMS when the URI does not say.  libmongoc's own default is
 * five minutes, and a read that waits that long holds a thread of the pool
 * that long, and a reload with it.  A URI that says socketTimeoutMS=0 gets
 * libmongoc's five minutes as well, not a read without end: libmongoc
 * takes a zero for "not set".  What a URI says is kept as it stands.
 */
#define NGX_HTTP_GRIDFS_SOCKET_TIMEOUT    30000

/* How often a read that is waited for in a thread says so in the log, and
 * what keeps a worker that is shutting down from leaving before the read
 * is back: a worker exits as soon as no timer is left.
 */
#define NGX_HTTP_GRIDFS_TASK_TIMER        60000

/* How long a read waits before it is posted again when the queue of the
 * thread pool was full, or no client of the pool was free.
 */
#define NGX_HTTP_GRIDFS_RETRY             50


typedef struct {
    ngx_str_t   host;
    in_port_t   port;
} ngx_http_gridfs_server_t;


typedef struct {
    ngx_str_t              db;
    ngx_str_t              root_collection;
    ngx_str_t              user;
    ngx_str_t              pass;
    ngx_str_t              replset;
    ngx_str_t              name;        /* the "mongo" directive, for messages */
    ngx_array_t           *servers;     /* ngx_http_gridfs_server_t */
    ngx_uint_t             field;
    ngx_uint_t             type;

    ngx_str_t              uri;         /* built from everything above */
    char                  *files;       /* "<root_collection>.files" */
    char                  *chunks;      /* "<root_collection>.chunks" */
    mongoc_client_pool_t  *pool;        /* per worker, see init_worker */

    ngx_flag_t             threads;     /* gridfs_thread_pool, not off */
#if (NGX_THREADS)
    ngx_thread_pool_t     *thread_pool;
#endif
} ngx_http_gridfs_loc_conf_t;


/* What one request needs between asking for a file and the last byte of it.
 *
 * ngx_http_gridfs_lookup() and ngx_http_gridfs_read() work on this and on
 * nothing else of nginx's: they take a client from the pool, ask MongoDB,
 * write what they found or what went wrong in here, and give the client
 * back.  Everything that touches the request, its pool or the log is done
 * by the caller, before and after.
 */
typedef struct ngx_http_gridfs_ctx_s  ngx_http_gridfs_ctx_t;

typedef void (*ngx_http_gridfs_work_pt)(ngx_http_gridfs_ctx_t *ctx);

struct ngx_http_gridfs_ctx_s {
    ngx_http_gridfs_loc_conf_t  *conf;
    ngx_http_gridfs_work_pt      work;       /* lookup or read, for a thread */

    bson_t                       filter;     /* which file, by the key */
    bson_t                      *file;       /* its record in <root>.files */
    bson_value_t                 file_id;    /* the _id of that record */

    int64_t                      length;     /* of the file */
    int64_t                      chunk_size; /* of the file */

    int64_t                      offset;     /* the next byte to read */
    size_t                       want;       /* how many to read */
    size_t                       got;        /* how many were read */
    u_char                      *dst;        /* where to put them */

    ngx_int_t                    rc;         /* NGX_OK, NGX_DECLINED: no such
                                                file, NGX_BUSY: no client
                                                left, NGX_ERROR: see err */
    char                         err[256];

    /* The rest belongs to the event loop alone. */
    ngx_http_request_t          *request;
    ngx_str_t                    key;        /* for the log */
    const char                  *field;      /* for the log */
    int64_t                      start;      /* the range, both inclusive */
    int64_t                      end;
    ngx_buf_t                   *buf;        /* the one buffer of the body */

#if (NGX_THREADS)
    ngx_thread_task_t           *task;       /* one per request, reused */
#endif
    ngx_event_t                  retry;      /* a post the pool refused */

    unsigned                     filter_set:1;
    unsigned                     id_set:1;
    unsigned                     filled:1;   /* buf holds a read not sent */

    /* A task of this request is in a thread.  The event loop sets it before
     * the post and clears it in the completion handler, and leaves every
     * field above alone while it is set; the thread touches nothing but
     * those fields and the buffer.  A debug build checks it on both sides.
     */
    unsigned                     busy:1;

#if (NGX_DEBUG)
    /* Set by a thread that found busy clear.  A field of its own, not a
     * bit: a thread writing a bit would write the word busy and the other
     * bits are in, which the event loop reads and writes meanwhile.
     */
    ngx_uint_t                   misused;
#endif
};


typedef struct {
    ngx_array_t   loc_confs;            /* ngx_http_gridfs_loc_conf_t * */
} ngx_http_gridfs_main_conf_t;


static char *ngx_http_gridfs_mongo(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_http_gridfs(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
static char *ngx_http_gridfs_thread_pool(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static ngx_int_t ngx_http_gridfs_init(ngx_conf_t *cf);
static void *ngx_http_gridfs_create_main_conf(ngx_conf_t *cf);
static void *ngx_http_gridfs_create_loc_conf(ngx_conf_t *cf);
static char *ngx_http_gridfs_merge_loc_conf(ngx_conf_t *cf, void *parent,
    void *child);
static ngx_int_t ngx_http_gridfs_build_uri(ngx_pool_t *pool,
    ngx_http_gridfs_loc_conf_t *glcf);
static ngx_int_t ngx_http_gridfs_init_worker(ngx_cycle_t *cycle);
static void ngx_http_gridfs_exit_worker(ngx_cycle_t *cycle);
static ngx_int_t ngx_http_gridfs_header_value_ok(const char *value,
    size_t len);
static ngx_int_t ngx_http_gridfs_md5_ok(const char *md5);
static ngx_int_t ngx_http_gridfs_handler(ngx_http_request_t *r);
static void ngx_http_gridfs_lookup(ngx_http_gridfs_ctx_t *ctx);
static void ngx_http_gridfs_read(ngx_http_gridfs_ctx_t *ctx);
static void ngx_http_gridfs_pump(ngx_http_request_t *r,
    ngx_http_gridfs_ctx_t *ctx);
static void ngx_http_gridfs_found(ngx_http_request_t *r,
    ngx_http_gridfs_ctx_t *ctx);


static ngx_command_t  ngx_http_gridfs_commands[] = {

    { ngx_string("mongo"),
      NGX_HTTP_LOC_CONF|NGX_CONF_1MORE,
      ngx_http_gridfs_mongo,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },

    { ngx_string("gridfs"),
      NGX_HTTP_LOC_CONF|NGX_CONF_1MORE,
      ngx_http_gridfs,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },

    { ngx_string("gridfs_thread_pool"),
      NGX_HTTP_MAIN_CONF|NGX_HTTP_SRV_CONF|NGX_HTTP_LOC_CONF|NGX_CONF_TAKE1,
      ngx_http_gridfs_thread_pool,
      NGX_HTTP_LOC_CONF_OFFSET,
      0,
      NULL },

      ngx_null_command
};


static ngx_http_module_t  ngx_http_gridfs_module_ctx = {
    NULL,                                  /* preconfiguration */
    ngx_http_gridfs_init,                  /* postconfiguration */
    ngx_http_gridfs_create_main_conf,      /* create main configuration */
    NULL,                                  /* init main configuration */
    NULL,                                  /* create server configuration */
    NULL,                                  /* merge server configuration */
    ngx_http_gridfs_create_loc_conf,       /* create location configuration */
    ngx_http_gridfs_merge_loc_conf         /* merge location configuration */
};


ngx_module_t  ngx_http_gridfs_module = {
    NGX_MODULE_V1,
    &ngx_http_gridfs_module_ctx,           /* module context */
    ngx_http_gridfs_commands,              /* module directives */
    NGX_HTTP_MODULE,                       /* module type */
    NULL,                                  /* init master */
    NULL,                                  /* init module */
    ngx_http_gridfs_init_worker,           /* init process */
    NULL,                                  /* init thread */
    NULL,                                  /* exit thread */
    ngx_http_gridfs_exit_worker,           /* exit process */
    NULL,                                  /* exit master */
    NGX_MODULE_V1_PADDING
};


static void *
ngx_http_gridfs_create_main_conf(ngx_conf_t *cf)
{
    ngx_http_gridfs_main_conf_t  *gmcf;

    gmcf = ngx_pcalloc(cf->pool, sizeof(ngx_http_gridfs_main_conf_t));
    if (gmcf == NULL) {
        return NULL;
    }

    /* Every location that ends up with a pool is listed here, because the
     * pools are made in the worker and the worker is handed the cycle and
     * nothing else.
     */
    if (ngx_array_init(&gmcf->loc_confs, cf->pool, 4,
                       sizeof(ngx_http_gridfs_loc_conf_t *))
        != NGX_OK)
    {
        return NULL;
    }

    return gmcf;
}


static void *
ngx_http_gridfs_create_loc_conf(ngx_conf_t *cf)
{
    ngx_http_gridfs_loc_conf_t  *glcf;

    glcf = ngx_pcalloc(cf->pool, sizeof(ngx_http_gridfs_loc_conf_t));
    if (glcf == NULL) {
        return NULL;
    }

    glcf->field = NGX_CONF_UNSET_UINT;
    glcf->type = NGX_CONF_UNSET_UINT;
    glcf->threads = NGX_CONF_UNSET;

    return glcf;
}


static char *
ngx_http_gridfs_merge_loc_conf(ngx_conf_t *cf, void *parent, void *child)
{
    ngx_http_gridfs_loc_conf_t  *prev = parent;
    ngx_http_gridfs_loc_conf_t  *conf = child;

    /* gridfs_thread_pool is inherited through every level, also through a
     * location that serves nothing of GridFS itself, so it is merged before
     * the return below.
     */
    if (conf->threads == NGX_CONF_UNSET) {
        conf->threads = prev->threads;
#if (NGX_THREADS)
        conf->thread_pool = prev->thread_pool;
#endif
    }

    /* A location either has a gridfs directive of its own or has nothing to
     * do with this module: the directive is what installs the content
     * handler, so there is no inheriting half a configuration.
     */
    if (conf->db.len == 0) {
        return NGX_CONF_OK;
    }

    /* With threads, the default pool unless something else was said;
     * without them there is nothing else to be said, see
     * ngx_http_gridfs_thread_pool().
     */
#if (NGX_THREADS)
    if (conf->threads == NGX_CONF_UNSET) {
        conf->threads = 1;
        conf->thread_pool = ngx_thread_pool_add(cf, NULL);
        if (conf->thread_pool == NULL) {
            return NGX_CONF_ERROR;
        }
    }
#else
    conf->threads = 0;
#endif

    ngx_conf_merge_str_value(conf->root_collection, prev->root_collection,
                             "fs");

    /* The two collection names, once, as the C strings libmongoc wants. */
    conf->files = ngx_pnalloc(cf->pool, conf->root_collection.len
                                        + sizeof(".files"));
    conf->chunks = ngx_pnalloc(cf->pool, conf->root_collection.len
                                         + sizeof(".chunks"));
    if (conf->files == NULL || conf->chunks == NULL) {
        return NGX_CONF_ERROR;
    }

    *ngx_sprintf((u_char *) conf->files, "%V.files", &conf->root_collection)
        = '\0';
    *ngx_sprintf((u_char *) conf->chunks, "%V.chunks", &conf->root_collection)
        = '\0';
    ngx_conf_merge_uint_value(conf->field, prev->field,
                              NGX_HTTP_GRIDFS_FIELD_ID);
    ngx_conf_merge_uint_value(conf->type, prev->type,
                              NGX_HTTP_GRIDFS_TYPE_OID);

    if (conf->servers == NULL && conf->uri.len == 0) {
        conf->servers = prev->servers;
        conf->replset = prev->replset;
        conf->name = prev->name;
        conf->uri = prev->uri;
    }

    if (conf->user.len == 0) {
        conf->user = prev->user;
        conf->pass = prev->pass;
    }

    if (conf->field == NGX_HTTP_GRIDFS_FIELD_FILENAME
        && conf->type != NGX_HTTP_GRIDFS_TYPE_STRING)
    {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "\"gridfs\": field=filename needs type=string");
        return NGX_CONF_ERROR;
    }

    /* Everything a connection needs is decided here, while the
     * configuration is being read, and not in the worker.  By the time a
     * worker starts, nginx has daemonized and whoever started it has
     * already been told the start succeeded: a fault found down there is
     * written into a log nobody is watching, and nginx exits without
     * anybody being any the wiser.
     */
    if (conf->uri.len == 0) {

        if (conf->servers == NULL || conf->servers->nelts == 0) {
            ngx_http_gridfs_server_t  *server;

            /* No "mongo" anywhere in the chain.  This module defaulted to a
             * mongod on this machine before its driver layer was rewritten,
             * and its documentation says the port defaults to 27017, so a
             * configuration that leaves the directive out keeps working
             * instead of being refused.  It goes through the same place as
             * a configured server, so a user, a password or a replica set
             * named further out still reach the URI.
             */
            conf->servers = ngx_array_create(cf->pool, 1,
                                        sizeof(ngx_http_gridfs_server_t));
            if (conf->servers == NULL) {
                return NGX_CONF_ERROR;
            }

            server = ngx_array_push(conf->servers);
            if (server == NULL) {
                return NGX_CONF_ERROR;
            }

            ngx_str_set(&server->host, "127.0.0.1");
            server->port = 27017;
        }

        if (ngx_http_gridfs_build_uri(cf->pool, conf) != NGX_OK) {
            return NGX_CONF_ERROR;
        }
    }

    {
        mongoc_uri_t  *uri;
        bson_error_t   error;

        uri = mongoc_uri_new_with_error((char *) conf->uri.data, &error);

        if (uri == NULL) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "gridfs: cannot make sense of \"%V\": %s",
                               &conf->uri, error.message);
            return NGX_CONF_ERROR;
        }

        mongoc_uri_destroy(uri);
    }

    if (conf->field == NGX_HTTP_GRIDFS_FIELD_ID
        && conf->type == NGX_HTTP_GRIDFS_TYPE_STRING)
    {
        /* A string _id is a thing MongoDB allows, so this is not an error.
         * It is worth a word in the log, because the usual mistake is to
         * leave type= at its default of objectid and then wonder why
         * nothing is found.
         */
        ngx_conf_log_error(NGX_LOG_INFO, cf, 0,
                           "\"gridfs\": field=_id with type=string, looking "
                           "up string identifiers");
    }

    return NGX_CONF_OK;
}


/* "mongo [<replica set>] <host>[:<port>] ..."
 *
 * One host is a single server.  More than one means a replica set, and then
 * the first word is its name -- which is how the directive has always been
 * read, and libmongoc wants that name too, as ?replicaSet= in the URI.
 */
static char *
ngx_http_gridfs_mongo(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_gridfs_loc_conf_t  *glcf = conf;
    ngx_http_gridfs_server_t    *server;
    ngx_str_t                   *value;
    ngx_url_t                    u;
    ngx_uint_t                   i, start;

    value = cf->args->elts;

    if (glcf->servers != NULL || glcf->uri.len != 0) {
        return "is duplicate";
    }

    glcf->name = value[1];

    /* A connection URI is taken as it stands.  Everything the driver can be
     * told lives in there -- the server selection timeout, TLS, the
     * authentication source, read preferences -- and none of it has a
     * directive here.  Without this the only way to reach any of it would
     * be a new directive per option.
     */
    if (cf->args->nelts == 2
        && (ngx_strncasecmp(value[1].data, (u_char *) "mongodb://",
                            sizeof("mongodb://") - 1) == 0
            || ngx_strncasecmp(value[1].data, (u_char *) "mongodb+srv://",
                               sizeof("mongodb+srv://") - 1) == 0))
    {
        glcf->uri = value[1];
        return NGX_CONF_OK;
    }

    glcf->servers = ngx_array_create(cf->pool, cf->args->nelts,
                                     sizeof(ngx_http_gridfs_server_t));
    if (glcf->servers == NULL) {
        return NGX_CONF_ERROR;
    }

    if (cf->args->nelts >= 3) {
        glcf->replset = value[1];
        start = 2;

    } else {
        start = 1;
    }

    for (i = start; i < cf->args->nelts; i++) {

        ngx_memzero(&u, sizeof(ngx_url_t));

        u.url = value[i];
        u.default_port = 27017;
        u.no_resolve = 1;

        if (ngx_parse_url(cf->pool, &u) != NGX_OK) {
            ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                               "\"mongo\": %s in \"%V\"",
                               u.err ? u.err : "invalid address", &value[i]);
            return NGX_CONF_ERROR;
        }

        server = ngx_array_push(glcf->servers);
        if (server == NULL) {
            return NGX_CONF_ERROR;
        }

        server->host = u.host;
        server->port = (in_port_t) u.port;
    }

    if (glcf->servers->nelts == 0) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "\"mongo\": no server given");
        return NGX_CONF_ERROR;
    }

    return NGX_CONF_OK;
}


/* "gridfs_thread_pool <name>|off"
 *
 * A name is looked up here and not when the configuration is merged, so
 * that nginx's "unknown thread pool" names this line and not the end of
 * the http block.
 */
static char *
ngx_http_gridfs_thread_pool(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_gridfs_loc_conf_t  *glcf = conf;
    ngx_str_t                   *value;

    value = cf->args->elts;

    if (glcf->threads != NGX_CONF_UNSET) {
        return "is duplicate";
    }

    if (value[1].len == sizeof("off") - 1
        && ngx_strncmp(value[1].data, "off", sizeof("off") - 1) == 0)
    {
        glcf->threads = 0;
        return NGX_CONF_OK;
    }

#if (NGX_THREADS)

    glcf->threads = 1;
    glcf->thread_pool = ngx_thread_pool_add(cf, &value[1]);

    if (glcf->thread_pool == NULL) {
        return NGX_CONF_ERROR;
    }

    return NGX_CONF_OK;

#else

    ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                       "\"gridfs_thread_pool %V\" needs an nginx built "
                       "with --with-threads; \"off\" is the only value "
                       "this one takes", &value[1]);

    return NGX_CONF_ERROR;

#endif
}


/* Said once, when the configuration is read: without threads in nginx
 * every read is made in the worker, as it always was, and that is worth a
 * line where the start is logged rather than being found out under load.
 */
static ngx_int_t
ngx_http_gridfs_init(ngx_conf_t *cf)
{
#if !(NGX_THREADS)
    ngx_http_gridfs_main_conf_t  *gmcf;

    gmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_gridfs_module);

    if (gmcf->loc_confs.nelts != 0) {
        ngx_log_error(NGX_LOG_NOTICE, cf->log, 0,
                      "gridfs: nginx is built without threads, so MongoDB "
                      "is asked in the worker and a slow answer holds up "
                      "everything else that worker serves");
    }
#endif

    return NGX_OK;
}


/* "gridfs <db> [root_collection=] [field=] [type=] [user=] [pass=]" */
static char *
ngx_http_gridfs(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_http_gridfs_loc_conf_t   *glcf = conf;
    ngx_http_gridfs_loc_conf_t  **slot;
    ngx_http_gridfs_main_conf_t  *gmcf;
    ngx_http_core_loc_conf_t     *clcf;
    ngx_str_t                    *value, arg;
    ngx_uint_t                    i;

    value = cf->args->elts;

    if (glcf->db.len != 0) {
        return "is duplicate";
    }

    glcf->db = value[1];

    for (i = 2; i < cf->args->nelts; i++) {

        if (ngx_strncmp(value[i].data, "root_collection=", 16) == 0) {
            glcf->root_collection.data = value[i].data + 16;
            glcf->root_collection.len = value[i].len - 16;
            continue;
        }

        if (ngx_strncmp(value[i].data, "field=", 6) == 0) {
            arg.data = value[i].data + 6;
            arg.len = value[i].len - 6;

            if (arg.len == sizeof("_id") - 1
                && ngx_strncmp(arg.data, "_id", arg.len) == 0)
            {
                glcf->field = NGX_HTTP_GRIDFS_FIELD_ID;

            } else if (arg.len == sizeof("filename") - 1
                       && ngx_strncmp(arg.data, "filename", arg.len) == 0)
            {
                glcf->field = NGX_HTTP_GRIDFS_FIELD_FILENAME;

            } else {
                ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                                   "\"gridfs\": unsupported field \"%V\", "
                                   "\"_id\" or \"filename\" expected", &arg);
                return NGX_CONF_ERROR;
            }

            continue;
        }

        if (ngx_strncmp(value[i].data, "type=", 5) == 0) {
            arg.data = value[i].data + 5;
            arg.len = value[i].len - 5;

            if (arg.len == sizeof("objectid") - 1
                && ngx_strncasecmp(arg.data, (u_char *) "objectid", arg.len)
                   == 0)
            {
                glcf->type = NGX_HTTP_GRIDFS_TYPE_OID;

            } else if (arg.len == sizeof("string") - 1
                       && ngx_strncasecmp(arg.data, (u_char *) "string",
                                          arg.len) == 0)
            {
                glcf->type = NGX_HTTP_GRIDFS_TYPE_STRING;

            } else if (arg.len == sizeof("int") - 1
                       && ngx_strncasecmp(arg.data, (u_char *) "int", arg.len)
                          == 0)
            {
                glcf->type = NGX_HTTP_GRIDFS_TYPE_INT;

            } else {
                ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                                   "\"gridfs\": unsupported type \"%V\", "
                                   "\"objectid\", \"string\" or \"int\" "
                                   "expected", &arg);
                return NGX_CONF_ERROR;
            }

            continue;
        }

        if (ngx_strncmp(value[i].data, "user=", 5) == 0) {
            glcf->user.data = value[i].data + 5;
            glcf->user.len = value[i].len - 5;
            continue;
        }

        if (ngx_strncmp(value[i].data, "pass=", 5) == 0) {
            glcf->pass.data = value[i].data + 5;
            glcf->pass.len = value[i].len - 5;
            continue;
        }

        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "\"gridfs\": invalid parameter \"%V\"", &value[i]);
        return NGX_CONF_ERROR;
    }

    gmcf = ngx_http_conf_get_module_main_conf(cf, ngx_http_gridfs_module);

    slot = ngx_array_push(&gmcf->loc_confs);
    if (slot == NULL) {
        return NGX_CONF_ERROR;
    }
    *slot = glcf;

    clcf = ngx_http_conf_get_module_loc_conf(cf, ngx_http_core_module);
    clcf->handler = ngx_http_gridfs_handler;

    return NGX_CONF_OK;
}


/* mongodb://[user:pass@]host[:port][,host[:port]...]/db[?replicaSet=name]
 *
 * Built once, in the worker, because libmongoc wants a URI and this module's
 * directives are older than that convention.  user and pass are percent
 * encoded: a password with an @ or a / in it would otherwise end the
 * userinfo or the host part early, and the failure would look like a
 * connection problem rather than a quoting one.
 */
static ngx_int_t
ngx_http_gridfs_build_uri(ngx_pool_t *pool,
    ngx_http_gridfs_loc_conf_t *glcf)
{
    ngx_http_gridfs_server_t  *server;
    size_t                     len;
    u_char                    *p;
    ngx_uint_t                 i;
    uintptr_t                  euser, epass, ereplset;

    static ngx_str_t  scheme = ngx_string("mongodb://");

    server = glcf->servers->elts;

    euser = ngx_escape_uri(NULL, glcf->user.data, glcf->user.len,
                           NGX_ESCAPE_URI_COMPONENT);
    epass = ngx_escape_uri(NULL, glcf->pass.data, glcf->pass.len,
                           NGX_ESCAPE_URI_COMPONENT);
    ereplset = ngx_escape_uri(NULL, glcf->replset.data, glcf->replset.len,
                              NGX_ESCAPE_URI_COMPONENT);

    len = scheme.len + 1 /* '/' */ + glcf->db.len + 1 /* '\0' */;

    if (glcf->user.len) {
        len += glcf->user.len + 2 * euser + 1 /* ':' */
               + glcf->pass.len + 2 * epass + 1 /* '@' */;
    }

    for (i = 0; i < glcf->servers->nelts; i++) {
        /* host:port, and a comma between them */
        len += server[i].host.len + 1 + sizeof("65535") - 1 + 1;
    }

    if (glcf->replset.len) {
        len += sizeof("?replicaSet=") - 1 + glcf->replset.len + 2 * ereplset;
    }

    glcf->uri.data = ngx_pnalloc(pool, len);
    if (glcf->uri.data == NULL) {
        return NGX_ERROR;
    }

    p = ngx_copy(glcf->uri.data, scheme.data, scheme.len);

    if (glcf->user.len) {
        p = (u_char *) ngx_escape_uri(p, glcf->user.data, glcf->user.len,
                                      NGX_ESCAPE_URI_COMPONENT);
        *p++ = ':';
        p = (u_char *) ngx_escape_uri(p, glcf->pass.data, glcf->pass.len,
                                      NGX_ESCAPE_URI_COMPONENT);
        *p++ = '@';
    }

    for (i = 0; i < glcf->servers->nelts; i++) {
        if (i) {
            *p++ = ',';
        }
        p = ngx_sprintf(p, "%V:%d", &server[i].host, server[i].port);
    }

    *p++ = '/';
    p = ngx_copy(p, glcf->db.data, glcf->db.len);

    if (glcf->replset.len) {
        p = ngx_copy(p, "?replicaSet=", sizeof("?replicaSet=") - 1);
        p = (u_char *) ngx_escape_uri(p, glcf->replset.data,
                                      glcf->replset.len,
                                      NGX_ESCAPE_URI_COMPONENT);
    }

    *p = '\0';
    glcf->uri.len = p - glcf->uri.data;

    return NGX_OK;
}


static ngx_int_t
ngx_http_gridfs_init_worker(ngx_cycle_t *cycle)
{
    ngx_http_gridfs_main_conf_t   *gmcf;
    ngx_http_gridfs_loc_conf_t   **glcfp;
    mongoc_uri_t                  *uri;
    bson_error_t                   error;
    ngx_uint_t                     i;

    gmcf = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_gridfs_module);

    if (gmcf == NULL || gmcf->loc_confs.nelts == 0) {
        return NGX_OK;
    }

    /* Once per process, and before anything else in libmongoc is touched;
     * mongoc_client_pool_new_with_error() refuses to work otherwise and
     * says so.
     */
    mongoc_init();

    glcfp = gmcf->loc_confs.elts;

    for (i = 0; i < gmcf->loc_confs.nelts; i++) {

        /* The URI was built and checked while the configuration was read,
         * see ngx_http_gridfs_merge_loc_conf().
         */
        uri = mongoc_uri_new_with_error((char *) glcfp[i]->uri.data, &error);
        if (uri == NULL) {
            ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                          "gridfs: cannot make sense of \"%V\": %s",
                          &glcfp[i]->uri, error.message);
            return NGX_ERROR;
        }

        if (!mongoc_uri_has_option(uri, MONGOC_URI_SOCKETTIMEOUTMS)
            && !mongoc_uri_set_option_as_int32(uri, MONGOC_URI_SOCKETTIMEOUTMS,
                                               NGX_HTTP_GRIDFS_SOCKET_TIMEOUT))
        {
            ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                          "gridfs: cannot set socketTimeoutMS for \"%V\"",
                          &glcfp[i]->uri);
            mongoc_uri_destroy(uri);
            return NGX_ERROR;
        }

        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, cycle->log, 0,
                       "gridfs: socketTimeoutMS %d for \"%V\"",
                       mongoc_uri_get_option_as_int32(uri,
                                                  MONGOC_URI_SOCKETTIMEOUTMS,
                                                  0),
                       &glcfp[i]->uri);

        glcfp[i]->pool = mongoc_client_pool_new_with_error(uri, &error);

        /* The pool keeps a copy of its own, so this one goes back. */
        mongoc_uri_destroy(uri);

        if (glcfp[i]->pool == NULL) {
            ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                          "gridfs: cannot open a connection pool for \"%V\": "
                          "%s", &glcfp[i]->uri, error.message);
            return NGX_ERROR;
        }

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, cycle->log, 0,
                       "gridfs: pool for \"%V\"", &glcfp[i]->uri);
    }

    return NGX_OK;
}


static void
ngx_http_gridfs_exit_worker(ngx_cycle_t *cycle)
{
    ngx_http_gridfs_main_conf_t   *gmcf;
    ngx_http_gridfs_loc_conf_t   **glcfp;
    ngx_uint_t                     i;
    ngx_uint_t                     any = 0;

    gmcf = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_gridfs_module);

    if (gmcf == NULL) {
        return;
    }

    glcfp = gmcf->loc_confs.elts;

    for (i = 0; i < gmcf->loc_confs.nelts; i++) {
        if (glcfp[i]->pool != NULL) {
            mongoc_client_pool_destroy(glcfp[i]->pool);
            glcfp[i]->pool = NULL;
            any = 1;
        }
    }

    /* Only when something was initialised: mongoc_cleanup() after a
     * mongoc_init() that never happened is not something to rely on.
     */
    if (any) {
        mongoc_cleanup();
    }
}


/* One byte range, which is what a file server is asked for in practice --
 * a media player seeking, or a download being resumed.
 *
 * Returns NGX_OK with start and end filled in, NGX_DECLINED for "send the
 * whole thing" (no Range header, or one this does not handle, which a
 * server is allowed to ignore), or 416 for a range that cannot be answered.
 *
 * Several ranges in one header are deliberately not handled: answering
 * those means a multipart/byteranges body, and a GridFS file is read from
 * the far end of a network to build it.  nginx's own range filter is not
 * used either, because it would have the whole file read out of the
 * database first and then throw most of it away.
 */
static ngx_int_t
ngx_http_gridfs_range(ngx_http_request_t *r, int64_t length, int64_t *start,
    int64_t *end)
{
    u_char     *p, *last, *dash;
    ngx_str_t   value;
    off_t       first, suffix;

    if (r->headers_in.range == NULL || length == 0) {
        return NGX_DECLINED;
    }

    value = r->headers_in.range->value;

    if (value.len < sizeof("bytes=-") - 1
        || ngx_strncasecmp(value.data, (u_char *) "bytes=",
                           sizeof("bytes=") - 1) != 0)
    {
        return NGX_DECLINED;
    }

    p = value.data + sizeof("bytes=") - 1;
    last = value.data + value.len;

    if (memchr(p, ',', last - p) != NULL) {
        /* more than one range */
        return NGX_DECLINED;
    }

    dash = memchr(p, '-', last - p);
    if (dash == NULL) {
        return NGX_DECLINED;
    }

    if (dash == p) {
        /* "bytes=-500": the last 500 bytes */
        if (dash + 1 == last) {
            return NGX_DECLINED;
        }

        suffix = ngx_atoof(dash + 1, last - dash - 1);
        if (suffix == NGX_ERROR || suffix == 0) {
            return NGX_HTTP_RANGE_NOT_SATISFIABLE;
        }

        if (suffix > length) {
            suffix = length;
        }

        *start = length - suffix;
        *end = length - 1;

        return NGX_OK;
    }

    first = ngx_atoof(p, dash - p);
    if (first == NGX_ERROR) {
        return NGX_DECLINED;
    }

    if (first >= length) {
        return NGX_HTTP_RANGE_NOT_SATISFIABLE;
    }

    *start = first;

    if (dash + 1 == last) {
        /* "bytes=500-": from there to the end */
        *end = length - 1;
        return NGX_OK;
    }

    first = ngx_atoof(dash + 1, last - dash - 1);
    if (first == NGX_ERROR) {
        return NGX_DECLINED;
    }

    if (first < *start) {
        return NGX_HTTP_RANGE_NOT_SATISFIABLE;
    }

    *end = (first >= length) ? length - 1 : first;

    return NGX_OK;
}


/* A content type goes into a header as it stands, and an ETag is made from
 * the file's md5 -- both out of a record this module does not write.
 * Whoever can put a file in the database could otherwise end a header early
 * and begin one of their own, or a body, so a value carrying a CR, an LF or
 * any other control character is refused here instead of being handed to
 * the header filter.
 */
static ngx_int_t
ngx_http_gridfs_header_value_ok(const char *value, size_t len)
{
    size_t  i;

    for (i = 0; i < len; i++) {
        if ((u_char) value[i] < 0x20 || (u_char) value[i] == 0x7f) {
            return NGX_DECLINED;
        }
    }

    return NGX_OK;
}


/* Thirty-two hex digits and nothing else.  The loop stops at the first
 * character that is not one, and a NUL is not one, so nothing is read past
 * the end of a shorter string.
 */
static ngx_int_t
ngx_http_gridfs_md5_ok(const char *md5)
{
    size_t  i;

    for (i = 0; i < 32; i++) {
        if (!((md5[i] >= '0' && md5[i] <= '9')
              || (md5[i] >= 'a' && md5[i] <= 'f')
              || (md5[i] >= 'A' && md5[i] <= 'F')))
        {
            return NGX_DECLINED;
        }
    }

    return (md5[32] == '\0') ? NGX_OK : NGX_DECLINED;
}


/* Look the file up in <root>.files.  Nothing but libmongoc and this
 * request's context is touched here; see ngx_http_gridfs_ctx_t.
 *
 * The collection is read directly and not through mongoc_gridfs_t.
 * mongoc_client_get_gridfs() makes sure both collections carry the indexes
 * GridFS wants, and it does that on every call: two listIndexes per
 * request, two more round trips to MongoDB before the first byte, and on a
 * collection that does not exist it went on to create it, indexes and all,
 * so a GET on a misspelt root_collection wrote to the database.  Indexes
 * are the business of whoever writes the files.
 */
static void
ngx_http_gridfs_lookup(ngx_http_gridfs_ctx_t *ctx)
{
    mongoc_client_t      *client;
    mongoc_collection_t  *coll;
    mongoc_cursor_t      *cursor;
    const bson_t         *doc;
    bson_error_t          error;
    bson_t                opts;

    client = mongoc_client_pool_try_pop(ctx->conf->pool);
    if (client == NULL) {
        ctx->rc = NGX_BUSY;
        return;
    }

    coll = mongoc_client_get_collection(client, (char *) ctx->conf->db.data,
                                        ctx->conf->files);

    bson_init(&opts);
    BSON_APPEND_INT64(&opts, "limit", 1);
    BSON_APPEND_BOOL(&opts, "singleBatch", true);

    cursor = mongoc_collection_find_with_opts(coll, &ctx->filter, &opts, NULL);

    if (mongoc_cursor_next(cursor, &doc)) {
        ctx->file = bson_copy(doc);
        ctx->rc = NGX_OK;

    } else if (mongoc_cursor_error(cursor, &error)) {
        bson_strncpy(ctx->err, error.message, sizeof(ctx->err));
        ctx->rc = NGX_ERROR;

    } else {
        ctx->rc = NGX_DECLINED;
    }

    mongoc_cursor_destroy(cursor);
    mongoc_collection_destroy(coll);
    bson_destroy(&opts);

    mongoc_client_pool_push(ctx->conf->pool, client);
}


/* Read ctx->want bytes from ctx->offset on into ctx->dst, out of
 * <root>.chunks, and set ctx->got.  Like ngx_http_gridfs_lookup(), this
 * touches nothing of nginx's.
 *
 * The chunks a read needs are asked for by number, all in one find with
 * singleBatch, so the server keeps no cursor open between two reads and
 * nothing has to be killed when a client goes away in the middle.  A range
 * that starts inside a chunk simply begins in the middle of the first one.
 *
 * Every chunk is checked against the record: the numbers have to follow
 * each other, and each chunk has to hold exactly chunkSize bytes, the last
 * one what is left of the length.  Anything else would put bytes in the
 * wrong place of the body, so it is an error and not a short read.
 */
static void
ngx_http_gridfs_read(ngx_http_gridfs_ctx_t *ctx)
{
    mongoc_client_t      *client;
    mongoc_collection_t  *coll;
    mongoc_cursor_t      *cursor;
    const bson_t         *doc;
    const uint8_t        *data;
    bson_error_t          error;
    bson_iter_t           iter;
    bson_subtype_t        subtype;
    bson_t                filter, opts, child;
    uint32_t              len;
    int64_t               first, last, expect, n, pos, end, base, size, take;

    ctx->got = 0;

    first = ctx->offset / ctx->chunk_size;
    last = (ctx->offset + (int64_t) ctx->want - 1) / ctx->chunk_size;

    client = mongoc_client_pool_try_pop(ctx->conf->pool);
    if (client == NULL) {
        ctx->rc = NGX_BUSY;
        return;
    }

    coll = mongoc_client_get_collection(client, (char *) ctx->conf->db.data,
                                        ctx->conf->chunks);

    bson_init(&filter);
    BSON_APPEND_VALUE(&filter, "files_id", &ctx->file_id);
    BSON_APPEND_DOCUMENT_BEGIN(&filter, "n", &child);
    BSON_APPEND_INT64(&child, "$gte", first);
    BSON_APPEND_INT64(&child, "$lte", last);
    bson_append_document_end(&filter, &child);

    bson_init(&opts);
    BSON_APPEND_DOCUMENT_BEGIN(&opts, "sort", &child);
    BSON_APPEND_INT32(&child, "n", 1);
    bson_append_document_end(&opts, &child);
    BSON_APPEND_DOCUMENT_BEGIN(&opts, "projection", &child);
    BSON_APPEND_INT32(&child, "_id", 0);
    BSON_APPEND_INT32(&child, "n", 1);
    BSON_APPEND_INT32(&child, "data", 1);
    bson_append_document_end(&opts, &child);
    BSON_APPEND_INT64(&opts, "limit", last - first + 1);
    BSON_APPEND_BOOL(&opts, "singleBatch", true);

    cursor = mongoc_collection_find_with_opts(coll, &filter, &opts, NULL);

    pos = ctx->offset;
    end = ctx->offset + (int64_t) ctx->want;
    expect = first;
    ctx->rc = NGX_OK;

    while (pos < end && mongoc_cursor_next(cursor, &doc)) {

        if (!bson_iter_init_find(&iter, doc, "n")
            || !BSON_ITER_HOLDS_NUMBER(&iter))
        {
            bson_snprintf(ctx->err, sizeof(ctx->err),
                          "a chunk after %" PRId64 " has no number",
                          expect - 1);
            ctx->rc = NGX_ERROR;
            break;
        }

        n = bson_iter_as_int64(&iter);

        if (n != expect) {
            bson_snprintf(ctx->err, sizeof(ctx->err),
                          "chunk %" PRId64 " is missing", expect);
            ctx->rc = NGX_ERROR;
            break;
        }

        if (!bson_iter_init_find(&iter, doc, "data")
            || !BSON_ITER_HOLDS_BINARY(&iter))
        {
            bson_snprintf(ctx->err, sizeof(ctx->err),
                          "chunk %" PRId64 " holds no data", n);
            ctx->rc = NGX_ERROR;
            break;
        }

        bson_iter_binary(&iter, &subtype, &len, &data);

        base = n * ctx->chunk_size;
        size = ctx->length - base;
        if (size > ctx->chunk_size) {
            size = ctx->chunk_size;
        }

        if ((int64_t) len != size) {
            bson_snprintf(ctx->err, sizeof(ctx->err),
                          "chunk %" PRId64 " holds %u bytes, the record "
                          "says %" PRId64, n, len, size);
            ctx->rc = NGX_ERROR;
            break;
        }

        take = ((end < base + size) ? end : base + size) - pos;

        memcpy(ctx->dst + (pos - ctx->offset), data + (pos - base),
               (size_t) take);

        pos += take;
        expect++;
    }

    if (ctx->rc == NGX_OK) {
        if (mongoc_cursor_error(cursor, &error)) {
            bson_strncpy(ctx->err, error.message, sizeof(ctx->err));
            ctx->rc = NGX_ERROR;

        } else if (pos < end) {
            bson_snprintf(ctx->err, sizeof(ctx->err),
                          "chunk %" PRId64 " is missing", expect);
            ctx->rc = NGX_ERROR;
        }
    }

    ctx->got = (size_t) (pos - ctx->offset);

    mongoc_cursor_destroy(cursor);
    mongoc_collection_destroy(coll);
    bson_destroy(&opts);
    bson_destroy(&filter);

    mongoc_client_pool_push(ctx->conf->pool, client);
}




static void
ngx_http_gridfs_cleanup(void *data)
{
    ngx_http_gridfs_ctx_t  *ctx = data;

    /* A body that was not read to its end: the client went away, timed
     * out, or a read failed and said so already.  One line, so that a
     * download that stopped can be told from one that finished.
     */
    if (ctx->buf != NULL && ctx->offset <= ctx->end) {
        ngx_log_error(NGX_LOG_INFO, ctx->request->connection->log, 0,
                      "gridfs: %s \"%V\" stopped after %O of %O bytes",
                      ctx->field, &ctx->key,
                      (off_t) (ctx->offset - ctx->start),
                      (off_t) (ctx->end - ctx->start + 1));
    }

    if (ctx->retry.timer_set) {
        ngx_del_timer(&ctx->retry);
    }

#if (NGX_THREADS)
    /* Not reached while a task is out: the request is blocked then, and
     * nginx does not free a blocked request.
     */
    if (ctx->task != NULL && ctx->task->event.timer_set) {
        ngx_del_timer(&ctx->task->event);
    }
#endif

    if (ctx->filter_set) {
        bson_destroy(&ctx->filter);
    }

    if (ctx->file != NULL) {
        bson_destroy(ctx->file);
    }

    if (ctx->id_set) {
        bson_value_destroy(&ctx->file_id);
    }
}


/* How many chunks one read asks for: one, or as many small ones as make up
 * NGX_HTTP_GRIDFS_READ_MIN.
 */
static int64_t
ngx_http_gridfs_per_read(ngx_http_gridfs_ctx_t *ctx)
{
    int64_t  per;

    per = NGX_HTTP_GRIDFS_READ_MIN / ctx->chunk_size;

    return (per < 1) ? 1 : per;
}


/* How much one read asks for, from ctx->offset on: up to the end of the
 * last chunk of ngx_http_gridfs_per_read(), and never past the end of the
 * range.  After the first read every read starts on a chunk boundary, so
 * no read is bigger than the buffer ngx_http_gridfs_start() makes.
 */
static size_t
ngx_http_gridfs_want(ngx_http_gridfs_ctx_t *ctx)
{
    int64_t  stop;

    stop = (ctx->offset / ctx->chunk_size + ngx_http_gridfs_per_read(ctx))
           * ctx->chunk_size;
    if (stop > ctx->end + 1) {
        stop = ctx->end + 1;
    }

    return (size_t) (stop - ctx->offset);
}


/* What a failed lookup or read says in the log. */
static void
ngx_http_gridfs_log_failure(ngx_http_request_t *r, ngx_http_gridfs_ctx_t *ctx,
    const char *doing)
{
    if (ctx->rc == NGX_BUSY) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "gridfs: every connection to \"%V\" is in use, "
                      "maxPoolSize is reached", &ctx->conf->name);
        return;
    }

    ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                  "gridfs: %s %s \"%V\" failed: %s",
                  doing, ctx->field, &ctx->key, ctx->err);
}


static void
ngx_http_gridfs_retry_handler(ngx_event_t *ev)
{
    ngx_connection_t       *c;
    ngx_http_request_t     *r;
    ngx_http_gridfs_ctx_t  *ctx;

    ctx = ev->data;
    r = ctx->request;
    c = r->connection;

    ngx_http_set_log_request(c->log, r);

    ngx_log_debug0(NGX_LOG_DEBUG_HTTP, c->log, 0, "gridfs: read again");

    ngx_http_gridfs_pump(r, ctx);
    ngx_http_run_posted_requests(c);
}


/* The read could not be started just now, because the thread pool's queue
 * was full or every client of the connection pool was taken.  The header
 * is out by then, so answering 503 is no longer possible, and cutting the
 * download off for a moment's congestion would be wrong: the read is tried
 * again shortly instead.  Only a new request is turned away, with 503.
 */
static void
ngx_http_gridfs_retry(ngx_http_request_t *r, ngx_http_gridfs_ctx_t *ctx)
{
    if (ctx->retry.handler == NULL) {
        ctx->retry.handler = ngx_http_gridfs_retry_handler;
        ctx->retry.data = ctx;
        ctx->retry.log = r->connection->log;
    }

    ngx_add_timer(&ctx->retry, NGX_HTTP_GRIDFS_RETRY);
}


#if (NGX_THREADS)

/* In a thread of the pool.  Nothing of nginx's is touched here, no pool,
 * no log, no chain: ctx->work talks to libmongoc and writes into ctx and
 * into the buffer the event loop handed over.
 */
static void
ngx_http_gridfs_thread_handler(void *data, ngx_log_t *log)
{
    ngx_http_gridfs_ctx_t  *ctx = data;

#if (NGX_DEBUG)
    if (!ctx->busy) {
        /* reported by the completion handler, a thread does not log */
        ctx->misused = 1;
        return;
    }
#endif

    ctx->work(ctx);
}


static void
ngx_http_gridfs_thread_done(ngx_event_t *ev)
{
    ngx_connection_t       *c;
    ngx_http_request_t     *r;
    ngx_http_gridfs_ctx_t  *ctx;

    ctx = ev->data;
    r = ctx->request;
    c = r->connection;

    ngx_http_set_log_request(c->log, r);

    if (ev->timedout) {
        /* Not an error: a read that takes a minute is bounded by
         * socketTimeoutMS and serverSelectionTimeoutMS, and it ends.  The
         * timer is set again, so that a worker that is shutting down still
         * has one and does not leave before the read is back.
         */
        ngx_log_error(NGX_LOG_WARN, c->log, 0,
                      "gridfs: %s \"%V\" has been waiting for MongoDB in a "
                      "thread for %M ms", ctx->field, &ctx->key,
                      (ngx_msec_t) NGX_HTTP_GRIDFS_TASK_TIMER);
        ev->timedout = 0;
        ngx_add_timer(ev, NGX_HTTP_GRIDFS_TASK_TIMER);
        return;
    }

    if (ev->timer_set) {
        ngx_del_timer(ev);
    }

#if (NGX_DEBUG)
    if (!ctx->busy || ctx->misused) {
        ngx_log_error(NGX_LOG_ALERT, c->log, 0,
                      "gridfs: a task of %s \"%V\" ran without being posted",
                      ctx->field, &ctx->key);
        ngx_debug_point();
    }
#endif

    ctx->busy = 0;

    r->main->blocked--;
    r->aio = 0;

    if (r->done || r->main->terminated) {
        /* The request was given up while the read was out, the client
         * hung up or the worker is shutting down.  nginx kept it alive
         * because it was blocked, and this hands it back to be closed;
         * nothing more is read for it.
         */
        c->write->handler(c->write);
        return;
    }

    if (ctx->work == ngx_http_gridfs_lookup) {
        ngx_http_gridfs_found(r, ctx);

    } else {
        ctx->filled = 1;
        ngx_http_gridfs_pump(r, ctx);
    }

    ngx_http_run_posted_requests(c);
}


/* Hand ctx->work to the location's thread pool.  NGX_OK when it is posted,
 * NGX_DECLINED when the pool refused it, which is a full queue, NGX_ERROR
 * when there was not even memory for the task.
 */
static ngx_int_t
ngx_http_gridfs_post(ngx_http_request_t *r, ngx_http_gridfs_ctx_t *ctx)
{
    ngx_thread_task_t  *task;

    if (ctx->busy) {
        ngx_log_error(NGX_LOG_ALERT, r->connection->log, 0,
                      "gridfs: %s \"%V\" has a task out already",
                      ctx->field, &ctx->key);
#if (NGX_DEBUG)
        ngx_debug_point();
#endif
        return NGX_ERROR;
    }

    task = ctx->task;

    if (task == NULL) {
        task = ngx_thread_task_alloc(r->pool, 0);
        if (task == NULL) {
            return NGX_ERROR;
        }

        task->handler = ngx_http_gridfs_thread_handler;
        task->ctx = ctx;
        task->event.handler = ngx_http_gridfs_thread_done;
        task->event.data = ctx;
        task->event.log = r->connection->log;

        ctx->task = task;
    }

    /* Set before the post: the thread may run the task before
     * ngx_thread_task_post() has returned.
     */
    ctx->busy = 1;

    if (ngx_thread_task_post(ctx->conf->thread_pool, task) != NGX_OK) {
        ctx->busy = 0;
        return NGX_DECLINED;
    }

    ngx_add_timer(&task->event, NGX_HTTP_GRIDFS_TASK_TIMER);

    /* The same two things nginx does for its own reads in threads: a
     * blocked request is not freed when it is terminated, so the task
     * never writes into memory that has gone.
     */
    r->main->blocked++;
    r->aio = 1;

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                   "gridfs: %s in a thread for \"%V\"",
                   (ctx->work == ngx_http_gridfs_lookup) ? "lookup" : "read",
                   &ctx->key);

    return NGX_OK;
}

#endif


/* Send the body, one buffer at a time.
 *
 * There is exactly one buffer per request, and it is filled again only
 * once the filter chain has taken all of it: if the client is slower than
 * MongoDB, the next read waits for the write event instead of piling up
 * another buffer.  A request therefore holds one buffer of the body, and
 * libmongoc the reply it was copied out of while a read runs, however big
 * the file and however slow the client.
 *
 * Called when the header is out, from the write event, and whenever a read
 * has finished.  It loops rather than recursing, so a file of many
 * thousand chunks sent to a fast client does not mean as many frames on
 * the stack.
 */
static void
ngx_http_gridfs_pump(ngx_http_request_t *r, ngx_http_gridfs_ctx_t *ctx)
{
    ngx_int_t                  rc;
    ngx_buf_t                 *b;
    ngx_chain_t                out, *in;
    ngx_event_t               *wev;
    ngx_connection_t          *c;
    ngx_http_core_loc_conf_t  *clcf;

    c = r->connection;
    wev = c->write;
    b = ctx->buf;

    for ( ;; ) {

        in = NULL;

        if (ctx->filled) {
            ctx->filled = 0;

            if (ctx->rc == NGX_BUSY) {
                /* every client of the pool taken: the same read again */
                ngx_http_gridfs_retry(r, ctx);
                return;
            }

            if (ctx->rc != NGX_OK) {
                ngx_http_gridfs_log_failure(r, ctx, "reading");
                ngx_http_finalize_request(r, NGX_ERROR);
                return;
            }

            b->pos = b->start;
            b->last = b->start + ctx->got;
            ctx->offset += ctx->got;

            b->last_buf = (ctx->offset > ctx->end && r == r->main) ? 1 : 0;
            b->last_in_chain = (ctx->offset > ctx->end) ? 1 : 0;

            /* Every read is flushed, not just the last one: the next one
             * is a round trip to the database away, so there is nothing to
             * be gained by holding this one back.
             */
            b->flush = 1;

            out.buf = b;
            out.next = NULL;
            in = &out;
        }

        if (in != NULL || r->buffered || c->buffered || r->postponed) {
            rc = ngx_http_output_filter(r, in);

            if (rc == NGX_ERROR) {
                ngx_http_finalize_request(r, NGX_ERROR);
                return;
            }

        } else {
            rc = NGX_OK;
        }

        if (ctx->offset > ctx->end) {
            /* All of it is in the chain, and what the client has not
             * taken yet nginx's own writer sends.
             */
            ngx_http_finalize_request(r, rc);
            return;
        }

        if (b->pos != b->last) {
            /* Not all of it taken yet: wait until the client has. */
            clcf = ngx_http_get_module_loc_conf(r->main, ngx_http_core_module);

            if (!wev->delayed) {
                ngx_add_timer(wev, clcf->send_timeout);
            }

            if (ngx_handle_write_event(wev, clcf->send_lowat) != NGX_OK) {
                ngx_http_finalize_request(r, NGX_ERROR);
            }

            return;
        }

        /* The buffer is free again.  Nothing is waiting for the client
         * now, so the send timeout does not run while MongoDB is asked.
         */
        if (wev->timer_set && !wev->delayed) {
            ngx_del_timer(wev);
        }

        ctx->dst = b->start;
        ctx->want = ngx_http_gridfs_want(ctx);
        ctx->work = ngx_http_gridfs_read;

#if (NGX_THREADS)
        if (ctx->conf->threads) {

            switch (ngx_http_gridfs_post(r, ctx)) {

            case NGX_OK:
                /* ngx_http_gridfs_thread_done() comes back here */
                return;

            case NGX_DECLINED:
                ngx_http_gridfs_retry(r, ctx);
                return;

            default:
                ngx_http_finalize_request(r, NGX_ERROR);
                return;
            }
        }
#endif

        ngx_http_gridfs_read(ctx);
        ctx->filled = 1;
    }
}


static void
ngx_http_gridfs_write_handler(ngx_http_request_t *r)
{
    ngx_event_t               *wev;
    ngx_connection_t          *c;
    ngx_http_gridfs_ctx_t     *ctx;
    ngx_http_core_loc_conf_t  *clcf;

    c = r->connection;
    wev = c->write;

    ngx_log_debug0(NGX_LOG_DEBUG_HTTP, c->log, 0, "gridfs write handler");

    if (wev->timedout) {
        ngx_log_error(NGX_LOG_INFO, c->log, NGX_ETIMEDOUT,
                      "client timed out");
        c->timedout = 1;

        ngx_http_finalize_request(r, NGX_HTTP_REQUEST_TIME_OUT);
        return;
    }

    ctx = ngx_http_get_module_ctx(r, ngx_http_gridfs_module);

    if (ctx == NULL || ctx->buf == NULL || ctx->busy || ctx->retry.timer_set) {
        /* Nothing of this request is waiting for the client: the header
         * is not out yet, or a read is in a thread or about to be tried
         * again, and the buffer is not in the chain while either is.  With
         * a level-triggered event method the event has to go, or it would
         * come back at once.
         */
        if (ngx_handle_write_event(wev, 0) != NGX_OK) {
            ngx_http_finalize_request(r, NGX_ERROR);
        }

        return;
    }

    if (wev->delayed) {
        /* limit_rate holds the connection back; its own timer wakes this
         * up again.
         */
        clcf = ngx_http_get_module_loc_conf(r->main, ngx_http_core_module);

        if (ngx_handle_write_event(wev, clcf->send_lowat) != NGX_OK) {
            ngx_http_finalize_request(r, NGX_ERROR);
        }

        return;
    }

    ngx_http_gridfs_pump(r, ctx);
}


/* The record is there: answer from it.  Returns NGX_DONE when the header
 * is out and the body is to follow, and what to finalize the request with
 * otherwise.
 */
static ngx_int_t
ngx_http_gridfs_start(ngx_http_request_t *r, ngx_http_gridfs_ctx_t *ctx)
{
    ngx_http_core_loc_conf_t  *clcf;
    bson_iter_t                iter, child;
    ngx_int_t                  rc;
    const char                *content_type, *md5;
    int64_t                    length, start, end, upload_date, size;
    size_t                     content_type_len;
    uint32_t                   utf8_len;

    clcf = ngx_http_get_module_loc_conf(r, ngx_http_core_module);

    switch (ctx->rc) {

    case NGX_OK:
        break;

    case NGX_DECLINED:
        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "gridfs: no file with %s \"%V\"", ctx->field, &ctx->key);
        return NGX_HTTP_NOT_FOUND;

    default:
        ngx_http_gridfs_log_failure(r, ctx, "looking for");
        return NGX_HTTP_SERVICE_UNAVAILABLE;
    }

    /* The record, read the way the GridFS specification writes it.  The
     * length is an int64 there, and was an int32 or a double in what some
     * older drivers wrote; any of those is taken.
     */
    if (!bson_iter_init_find(&iter, ctx->file, "_id")) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "gridfs: the record of %s \"%V\" has no _id",
                      ctx->field, &ctx->key);
        return NGX_HTTP_SERVICE_UNAVAILABLE;
    }

    bson_value_copy(bson_iter_value(&iter), &ctx->file_id);
    ctx->id_set = 1;

    if (!bson_iter_init_find(&iter, ctx->file, "length")
        || !BSON_ITER_HOLDS_NUMBER(&iter)
        || bson_iter_as_int64(&iter) < 0)
    {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "gridfs: the record of %s \"%V\" has no length",
                      ctx->field, &ctx->key);
        return NGX_HTTP_SERVICE_UNAVAILABLE;
    }

    length = bson_iter_as_int64(&iter);
    ctx->length = length;

    ctx->chunk_size = NGX_HTTP_GRIDFS_CHUNK_SIZE;

    if (bson_iter_init_find(&iter, ctx->file, "chunkSize")
        && BSON_ITER_HOLDS_NUMBER(&iter)
        && bson_iter_as_int64(&iter) > 0)
    {
        ctx->chunk_size = bson_iter_as_int64(&iter);
    }

    if (ctx->chunk_size > NGX_HTTP_GRIDFS_CHUNK_MAX) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "gridfs: the record of %s \"%V\" says its chunks "
                      "are %L bytes, more than a document can hold",
                      ctx->field, &ctx->key, ctx->chunk_size);
        return NGX_HTTP_SERVICE_UNAVAILABLE;
    }

    upload_date = 0;
    if (bson_iter_init_find(&iter, ctx->file, "uploadDate")
        && BSON_ITER_HOLDS_DATE_TIME(&iter))
    {
        upload_date = bson_iter_date_time(&iter);
    }

    md5 = NULL;
    if (bson_iter_init_find(&iter, ctx->file, "md5")
        && BSON_ITER_HOLDS_UTF8(&iter))
    {
        md5 = bson_iter_utf8(&iter, NULL);
    }

    /* The top-level "contentType" field went out of the GridFS
     * specification in 2019, along with md5 and aliases, and what a driver
     * is told about a content type today is written into the file's
     * metadata document instead.  Both places are read, the deprecated
     * field first: a file written by the drivers this module was serving a
     * decade ago has it there and nowhere else.
     */
    content_type = NULL;
    content_type_len = 0;

    if (bson_iter_init_find(&iter, ctx->file, "contentType")
        && BSON_ITER_HOLDS_UTF8(&iter))
    {
        content_type = bson_iter_utf8(&iter, &utf8_len);
        content_type_len = utf8_len;
    }

    if (content_type_len == 0
        && bson_iter_init(&iter, ctx->file)
        && bson_iter_find_descendant(&iter, "metadata.contentType", &child)
        && BSON_ITER_HOLDS_UTF8(&child))
    {
        content_type = bson_iter_utf8(&child, &utf8_len);
        content_type_len = utf8_len;
    }

    start = 0;
    end = (length > 0) ? length - 1 : 0;

    rc = ngx_http_gridfs_range(r, length, &start, &end);

    if (rc == NGX_HTTP_RANGE_NOT_SATISFIABLE) {
        r->headers_out.status = NGX_HTTP_RANGE_NOT_SATISFIABLE;
        r->headers_out.content_length_n = 0;
        r->headers_out.content_range = ngx_list_push(&r->headers_out.headers);

        if (r->headers_out.content_range == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        r->headers_out.content_range->hash = 1;
        ngx_str_set(&r->headers_out.content_range->key, "Content-Range");

        r->headers_out.content_range->value.data =
            ngx_pnalloc(r->pool, sizeof("bytes */") - 1 + NGX_OFF_T_LEN);
        if (r->headers_out.content_range->value.data == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        r->headers_out.content_range->value.len =
            ngx_sprintf(r->headers_out.content_range->value.data,
                        "bytes */%O", (off_t) length)
            - r->headers_out.content_range->value.data;

        rc = ngx_http_send_header(r);
        if (rc == NGX_ERROR || rc > NGX_OK) {
            return rc;
        }

        return ngx_http_send_special(r, NGX_HTTP_LAST);
    }

    if (rc == NGX_OK) {
        r->headers_out.status = NGX_HTTP_PARTIAL_CONTENT;
        r->headers_out.content_length_n = end - start + 1;

        r->headers_out.content_range = ngx_list_push(&r->headers_out.headers);
        if (r->headers_out.content_range == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        r->headers_out.content_range->hash = 1;
        ngx_str_set(&r->headers_out.content_range->key, "Content-Range");

        r->headers_out.content_range->value.data =
            ngx_pnalloc(r->pool,
                        sizeof("bytes -/") - 1 + 3 * NGX_OFF_T_LEN);
        if (r->headers_out.content_range->value.data == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        r->headers_out.content_range->value.len =
            ngx_sprintf(r->headers_out.content_range->value.data,
                        "bytes %O-%O/%O", (off_t) start, (off_t) end,
                        (off_t) length)
            - r->headers_out.content_range->value.data;

    } else {
        r->headers_out.status = NGX_HTTP_OK;
        r->headers_out.content_length_n = length;
        start = 0;
        end = (length > 0) ? length - 1 : -1;
    }

    /* Copied out of the record into the request: a header value has to
     * outlive everything that might still look at it, an access log
     * included.
     */
    if (content_type_len != 0
        && ngx_http_gridfs_header_value_ok(content_type, content_type_len)
           == NGX_OK)
    {
        r->headers_out.content_type.data = ngx_pnalloc(r->pool,
                                                       content_type_len);
        if (r->headers_out.content_type.data == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        ngx_memcpy(r->headers_out.content_type.data, content_type,
                   content_type_len);
        r->headers_out.content_type.len = content_type_len;
        r->headers_out.content_type_lowcase = NULL;

    } else {
        if (content_type_len != 0) {
            ngx_log_error(NGX_LOG_WARN, r->connection->log, 0,
                          "gridfs: the content type of %s \"%V\" is not a "
                          "header value, the default type is used instead",
                          ctx->field, &ctx->key);
        }

        r->headers_out.content_type = clcf->default_type;
        r->headers_out.content_type_lowcase = NULL;
    }
    r->headers_out.content_type_len = r->headers_out.content_type.len;

    /* GridFS keeps the upload time in milliseconds. */
    if (upload_date > 0) {
        r->headers_out.last_modified_time = (time_t) (upload_date / 1000);
    }

    /* The md5 of a GridFS file is not required any more -- it was taken out
     * of the specification in 2019 -- so a file written by a recent driver
     * may not have one, and then there is nothing to make an ETag from.
     */
    if (md5 != NULL && ngx_http_gridfs_md5_ok(md5) == NGX_OK) {
        r->headers_out.etag = ngx_list_push(&r->headers_out.headers);
        if (r->headers_out.etag == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        r->headers_out.etag->hash = 1;
        ngx_str_set(&r->headers_out.etag->key, "ETag");

        r->headers_out.etag->value.len = ngx_strlen(md5) + 2;
        r->headers_out.etag->value.data = ngx_pnalloc(r->pool,
                                              r->headers_out.etag->value.len);
        if (r->headers_out.etag->value.data == NULL) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }

        ngx_sprintf(r->headers_out.etag->value.data, "\"%s\"", md5);
    }

    rc = ngx_http_send_header(r);

    if (rc == NGX_ERROR || rc > NGX_OK || r->header_only) {
        return rc;
    }

    if (length == 0 || end < start) {
        return ngx_http_send_special(r, NGX_HTTP_LAST);
    }

    /* One buffer for the whole body, as big as the biggest read, or as the
     * range where that is smaller; see ngx_http_gridfs_pump().  Not the
     * size of the first read: a range that starts inside a chunk makes
     * that one shorter than the rest.
     */
    ctx->start = start;
    ctx->end = end;
    ctx->offset = start;

    size = ngx_http_gridfs_per_read(ctx) * ctx->chunk_size;
    if (size > end - start + 1) {
        size = end - start + 1;
    }

    ctx->buf = ngx_create_temp_buf(r->pool, (size_t) size);
    if (ctx->buf == NULL) {
        return NGX_ERROR;
    }

    /* From here on ngx_http_gridfs_cleanup() reports a body that stops
     * before its last byte.
     */
    return NGX_DONE;
}


static void
ngx_http_gridfs_found(ngx_http_request_t *r, ngx_http_gridfs_ctx_t *ctx)
{
    ngx_int_t  rc;

    rc = ngx_http_gridfs_start(r, ctx);

    if (rc != NGX_DONE) {
        ngx_http_finalize_request(r, rc);
        return;
    }

    /* The first read is made by the pump, like every other. */
    ngx_http_gridfs_pump(r, ctx);
}


static ngx_int_t
ngx_http_gridfs_handler(ngx_http_request_t *r)
{
    ngx_http_gridfs_loc_conf_t  *glcf;
    ngx_http_gridfs_ctx_t       *ctx;
    ngx_http_core_loc_conf_t    *clcf;
    ngx_pool_cleanup_t          *cln;
    bson_oid_t                   oid;
    ngx_str_t                    key;
    ngx_int_t                    rc, n;
    const char                  *field;
    u_char                      *dst, *src;

    glcf = ngx_http_get_module_loc_conf(r, ngx_http_gridfs_module);
    clcf = ngx_http_get_module_loc_conf(r, ngx_http_core_module);

    if (!(r->method & (NGX_HTTP_GET|NGX_HTTP_HEAD))) {
        return NGX_HTTP_NOT_ALLOWED;
    }

    rc = ngx_http_discard_request_body(r);
    if (rc != NGX_OK) {
        return rc;
    }

    if (glcf->pool == NULL) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "gridfs: no connection pool for database \"%V\"",
                      &glcf->db);
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    /* The key is what follows the location, unescaped: a filename may
     * contain a space, and an identifier may not contain a %.
     */
    if (r->uri.len <= clcf->name.len) {
        return NGX_HTTP_NOT_FOUND;
    }

    key.len = r->uri.len - clcf->name.len;

    key.data = ngx_pnalloc(r->pool, key.len + 1);
    if (key.data == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    dst = key.data;
    src = r->uri.data + clcf->name.len;
    ngx_unescape_uri(&dst, &src, key.len, 0);
    *dst = '\0';
    key.len = dst - key.data;

    if (key.len == 0) {
        return NGX_HTTP_NOT_FOUND;
    }

    /* A key with a NUL byte in it -- "%00" in the request -- cannot name
     * anything in GridFS, and passing it on would mean asking for a
     * different, shorter name than the one that arrived: the filter below
     * is built with the length, but a log line is not.
     */
    if (memchr(key.data, '\0', key.len) != NULL) {
        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "gridfs: the key holds a NUL byte");
        return NGX_HTTP_NOT_FOUND;
    }

    field = (glcf->field == NGX_HTTP_GRIDFS_FIELD_FILENAME)
            ? "filename" : "_id";

    ctx = ngx_pcalloc(r->pool, sizeof(ngx_http_gridfs_ctx_t));
    if (ctx == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    cln = ngx_pool_cleanup_add(r->pool, 0);
    if (cln == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    cln->handler = ngx_http_gridfs_cleanup;
    cln->data = ctx;

    ctx->conf = glcf;
    ctx->request = r;
    ctx->key = key;
    ctx->field = field;

    bson_init(&ctx->filter);
    ctx->filter_set = 1;

    switch (glcf->type) {

    case NGX_HTTP_GRIDFS_TYPE_OID:
        if (!bson_oid_is_valid((char *) key.data, key.len)) {
            /* Not an object id, so no object has it.  Answering 404 rather
             * than 500: what arrived is a request for something that cannot
             * exist, not a fault of this server's.
             */
            ngx_log_debug1(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                           "gridfs: \"%V\" is not an object id", &key);
            return NGX_HTTP_NOT_FOUND;
        }

        bson_oid_init_from_string(&oid, (char *) key.data);
        BSON_APPEND_OID(&ctx->filter, field, &oid);
        break;

    case NGX_HTTP_GRIDFS_TYPE_INT:
        n = ngx_atoi(key.data, key.len);
        if (n == NGX_ERROR) {
            ngx_log_debug1(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                           "gridfs: \"%V\" is not a number", &key);
            return NGX_HTTP_NOT_FOUND;
        }

        /* int64, which also matches a value stored as int32: MongoDB
         * compares numbers across those two types.
         */
        BSON_APPEND_INT64(&ctx->filter, field, (int64_t) n);
        break;

    default: /* NGX_HTTP_GRIDFS_TYPE_STRING */
        /* With the length, not with BSON_APPEND_UTF8, which takes -1 and
         * then asks strlen: the other two branches here work from key.len,
         * and all three have to mean the same key.
         */
        bson_append_utf8(&ctx->filter, field, (int) ngx_strlen(field),
                         (char *) key.data, (int) key.len);
        break;
    }

    ngx_http_set_ctx(r, ctx, ngx_http_gridfs_module);

    ctx->work = ngx_http_gridfs_lookup;

#if (NGX_THREADS)
    if (glcf->threads) {

        switch (ngx_http_gridfs_post(r, ctx)) {

        case NGX_OK:
            break;

        case NGX_DECLINED:
            /* nginx said why, "thread pool ... queue overflow" */
            return NGX_HTTP_SERVICE_UNAVAILABLE;

        default:
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }
    }
#endif

    /* From here on the request is finalized by this module, from wherever
     * the answer is ready; the reference taken here is what keeps it alive
     * until then, and returning NGX_DONE gives the content phase's back.
     */
    r->main->count++;

    r->write_event_handler = ngx_http_gridfs_write_handler;

    if (!r->discard_body) {
        /* A client that hangs up is noticed while the body waits for it,
         * not only when the next write fails.
         */
        r->read_event_handler = ngx_http_test_reading;
    }

    if (!glcf->threads) {
        ngx_http_gridfs_lookup(ctx);
        ngx_http_gridfs_found(r, ctx);
    }

    return NGX_DONE;
}
