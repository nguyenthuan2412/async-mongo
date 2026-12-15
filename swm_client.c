
/*
 * Connection string parsing, topology discovery, server selection,
 * connection handling, wire protocol (OP_MSG / OP_COMPRESSED),
 * authentication (SCRAM-SHA-1/256, PLAIN, X509) and command execution.
 *
 * Coroutine model: every socket is a php_stream created through
 * php_stream_xport_create(). With Swoole's runtime hooks enabled the
 * stream is a coroutine socket, so any read/write yields. Shared state
 * (topology, pools) is only mutated between I/O calls; objects that must
 * survive a yield are reference counted.
 */
#include "php_async_mongo.h"
#include <netinet/in.h>
#include <netinet/tcp.h>
#include "ext/standard/base64.h"
#include "ext/standard/url.h"
#include "ext/standard/php_var.h"
#include "ext/standard/md5.h"
#include "SAPI.h"
#include <zlib.h>
#ifdef SWM_HAVE_GSSAPI
# ifdef SWM_GSSAPI_APPLE
#  include <GSS/GSS.h>
# else
#  include <gssapi/gssapi.h>
#  include <gssapi/gssapi_krb5.h>
#  ifdef SWM_HAVE_GSS_PASSWORD
#   include <gssapi/gssapi_ext.h>
#  endif
# endif
# include <netdb.h>
#endif
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>

#if PHP_VERSION_ID >= 80200
#include "ext/random/php_random.h"
#else
#include "ext/standard/php_random.h"
#include "ext/standard/php_mt_rand.h"
#endif

#define OP_COMPRESSED 2012
#define OP_MSG 2013
#define SWM_MAX_MESSAGE (48 * 1024 * 1024)
#define SWM_MAX_REPLY (64 * 1024 * 1024)

typedef enum {
    SRV_UNKNOWN = 0,
    SRV_STANDALONE,
    SRV_MONGOS,
    SRV_RS_PRIMARY,
    SRV_RS_SECONDARY,
    SRV_RS_ARBITER,
    SRV_RS_OTHER,
    SRV_RS_GHOST,
    SRV_LOAD_BALANCER,
} srv_type;

static const char *srv_type_names[] = {
    "Unknown", "Standalone", "Mongos", "RSPrimary", "RSSecondary", "RSArbiter", "RSOther", "RSGhost", "LoadBalancer",
};

typedef enum {
    TOPO_UNKNOWN = 0,
    TOPO_SINGLE,
    TOPO_RS_NO_PRIMARY,
    TOPO_RS_WITH_PRIMARY,
    TOPO_SHARDED,
    TOPO_LOAD_BALANCED,
} topo_type;

static const char *topo_names[] = {"Unknown", "Single", "ReplicaSetNoPrimary", "ReplicaSetWithPrimary", "Sharded", "LoadBalanced"};

typedef enum { RP_PRIMARY = 0, RP_PRIMARY_PREFERRED, RP_SECONDARY, RP_SECONDARY_PREFERRED, RP_NEAREST } rp_mode;
static const char *rp_names[] = {"primary", "primaryPreferred", "secondary", "secondaryPreferred", "nearest"};

typedef struct {
    rp_mode mode;
    zval *tags;             /* borrowed: array of tag sets */
    zend_long max_staleness;
    zend_string *avoid;     /* borrowed: server to deprioritize (the one a retried attempt failed on) */
} readpref;

typedef struct _swm_conn {
    php_stream *stream;
    swm_server *server;
    uint64_t generation;
    int64_t last_used;
    int compressor;
    zend_bool broken;
    zend_bool legacy_hello;
    int pins;                    /* load balanced: cursors / transactions pinned to this connection */
    zend_bool detached;          /* closed while still pinned: freed by the last unpin */
    zend_bool awaiting;          /* streaming monitor: the reply of an awaitable hello is waited for in slices */
    zend_bool more_to_come_next; /* next message is an unacknowledged write */
    int64_t deadline;            /* CSOT deadline for the next round trip (0 = none) */
    int64_t io_timeout;          /* per read / write timeout in us (0 = none), for the fiber runtimes */
    zend_bool nonblock;          /* stream is in non blocking mode (revolt / react) */
    zend_bool timed_out;         /* the last failed read / write timed out */
    zend_long server_conn_id;    /* hello "connectionId" (0 = unknown) */
    int64_t hello_rtt;           /* duration of the handshake's hello in us: the RTT sample of a new monitoring connection */
    zval service_id;             /* hello "serviceId" (load balanced), UNDEF otherwise */
    zend_string *svc_key;        /* load balanced: serviceId as a string, the key of its pool generation */
    uint64_t svc_generation;     /* load balanced: the serviceId's pool generation when the connection was made */
    /* the server's connection */
    zend_long id;                /* connection id, from 1 per server; 0 for monitoring connections */
    struct _swm_conn *lnext, *lprev; /* the server's list of established connections (at most one) */
    zend_bool listed;
    zend_bool available;         /* checked in: not in use */
    zend_bool interrupted;       /* its socket was shut down by a clear (interruptInUseConnections) */
    zend_bool abandon;           /* inherited through fork(): close without touching the peer */
    zend_string *persist_id;     /* persistent stream id (kept across requests), NULL otherwise */
    int rt_kind;                 /* runtime that opened the socket (SWM_RT_*) */
} swm_conn;

/* a connection being established (CMAP "pending"): counted in total, not yet usable */
typedef struct _swm_pending {
    struct _swm_pending *next, *prev;
    zend_long id;
    uint64_t generation;
    int64_t created;
    swm_conn *conn;              /* set by conn_open() once the socket exists */
    zend_bool interrupted;
} swm_pending;

/* a task waiting for the server's connection; lives on the waiting task's own stack */
typedef struct _swm_waiter {
    struct _swm_waiter *next, *prev;
    zval parker;                 /* runtime wake-up handle, created on the first wait */
    zend_bool permit;            /* woken before the handle existed */
    zend_bool cleared;           /* the pool was cleared or closed while waiting */
} swm_waiter;

#define POOL_PAUSED 0
#define POOL_READY  1
#define POOL_CLOSED 2

struct _swm_server {
    uint32_t refcount;
    zend_string *address;
    zend_string *host;
    int port;
    zend_bool is_unix;
    zend_bool removed;
    srv_type type;
    int64_t rtt;          /* microseconds, EWMA */
    int64_t rtt_samples[10]; /* the last round trip times (CSOT minimum RTT) */
    int rtt_n;               /* samples taken (only the last 10 are kept) */
    int64_t last_update;
    zend_string *set_name;
    zend_string *error;
    zend_long max_wire;
    zend_long max_bson;
    zend_long max_msg;
    zend_long max_batch;
    zend_long session_timeout; /* minutes, -1 if sessions unsupported */
    zval tags;
    zval hosts;
    zval hello;
    zval tv;              /* topologyVersion of the description (from hello or a state change error), UNDEF: none */
    int64_t last_write_ms; /* lastWrite.lastWriteDate, for maxStalenessSeconds */
    swm_conn **idle;
    int idle_count;
    int idle_cap;
    int total;            /* pending + available + in use: 0 or 1 */
    uint64_t generation;
    HashTable *svc_gens;  /* load balanced: pool generation per serviceId (key: serviceId string, value: count) */
    swm_conn *monitor;
    /* streaming monitoring: a task runs awaitable hellos on the monitoring connection, another one measures the round
     * trip time on a connection of its own; both own their connection while they run */
    zend_bool streaming;  /* the monitor task runs (topology scans leave the server to it) */
    zend_bool rtt_running;
    zend_bool check_now;  /* a check is wanted: ends the monitor's wait after a failed check */
    zend_bool cancel_check; /* an application error marked the server unknown: the awaitable hello is abandoned */
    swm_conn *rtt_conn;
    /* the connection (one per server, like ext-mongodb; the FIFO wait queue lets coroutines share it) */
    int pool_state;       /* POOL_PAUSED until the first successful check */
    void *holder;         /* task that has the connection checked out (see task_id()) */
    int pending;
    zend_long next_conn_id;
    swm_waiter *wq_head, *wq_tail;
    int wq_len;
    swm_conn *conns;      /* the established connection */
    swm_pending *pend;    /* the connection being established */
};

struct _swm_client {
    uint32_t refcount;
    zend_bool closed;

    swm_server **servers;
    int nservers;
    int servers_cap;
    int nseeds;
    topo_type topo;
    int64_t last_scan;
    zend_bool scanning;

    zval options;
    zend_string *set_name;
    zend_bool has_max_set_version; /* SDAM: the highest setVersion / electionId seen from a primary */
    zend_long max_set_version;
    zval max_election_id;          /* ObjectId, UNDEF: none */
    zend_bool direct;
    zend_bool load_balanced;
    zend_string *username;
    zend_string *password;
    zend_string *auth_source;
    zend_string *auth_mechanism;
    zval auth_props;            /* authMechanismProperties */
    zval oidc_callback;         /* driverOptions['oidcCallback'] */
    zend_string *oidc_token;    /* cached OIDC access token */
    zend_string *aws_key, *aws_secret, *aws_token; /* cached temporary AWS credentials */
    int64_t aws_expire;
    zend_string *default_db;
    zend_string *appname;
    /* all durations in microseconds: no floating point may live across a coroutine
     * switch (Swoole on arm64 does not preserve d8-d15, see config.m4) */
    int64_t connect_timeout;
    int64_t socket_timeout;
    int64_t sst;
    int64_t heartbeat;
    int64_t local_threshold;
    pid_t pid;                  /* process that owns the connections (fork detection) */
    zend_string *persist_key;   /* connections and topology kept across requests under this key (NULL: not) */
    zend_bool retry_writes;
    zend_bool retry_reads;
    zend_long max_adaptive_retries;   /* client backpressure: retries after overload errors */
    zend_bool overload_retargeting;   /* enableOverloadRetargeting */
    zend_bool tls;
    php_stream_context *ctx;
    zval ctx_zv;
    int compressors[3];     /* preference order: 1 snappy, 2 zlib, 3 zstd */
    int ncompressors;
    int zlib_level;
    zval read_pref;
    zval write_concern;
    zval read_concern;

    zval cluster_time;
    swm_server_session *sess_pool;
    int sess_count;
    int sess_cap;
    zend_long session_timeout;
    zval subscribers;
    zval kill_queue;

    /* SCRAM salted password cache */
    zend_string *scram_key;
    zend_string *scram_salted;

    int64_t timeout;        /* timeoutMS in microseconds (0 = disabled) */
    zend_string *api_version;
    int api_strict;         /* -1 unset, 0 false, 1 true */
    int api_deprecation;
    zval topology_id;
    zval topo_published;          /* SDAM: last published topology description (IS_UNDEF: none yet) */
    zend_string *topo_published_sig;       /* ObjectId used by SDAM events */
    zend_bool topology_opened;
    zend_long id;           /* registry id used by background coroutines */
    int monitor_mode;       /* serverMonitoringMode: 0 auto, 1 stream, 2 poll */
    int monitor_tasks;      /* running streaming monitor and RTT tasks (each holds a reference) */
    int pending_checks;     /* parallel heartbeat checks in flight */
    zend_bool bg_scan;      /* a background refresh is running */
    swm_crypt *crypt;       /* driverOptions['autoEncryption'] */
    /* mongodb+srv */
    zend_string *srv_host;  /* the host name the SRV and TXT records are looked up for (NULL: not mongodb+srv) */
    zend_string *srv_suffix; /* ".domainname" a returned host name ends with (NULL: srvHostValidator decides) */
    zval srv_validator;     /* driverOptions['srvHostValidator'] */
    int64_t srv_interval;   /* rescanSRVIntervalMS, in microseconds */
    int64_t srv_last;       /* end of the last SRV lookup */
};

static zend_bool has_sdam(swm_client *c);
static void remove_server(swm_server *s);
static void emit_server_event(swm_client *c, int kind, const char *method, swm_server *s);

/* ======================================================== small helpers */
static int64_t g_operation_id = 0;

static void check_hooks(swm_client *c, zend_bool is_unix)
{
    static zend_bool warned = 0;
    zend_class_entry *ce;
    zval r;
    zval *flag;
    zend_long need;
    int kind;
    const char *cname;
    if (warned || !SWMG(warn_blocking)) return;
    kind = swm_rt_current();
    if (kind != SWM_RT_SWOOLE && kind != SWM_RT_OPENSWOOLE) return;
    ce = zend_hash_str_find_ptr(EG(class_table), ZEND_STRL("openswoole\\runtime"));
    if (!ce || kind == SWM_RT_SWOOLE) ce = zend_hash_str_find_ptr(EG(class_table), ZEND_STRL("swoole\\runtime"));
    if (!ce) return;
    cname = is_unix ? "SWOOLE_HOOK_UNIX" : (c->tls ? "SWOOLE_HOOK_SSL" : "SWOOLE_HOOK_TCP");
    flag = zend_get_constant_str(cname, strlen(cname));
    if (!flag) {
        /* OpenSwoole 22: OpenSwoole\Runtime::HOOK_* class constants */
        zend_class_constant *cc = zend_hash_str_find_ptr(&ce->constants_table, cname + 7, strlen(cname + 7));
        flag = cc ? &cc->value : NULL;
    }
    if (!flag || Z_TYPE_P(flag) != IS_LONG) return;
    need = Z_LVAL_P(flag);
    {
        swm_exc_park_t st;
        swm_exc_park(&st);
        zend_call_method(NULL, ce, NULL, ZEND_STRL("gethookflags"), &r, 0, NULL, NULL);
        swm_exc_done(&st);
    }
    if (Z_TYPE(r) == IS_LONG && !(Z_LVAL(r) & need)) {
        warned = 1;
        php_error_docref(NULL, E_WARNING,
            "async-mongo is running inside a %s coroutine but the runtime hook for this transport is disabled; "
            "MongoDB I/O will block the whole worker. Call %s\\Runtime::enableCoroutine(%s) or set 'hook_flags' => SWOOLE_HOOK_ALL",
            kind == SWM_RT_OPENSWOOLE ? "OpenSwoole" : "Swoole", kind == SWM_RT_OPENSWOOLE ? "OpenSwoole" : "Swoole",
            kind == SWM_RT_OPENSWOOLE ? "OpenSwoole\\Runtime::HOOK_ALL" : "SWOOLE_HOOK_ALL");
    }
    zval_ptr_dtor(&r);
}

static inline int32_t rd_i32(const char *p)
{
    const uint8_t *b = (const uint8_t *) p;
    return (int32_t) ((uint32_t) b[0] | ((uint32_t) b[1] << 8) | ((uint32_t) b[2] << 16) | ((uint32_t) b[3] << 24));
}
static inline void put_i32(smart_str *s, int32_t v)
{
    uint32_t u = (uint32_t) v;
    char b[4] = {(char) u, (char) (u >> 8), (char) (u >> 16), (char) (u >> 24)};
    smart_str_appendl(s, b, 4);
}
static inline void patch_i32(smart_str *s, size_t at, int32_t v)
{
    uint32_t u = (uint32_t) v;
    char *b = ZSTR_VAL(s->s) + at;
    b[0] = (char) u; b[1] = (char) (u >> 8); b[2] = (char) (u >> 16); b[3] = (char) (u >> 24);
}
static inline size_t sstr_len(smart_str *s) { return s->s ? ZSTR_LEN(s->s) : 0; }

static zval *hfind(zval *arr, const char *key)
{
    if (!arr || Z_TYPE_P(arr) != IS_ARRAY) return NULL;
    return zend_hash_str_find_deref(Z_ARRVAL_P(arr), key, strlen(key));
}

static zend_bool reply_ok(zval *reply)
{
    zval *ok = hfind(reply, "ok");
    if (!ok) return 0;
    if (Z_TYPE_P(ok) == IS_DOUBLE) {
        uint64_t bits;
        memcpy(&bits, &ok->value, sizeof(bits));
        return bits == 0x3ff0000000000000ULL; /* 1.0, compared bitwise (no FPU) */
    }
    if (Z_TYPE_P(ok) == IS_LONG) return Z_LVAL_P(ok) == 1;
    if (Z_TYPE_P(ok) == IS_TRUE) return 1;
    return 0;
}

static zend_long zv_long(zval *v, zend_long def)
{
    if (!v) return def;
    if (Z_TYPE_P(v) == IS_LONG) return Z_LVAL_P(v);
    if (Z_TYPE_P(v) == IS_DOUBLE) return zval_get_long(v);
    return def;
}

static void error_from_reply(swm_error *err, zval *reply)
{
    zval *msg = hfind(reply, "errmsg"), *labels = hfind(reply, "errorLabels");
    swm_error_set(err, SWM_ERR_SERVER, zv_long(hfind(reply, "code"), 0), "%s",
                  msg && Z_TYPE_P(msg) == IS_STRING ? Z_STRVAL_P(msg) : "Command failed");
    ZVAL_COPY(&err->reply, reply);
    if (labels && Z_TYPE_P(labels) == IS_ARRAY) ZVAL_COPY(&err->labels, labels);
}

/* =================================================================== URI */
static zend_string *url_decode(const char *s, size_t len)
{
    zend_string *r = zend_string_init(s, len, 0);
    ZSTR_LEN(r) = php_raw_url_decode(ZSTR_VAL(r), ZSTR_LEN(r));
    ZSTR_VAL(r)[ZSTR_LEN(r)] = '\0';
    return r;
}

/* every '%' must start a %XX escape */
static zend_bool pct_valid(const char *s, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '%') continue;
        if (i + 2 >= len || !isxdigit((unsigned char) s[i + 1]) || !isxdigit((unsigned char) s[i + 2])) return 0;
        i += 2;
    }
    return 1;
}

static zval *opt(swm_client *c, const char *key)
{
    return zend_hash_str_find_deref(Z_ARRVAL(c->options), key, strlen(key));
}

static int opt_bool(swm_client *c, const char *key, int def)
{
    zval *v = opt(c, key);
    if (!v) return def;
    switch (Z_TYPE_P(v)) {
        case IS_TRUE: return 1;
        case IS_FALSE: return 0;
        case IS_LONG: return Z_LVAL_P(v) != 0;
        case IS_STRING:
            if (!strcasecmp(Z_STRVAL_P(v), "true") || !strcmp(Z_STRVAL_P(v), "1") || !strcasecmp(Z_STRVAL_P(v), "yes")) return 1;
            if (!strcasecmp(Z_STRVAL_P(v), "false") || !strcmp(Z_STRVAL_P(v), "0") || !strcasecmp(Z_STRVAL_P(v), "no")) return 0;
            return def;
        default: return def;
    }
}

static zend_long opt_long(swm_client *c, const char *key, zend_long def)
{
    zval *v = opt(c, key);
    if (!v) return def;
    if (Z_TYPE_P(v) == IS_LONG) return Z_LVAL_P(v);
    if (Z_TYPE_P(v) == IS_DOUBLE) return zval_get_long(v);
    if (Z_TYPE_P(v) == IS_STRING) {
        zend_long l;
        if (Z_STRLEN_P(v) && is_numeric_string(Z_STRVAL_P(v), Z_STRLEN_P(v), &l, NULL, 0) == IS_LONG
            && (isdigit((unsigned char) Z_STRVAL_P(v)[0]) || Z_STRVAL_P(v)[0] == '-')) return l;
        return def;
    }
    return def;
}

static zend_string *opt_str(swm_client *c, const char *key)
{
    zval *v = opt(c, key);
    if (!v) return NULL;
    if (Z_TYPE_P(v) == IS_STRING) return Z_STRLEN_P(v) ? zend_string_copy(Z_STR_P(v)) : NULL;
    if (Z_TYPE_P(v) == IS_LONG || Z_TYPE_P(v) == IS_DOUBLE) return zval_get_string(v);
    return NULL;
}

static void parse_tags_string(const char *s, size_t len, zval *out)
{
    const char *p = s, *end = s + len;
    array_init(out);
    while (p < end) {
        const char *comma = memchr(p, ',', end - p), *colon;
        const char *e = comma ? comma : end;
        colon = memchr(p, ':', e - p);
        if (colon) {
            zval v;
            ZVAL_STRINGL(&v, colon + 1, e - colon - 1);
            zend_symtable_str_update(Z_ARRVAL_P(out), p, colon - p, &v);
        }
        p = comma ? comma + 1 : end;
    }
}

static void set_option(swm_client *c, zend_string *key, zval *val)
{
    zend_string *lk = zend_string_tolower(key);
    if (zend_string_equals_literal(lk, "readpreferencetags")) {
        zval *list = zend_hash_find(Z_ARRVAL(c->options), lk);
        zval nl;
        if (!list) {
            array_init(&nl);
            list = zend_hash_update(Z_ARRVAL(c->options), lk, &nl);
        }
        if (Z_TYPE_P(val) == IS_STRING) {
            zval t;
            parse_tags_string(Z_STRVAL_P(val), Z_STRLEN_P(val), &t);
            add_next_index_zval(list, &t);
        } else if (Z_TYPE_P(val) == IS_ARRAY) {
            zval *tv;
            /* either a list of tag sets or a single tag set */
            if (zend_array_is_list(Z_ARRVAL_P(val))) {
                ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(val), tv) {
                    Z_TRY_ADDREF_P(tv);
                    add_next_index_zval(list, tv);
                } ZEND_HASH_FOREACH_END();
            } else {
                Z_TRY_ADDREF_P(val);
                add_next_index_zval(list, val);
            }
        }
    } else {
        Z_TRY_ADDREF_P(val);
        zend_hash_update(Z_ARRVAL(c->options), lk, val);
    }
    zend_string_release(lk);
}

static int parse_query(swm_client *c, const char *q, size_t len)
{
    const char *p = q, *end = q + len;
    while (p < end) {
        const char *amp = p;
        const char *eq;
        while (amp < end && *amp != '&' && *amp != ';') amp++;
        eq = memchr(p, '=', amp - p);
        if (!eq && amp > p) return FAILURE;
        if (eq && eq + 1 == amp) { p = amp + 1; continue; } /* empty value: ignored */
        if (eq) {
            zend_string *k = url_decode(p, eq - p);
            zval v;
            ZVAL_STR(&v, url_decode(eq + 1, amp - eq - 1));
            set_option(c, k, &v);
            zval_ptr_dtor(&v);
            zend_string_release(k);
        }
        p = amp + 1;
    }
    return SUCCESS;
}

static zend_bool g_shutting_down = 0; /* module / request shutdown: no events, no I/O */
static const zend_long state_change_codes[] = {10107, 13435, 13436, 11600, 11602, 189, 91, 10058, 0};
static zend_bool code_in(zend_long code, const zend_long *list)
{
    for (int i = 0; list[i]; i++) if (list[i] == code) return 1;
    return 0;
}

static void pool_clear(swm_client *c, swm_server *s, zend_bool interrupt);
static void pool_ready(swm_client *c, swm_server *s);
static void pool_close(swm_client *c, swm_server *s);
static void check_fork(swm_client *c);
static zend_string *persist_stream_id(swm_client *c, swm_server *s);
static void persist_adopt(swm_client *c, swm_server *s);
static swm_conn *persist_take_monitor(swm_client *c, swm_server *s);

static swm_server *server_new(zend_string *host, int port, zend_bool is_unix)
{
    swm_server *s = ecalloc(1, sizeof(*s));
    s->refcount = 1;
    s->host = zend_string_copy(host);
    s->port = port;
    s->is_unix = is_unix;
    if (is_unix) {
        s->address = zend_string_copy(host);
    } else if (memchr(ZSTR_VAL(host), ':', ZSTR_LEN(host))) {
        s->address = zend_strpprintf(0, "[%s]:%d", ZSTR_VAL(host), port);
    } else {
        s->address = zend_strpprintf(0, "%s:%d", ZSTR_VAL(host), port);
    }
    s->type = SRV_UNKNOWN;
    s->max_bson = 16 * 1024 * 1024;
    s->max_msg = SWM_MAX_MESSAGE;
    s->max_batch = 100000;
    s->session_timeout = -1;
    ZVAL_UNDEF(&s->tags);
    ZVAL_UNDEF(&s->hosts);
    ZVAL_UNDEF(&s->hello);
    return s;
}

static void conn_close(swm_conn *conn);

static void server_addref(swm_server *s) { s->refcount++; }

static void server_release(swm_server *s)
{
    if (--s->refcount > 0) return;
    while (s->idle_count > 0) conn_close(s->idle[--s->idle_count]);
    if (s->monitor) conn_close(s->monitor);
    if (s->rtt_conn) conn_close(s->rtt_conn);
    if (s->idle) efree(s->idle);
    zend_string_release(s->address);
    zend_string_release(s->host);
    if (s->set_name) zend_string_release(s->set_name);
    if (s->error) zend_string_release(s->error);
    zval_ptr_dtor(&s->tags);
    zval_ptr_dtor(&s->hosts);
    zval_ptr_dtor(&s->hello);
    zval_ptr_dtor(&s->tv);
    if (s->svc_gens) { zend_hash_destroy(s->svc_gens); FREE_HASHTABLE(s->svc_gens); }
    efree(s);
}

/* load balanced: the current pool generation of a serviceId (CMAP: one generation per serviceId) */
static uint64_t svc_generation(swm_server *s, zend_string *key)
{
    zval *g;
    if (!key || !s->svc_gens || !(g = zend_hash_find(s->svc_gens, key))) return 0;
    return (uint64_t) Z_LVAL_P(g);
}

/* the connection belongs to an older generation of the pool, or of its serviceId's part of it */
static zend_bool conn_stale(swm_server *s, swm_conn *conn)
{
    return conn->generation != s->generation || conn->svc_generation != svc_generation(s, conn->svc_key);
}

static swm_server *find_server(swm_client *c, zend_string *address)
{
    for (int i = 0; i < c->nservers; i++) {
        if (!c->servers[i]->removed && zend_string_equals_ci(c->servers[i]->address, address)) return c->servers[i];
    }
    return NULL;
}

static int parse_port(const char *p, size_t len, int *port)
{
    long v = 0;
    if (len == 0 || len > 5) return FAILURE;
    for (size_t i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') return FAILURE;
        v = v * 10 + (p[i] - '0');
    }
    if (v < 1 || v > 65535) return FAILURE;
    *port = (int) v;
    return SUCCESS;
}

static int parse_host(const char *h, size_t len, zend_string **host, int *port, zend_bool *is_unix)
{
    zend_string *dec = url_decode(h, len);
    const char *s = ZSTR_VAL(dec);
    size_t l = ZSTR_LEN(dec);
    *port = 27017;
    *is_unix = 0;
    if (l == 0) { zend_string_release(dec); return FAILURE; }
    if (l > 5 && strcmp(s + l - 5, ".sock") == 0 && memchr(s, '/', l)) {
        *is_unix = 1;
        *port = 0;
        *host = dec;
        return SUCCESS;
    }
    if (s[0] == '[') {
        const char *rb = memchr(s, ']', l);
        if (!rb) { zend_string_release(dec); return FAILURE; }
        *host = zend_string_init(s + 1, rb - s - 1, 0);
        if (rb + 1 < s + l) {
            if (rb[1] != ':' || parse_port(rb + 2, s + l - rb - 2, port) == FAILURE) {
                zend_string_release(*host); zend_string_release(dec); return FAILURE;
            }
        }
    } else {
        const char *colon = memchr(s, ':', l);
        if (colon && zend_memrchr(s, ':', l) != colon) { zend_string_release(dec); return FAILURE; } /* "host::port" */
        if (memchr(s, '/', l) || memchr(s, '@', l) || memchr(s, '[', l) || memchr(s, ']', l)) { zend_string_release(dec); return FAILURE; }
        if (colon) {
            if (parse_port(colon + 1, s + l - colon - 1, port) == FAILURE) { zend_string_release(dec); return FAILURE; }
            *host = zend_string_init(s, colon - s, 0);
        } else {
            *host = zend_string_init(s, l, 0);
        }
    }
    zend_string_release(dec);
    if (*port <= 0 || *port > 65535 || ZSTR_LEN(*host) == 0) { zend_string_release(*host); return FAILURE; }
    {
        zend_string *lower = zend_string_tolower(*host);
        zend_string_release(*host);
        *host = lower;
    }
    return SUCCESS;
}

static void add_server(swm_client *c, zend_string *host, int port, zend_bool is_unix)
{
    swm_server *s = server_new(host, port, is_unix);
    if (find_server(c, s->address)) {
        server_release(s);
        return;
    }
    if (c->nservers == c->servers_cap) {
        c->servers_cap = c->servers_cap ? c->servers_cap * 2 : 4;
        c->servers = erealloc(c->servers, sizeof(swm_server *) * c->servers_cap);
    }
    c->servers[c->nservers++] = s;
    if (c->topology_opened && has_sdam(c)) emit_server_event(c, 1, "serveropening", s);
}

static void add_server_address(swm_client *c, const char *addr, size_t len)
{
    zend_string *host;
    int port;
    zend_bool is_unix;
    if (parse_host(addr, len, &host, &port, &is_unix) == SUCCESS) {
        add_server(c, host, port, is_unix);
        zend_string_release(host);
    }
}

static zend_long dns_const(const char *name)
{
    zval *v = zend_get_constant_str(name, strlen(name));
    return v && Z_TYPE_P(v) == IS_LONG ? Z_LVAL_P(v) : 0;
}

/* ---- DNS: initial seedlist discovery (mongodb+srv) and SRV polling for mongos discovery */

/* tests (Manager::__swmStubDns): answers by "SRV <name>" / "TXT <name>", each a list of records shaped like
 * dns_get_record()'s (false: the lookup fails); UNDEF: real DNS */
static zval g_dns_stub;
static int64_t g_srv_min_rescan = 60000000; /* rescanSRVIntervalMS floor (60 s; tests lower it) */

void swm_dns_stub(zval *records, zend_long min_rescan_ms)
{
    zval_ptr_dtor(&g_dns_stub);
    ZVAL_UNDEF(&g_dns_stub);
    if (records && Z_TYPE_P(records) == IS_ARRAY) ZVAL_COPY(&g_dns_stub, records);
    g_srv_min_rescan = min_rescan_ms > 0 ? (int64_t) min_rescan_ms * 1000 : 60000000;
}

/* type: "SRV" or "TXT"; FAILURE: the lookup failed (records: none) */
static int dns_query(const char *type, zend_string *name, zval *records)
{
    ZVAL_UNDEF(records);
    if (Z_TYPE(g_dns_stub) == IS_ARRAY) {
        zend_string *key = zend_strpprintf(0, "%s %s", type, ZSTR_VAL(name));
        zval *v = zend_hash_find(Z_ARRVAL(g_dns_stub), key);
        zend_string_release(key);
        if (v && Z_TYPE_P(v) == IS_ARRAY) { ZVAL_COPY(records, v); return SUCCESS; }
        if (v) return FAILURE;
        array_init(records);
        return SUCCESS;
    }
    {
        zval args[2], ret;
        int rc, er = EG(error_reporting);
        ZVAL_STR_COPY(&args[0], name);
        ZVAL_LONG(&args[1], dns_const(!strcmp(type, "SRV") ? "DNS_SRV" : "DNS_TXT"));
        EG(error_reporting) = 0; /* "A temporary server error occurred", "DNS Query failed": the caller reports */
        rc = swm_call_function("dns_get_record", &ret, 2, args);
        EG(error_reporting) = er;
        zval_ptr_dtor(&args[0]);
        if (rc == FAILURE || Z_TYPE(ret) != IS_ARRAY) { zval_ptr_dtor(&ret); return FAILURE; }
        ZVAL_COPY_VALUE(records, &ret);
        return SUCCESS;
    }
}

/* RFC 3492 Punycode of one label (code points), appended to out */
static int puny_adapt(uint32_t delta, uint32_t numpoints, zend_bool first)
{
    uint32_t k = 0;
    delta = first ? delta / 700 : delta / 2;
    delta += delta / numpoints;
    while (delta > ((36 - 1) * 26) / 2) { delta /= 36 - 1; k += 36; }
    return (int) (k + (36 - 1 + 1) * delta / (delta + 38));
}

static int puny_encode(const uint32_t *cp, size_t n, smart_str *out)
{
    uint32_t nn = 128, delta = 0, bias = 72, h, b = 0;
    for (size_t i = 0; i < n; i++) if (cp[i] < 0x80) { smart_str_appendc(out, (char) cp[i]); b++; }
    h = b;
    if (b > 0) smart_str_appendc(out, '-');
    while (h < n) {
        uint32_t m = UINT32_MAX;
        for (size_t i = 0; i < n; i++) if (cp[i] >= nn && cp[i] < m) m = cp[i];
        if ((uint64_t) (m - nn) * (h + 1) > UINT32_MAX - delta) return FAILURE;
        delta += (m - nn) * (h + 1);
        nn = m;
        for (size_t i = 0; i < n; i++) {
            if (cp[i] < nn && ++delta == 0) return FAILURE;
            if (cp[i] == nn) {
                uint32_t q = delta;
                for (uint32_t k = 36;; k += 36) {
                    uint32_t t = k <= bias ? 1 : k >= bias + 26 ? 26 : k - bias, d;
                    if (q < t) break;
                    d = t + (q - t) % (36 - t);
                    smart_str_appendc(out, (char) (d < 26 ? 'a' + d : '0' + d - 26));
                    q = (q - t) / (36 - t);
                }
                smart_str_appendc(out, (char) (q < 26 ? 'a' + q : '0' + q - 26));
                bias = (uint32_t) puny_adapt(delta, h + 1, h == b);
                delta = 0;
                h++;
            }
        }
        delta++;
        nn++;
    }
    return SUCCESS;
}

/* A-label form of a host name with non-ASCII characters: ext-intl's UTS #46 processing when loaded, else
 * Punycode of each label after the full stop mapping of UTS #46 and lowercasing; NULL: no A-label form */
static zend_string *to_alabel(const char *h, size_t len)
{
    if (zend_hash_str_exists(EG(function_table), ZEND_STRL("idn_to_ascii"))) {
        zval args[3], ret;
        zend_string *r = NULL;
        int er = EG(error_reporting);
        ZVAL_STRINGL(&args[0], h, len);
        ZVAL_LONG(&args[1], dns_const("IDNA_NONTRANSITIONAL_TO_ASCII"));
        ZVAL_LONG(&args[2], dns_const("INTL_IDNA_VARIANT_UTS46"));
        EG(error_reporting) = 0;
        if (swm_call_function("idn_to_ascii", &ret, 3, args) == SUCCESS && Z_TYPE(ret) == IS_STRING) r = zend_string_copy(Z_STR(ret));
        EG(error_reporting) = er;
        zval_ptr_dtor(&args[0]);
        zval_ptr_dtor(&ret);
        return r;
    }
    {
        uint32_t *cp = safe_emalloc(len + 1, sizeof(uint32_t), 0);
        size_t n = 0, i = 0, start = 0;
        smart_str out = {0};
        while (i < len) {
            unsigned char c0 = (unsigned char) h[i];
            uint32_t u;
            int extra;
            if (c0 < 0x80) { u = c0; extra = 0; }
            else if ((c0 & 0xE0) == 0xC0) { u = c0 & 0x1F; extra = 1; }
            else if ((c0 & 0xF0) == 0xE0) { u = c0 & 0x0F; extra = 2; }
            else if ((c0 & 0xF8) == 0xF0) { u = c0 & 0x07; extra = 3; }
            else goto bad;
            if (i + extra >= len + (extra ? 0 : 1)) goto bad;
            for (int k = 1; k <= extra; k++) {
                unsigned char cn = (unsigned char) h[i + k];
                if ((cn & 0xC0) != 0x80) goto bad;
                u = (u << 6) | (cn & 0x3F);
            }
            if ((extra == 1 && u < 0x80) || (extra == 2 && u < 0x800) || (extra == 3 && (u < 0x10000 || u > 0x10FFFF))
                || (u >= 0xD800 && u <= 0xDFFF)) goto bad;
            i += extra + 1;
            if (u == 0x3002 || u == 0xFF0E || u == 0xFF61) u = '.';        /* UTS #46 full stops */
            else if (u >= 0xFF00 && u <= 0xFFEF) goto bad;                 /* full / half width forms: mapped by UTS #46 */
            else if (u >= 'A' && u <= 'Z') u += 32;
            else if (u >= 0xC0 && u <= 0xDE && u != 0xD7) u += 32;
            cp[n++] = u;
        }
        for (size_t j = 0; j <= n; j++) {
            if (j == n || cp[j] == '.') {
                zend_bool ascii = 1;
                for (size_t k = start; k < j; k++) if (cp[k] >= 0x80) ascii = 0;
                if (ascii) {
                    for (size_t k = start; k < j; k++) smart_str_appendc(&out, (char) cp[k]);
                } else {
                    smart_str_appends(&out, "xn--");
                    if (puny_encode(cp + start, j - start, &out) == FAILURE) goto bad;
                }
                if (j < n) smart_str_appendc(&out, '.');
                start = j + 1;
            }
        }
        efree(cp);
        return smart_str_extract(&out);
bad:
        efree(cp);
        smart_str_free(&out);
        return NULL;
    }
}

/* Host names returned by DNS, and the domain name they are checked against: one trailing '.' stripped, A-label
 * form, ASCII lowercase (initial DNS seedlist discovery, "Querying DNS"); NULL: no A-label form */
static zend_string *srv_normalize(const char *h, size_t len)
{
    zend_string *r;
    zend_bool ascii = 1;
    if (len && h[len - 1] == '.') len--;
    for (size_t i = 0; i < len; i++) if ((unsigned char) h[i] >= 0x80) { ascii = 0; break; }
    r = ascii ? zend_string_init(h, len, 0) : to_alabel(h, len);
    if (!r) return NULL;
    r = zend_string_separate(r, 0);
    zend_str_tolower(ZSTR_VAL(r), ZSTR_LEN(r));
    return r;
}

/* every '.' separated label is non-empty and only has ASCII letters, digits, '-' and '_' */
static zend_bool srv_labels_ok(zend_string *h)
{
    size_t l = 0;
    for (size_t i = 0; i < ZSTR_LEN(h); i++) {
        char ch = ZSTR_VAL(h)[i];
        if (ch == '.') { if (!l) return 0; l = 0; }
        else if (isalnum((unsigned char) ch) || ch == '-' || ch == '_') l++;
        else return 0;
    }
    return l > 0;
}

/* srvAllowedHostsSuffix: its normalized form with a leading '.' */
static zend_string *srv_allowed_suffix(zend_string *v, swm_error *err)
{
    static const char *single[] = {"test", "localhost", "invalid", "example", "local", "internal", "corp", "home", "mail", NULL};
    const char *s = ZSTR_VAL(v), *e = s + ZSTR_LEN(v);
    zend_string *n, *r;
    while (s < e && *s == '.') s++;
    while (e > s && e[-1] == '.') e--;
    if (s == e) {
        swm_error_set(err, SWM_ERR_ARG, 0, "srvAllowedHostsSuffix must name a domain");
        return NULL;
    }
    n = srv_normalize(s, e - s);
    if (!n) {
        swm_error_set(err, SWM_ERR_ARG, 0, "srvAllowedHostsSuffix has no A-label (Punycode) form");
        return NULL;
    }
    if (!memchr(ZSTR_VAL(n), '.', ZSTR_LEN(n))) {
        zend_bool ok = 0;
        for (int i = 0; single[i]; i++) if (ZSTR_LEN(n) == strlen(single[i]) && !memcmp(ZSTR_VAL(n), single[i], ZSTR_LEN(n))) ok = 1;
        if (!ok) {
            swm_error_set(err, SWM_ERR_ARG, 0, "srvAllowedHostsSuffix \"%s\" must have at least two labels", ZSTR_VAL(n));
            zend_string_release(n);
            return NULL;
        }
    }
    r = zend_strpprintf(0, ".%s", ZSTR_VAL(n));
    zend_string_release(n);
    return r;
}

/* the verdict of srvHostValidator: 1 valid, 0 not, -1 it threw or returned something else than a bool (err set,
 * the exception kept as its previous one) */
static int srv_validate(swm_client *c, zend_string *host, swm_error *err)
{
    zval arg, ret;
    int r;
    ZVAL_STR_COPY(&arg, host);
    ZVAL_UNDEF(&ret);
    if (call_user_function(NULL, NULL, &c->srv_validator, &ret, 1, &arg) == FAILURE || EG(exception)) {
        swm_error_set(err, SWM_ERR_ARG, 0, "srvHostValidator failed for \"%s\"", ZSTR_VAL(host));
        if (EG(exception)) {
            err->previous = EG(exception);
            GC_ADDREF(err->previous);
            zend_clear_exception();
        }
        r = -1;
    } else if (Z_TYPE(ret) == IS_TRUE || Z_TYPE(ret) == IS_FALSE) {
        r = Z_TYPE(ret) == IS_TRUE;
    } else {
        swm_error_set(err, SWM_ERR_ARG, 0, "srvHostValidator must return a bool, %s returned for \"%s\"", zend_zval_type_name(&ret), ZSTR_VAL(host));
        r = -1;
    }
    zval_ptr_dtor(&arg);
    zval_ptr_dtor(&ret);
    return r;
}

/* One SRV lookup: the verified hosts as "host:port" => [host, port] (deduplicated), and the lowest TTL.
 * strict (initial discovery): an unverified host fails the lookup; else (polling) it is left out. */
static int srv_lookup(swm_client *c, zend_bool strict, zval *hosts, zend_long *min_ttl, swm_error *err)
{
    zval recs, *rec;
    zend_string *name;
    zend_string *svc = opt_str(c, "srvservicename");
    name = zend_strpprintf(0, "_%s._tcp.%s", svc ? ZSTR_VAL(svc) : "mongodb", ZSTR_VAL(c->srv_host));
    if (svc) zend_string_release(svc);
    array_init(hosts);
    *min_ttl = -1;
    if (dns_query("SRV", name, &recs) == FAILURE) {
        swm_error_set(err, SWM_ERR_NETWORK, 0, "Failed to look up SRV record \"%s\": DNS error", ZSTR_VAL(name));
        zend_string_release(name);
        return FAILURE;
    }
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(recs), rec) {
        zval *target = hfind(rec, "target"), *port = hfind(rec, "port"), *ttl = hfind(rec, "ttl");
        zend_string *h;
        int ok;
        if (!target || Z_TYPE_P(target) != IS_STRING) continue;
        h = srv_normalize(Z_STRVAL_P(target), Z_STRLEN_P(target));
        if (!h) {
            ok = 0;
        } else if (Z_TYPE(c->srv_validator) != IS_UNDEF) {
            swm_error verr;
            swm_error_init(&verr);
            ok = srv_validate(c, h, &verr);
            if (ok < 0 && strict) {
                swm_error_clear(err);
                *err = verr;
                zend_string_release(h);
                goto fail;
            }
            swm_error_clear(&verr);
            ok = ok > 0;
        } else {
            size_t sl = ZSTR_LEN(c->srv_suffix);
            ok = srv_labels_ok(h) && ZSTR_LEN(h) > sl
                && !memcmp(ZSTR_VAL(h) + ZSTR_LEN(h) - sl, ZSTR_VAL(c->srv_suffix), sl);
        }
        if (!ok) {
            if (strict) {
                /* a returned name is not shown: it may be anything */
                swm_error_set(err, SWM_ERR_ARG, 0, "SRV record \"%s\" returned a host name %s", ZSTR_VAL(name),
                              Z_TYPE(c->srv_validator) != IS_UNDEF ? "rejected by srvHostValidator"
                              : "that is not a valid host name in the SRV record's domain");
                if (h) zend_string_release(h);
                goto fail;
            }
            if (h) zend_string_release(h);
            continue;
        }
        {
            zend_long p = port ? zval_get_long(port) : 27017;
            zval pair;
            zend_string *key;
            if (p <= 0 || p > 65535) p = 27017;
            key = zend_strpprintf(0, "%s:" ZEND_LONG_FMT, ZSTR_VAL(h), p);
            array_init(&pair);
            add_next_index_str(&pair, h);
            add_next_index_long(&pair, p);
            zend_hash_update(Z_ARRVAL_P(hosts), key, &pair);
            zend_string_release(key);
        }
        if (ttl && Z_TYPE_P(ttl) == IS_LONG && (*min_ttl < 0 || Z_LVAL_P(ttl) < *min_ttl)) *min_ttl = Z_LVAL_P(ttl);
    } ZEND_HASH_FOREACH_END();
    zval_ptr_dtor(&recs);
    if (zend_hash_num_elements(Z_ARRVAL_P(hosts)) == 0) {
        swm_error_set(err, SWM_ERR_NETWORK, 0, "Failed to look up SRV record \"%s\": no records", ZSTR_VAL(name));
        zend_string_release(name);
        return FAILURE;
    }
    zend_string_release(name);
    return SUCCESS;
fail:
    zval_ptr_dtor(&recs);
    zend_string_release(name);
    return FAILURE;
}

/* Fisher-Yates shuffle of a list */
static void shuffle_list(zval *list)
{
    zval *v;
    int n = 0;
    zval *a = safe_emalloc(zend_hash_num_elements(Z_ARRVAL_P(list)) + 1, sizeof(zval), 0);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(list), v) { ZVAL_COPY(&a[n], v); n++; } ZEND_HASH_FOREACH_END();
    for (int i = n - 1; i > 0; i--) {
        int j = (int) php_mt_rand_range(0, i);
        zval t = a[i]; a[i] = a[j]; a[j] = t;
    }
    zend_hash_clean(Z_ARRVAL_P(list));
    for (int i = 0; i < n; i++) add_next_index_zval(list, &a[i]);
    efree(a);
}

static void srv_set_interval(swm_client *c, zend_long ttl)
{
    int64_t iv = ttl > 0 ? (int64_t) ttl * 1000000 : g_srv_min_rescan;
    c->srv_interval = iv < g_srv_min_rescan ? g_srv_min_rescan : iv;
    c->srv_last = swm_now_us();
}

static int resolve_srv(swm_client *c, zend_string *host, swm_error *err)
{
    zval hosts, recs, *rec, *pair;
    zend_long ttl;
    zend_string *suffix = opt_str(c, "srvallowedhostssuffix");
    int ntxt = 0;
    c->srv_host = srv_normalize(ZSTR_VAL(host), ZSTR_LEN(host));
    if (!c->srv_host || !srv_labels_ok(c->srv_host)) {
        if (suffix) zend_string_release(suffix);
        swm_error_set(err, SWM_ERR_ARG, 0, "Invalid URI: the mongodb+srv host name is invalid");
        return FAILURE;
    }
    if (suffix && Z_TYPE(c->srv_validator) != IS_UNDEF) {
        zend_string_release(suffix);
        swm_error_set(err, SWM_ERR_ARG, 0, "srvAllowedHostsSuffix and the \"srvHostValidator\" driver option are mutually exclusive");
        return FAILURE;
    }
    if (suffix) {
        c->srv_suffix = srv_allowed_suffix(suffix, err);
        zend_string_release(suffix);
        if (!c->srv_suffix) return FAILURE;
    } else if (Z_TYPE(c->srv_validator) == IS_UNDEF) {
        /* three or more labels: the domain name is all but the first one; one or two: the whole host name (a
         * returned host then has at least one more label) */
        const char *dot = memchr(ZSTR_VAL(c->srv_host), '.', ZSTR_LEN(c->srv_host));
        zend_bool three = dot && memchr(dot + 1, '.', ZSTR_VAL(c->srv_host) + ZSTR_LEN(c->srv_host) - dot - 1);
        c->srv_suffix = three ? zend_string_init(dot, ZSTR_VAL(c->srv_host) + ZSTR_LEN(c->srv_host) - dot, 0)
                              : zend_strpprintf(0, ".%s", ZSTR_VAL(c->srv_host));
    }
    if (srv_lookup(c, 1, &hosts, &ttl, err) == FAILURE) { zval_ptr_dtor(&hosts); return FAILURE; }

    /* TXT record: default authSource / replicaSet / loadBalanced; the URI and the driver options win */
    if (dns_query("TXT", c->srv_host, &recs) == SUCCESS) {
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(recs), rec) {
            zval *txt = hfind(rec, "txt"), *entries = hfind(rec, "entries"), saved;
            smart_str t = {0};
            const char *p, *e;
            if (entries && Z_TYPE_P(entries) == IS_ARRAY) {
                zval *part;
                ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(entries), part) if (Z_TYPE_P(part) == IS_STRING) smart_str_append(&t, Z_STR_P(part)); ZEND_HASH_FOREACH_END();
            } else if (txt && Z_TYPE_P(txt) == IS_STRING) {
                smart_str_append(&t, Z_STR_P(txt));
            } else {
                continue;
            }
            smart_str_0(&t);
            if (++ntxt > 1) {
                smart_str_free(&t);
                swm_error_set(err, SWM_ERR_ARG, 0, "Invalid TXT record for \"%s\": more than one TXT record", ZSTR_VAL(c->srv_host));
                goto txt_fail;
            }
            p = t.s ? ZSTR_VAL(t.s) : "";
            e = p + (t.s ? ZSTR_LEN(t.s) : 0);
            /* only authSource, replicaSet and loadBalanced, each as key=value */
            for (const char *q = p; q < e;) {
                const char *amp = q, *eq;
                while (amp < e && *amp != '&') amp++;
                eq = memchr(q, '=', amp - q);
                if (!eq || eq == q || eq + 1 == amp
                    || !((eq - q == 10 && !strncasecmp(q, "authSource", 10)) || (eq - q == 10 && !strncasecmp(q, "replicaSet", 10))
                         || (eq - q == 12 && !strncasecmp(q, "loadBalanced", 12)))) {
                    smart_str_free(&t);
                    swm_error_set(err, SWM_ERR_ARG, 0, "Invalid TXT record for \"%s\": only authSource, replicaSet and loadBalanced may be set, as key=value", ZSTR_VAL(c->srv_host));
                    goto txt_fail;
                }
                if (eq - q == 12) {
                    const char *v = eq + 1;
                    size_t vl = amp - v;
                    if (!((vl == 4 && !strncasecmp(v, "true", 4)) || (vl == 5 && !strncasecmp(v, "false", 5)))) {
                        smart_str_free(&t);
                        swm_error_set(err, SWM_ERR_ARG, 0, "Invalid TXT record for \"%s\": loadBalanced must be true or false", ZSTR_VAL(c->srv_host));
                        goto txt_fail;
                    }
                }
                q = amp + 1;
            }
            ZVAL_COPY(&saved, &c->options);
            SEPARATE_ARRAY(&c->options);
            (void) parse_query(c, p, e - p);
            zend_hash_merge(Z_ARRVAL(c->options), Z_ARRVAL(saved), zval_add_ref, 1);
            zval_ptr_dtor(&saved);
            smart_str_free(&t);
        } ZEND_HASH_FOREACH_END();
        zval_ptr_dtor(&recs);
    }

    /* srvMaxHosts: checked after the TXT record */
    {
        zend_long maxh = opt_long(c, "srvmaxhosts", 0);
        zval list;
        int added = 0;
        if (maxh > 0 && opt(c, "replicaset")) {
            zval_ptr_dtor(&hosts);
            swm_error_set(err, SWM_ERR_ARG, 0, "srvMaxHosts cannot be combined with replicaSet");
            return FAILURE;
        }
        if (maxh > 0 && opt_bool(c, "loadbalanced", 0)) {
            zval_ptr_dtor(&hosts);
            swm_error_set(err, SWM_ERR_ARG, 0, "srvMaxHosts cannot be combined with loadBalanced=true");
            return FAILURE;
        }
        array_init(&list);
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(hosts), pair) { Z_ADDREF_P(pair); add_next_index_zval(&list, pair); } ZEND_HASH_FOREACH_END();
        if (maxh > 0 && zend_hash_num_elements(Z_ARRVAL(list)) > (uint32_t) maxh) shuffle_list(&list);
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(list), pair) {
            if (maxh > 0 && added >= maxh) break;
            add_server(c, Z_STR_P(zend_hash_index_find(Z_ARRVAL_P(pair), 0)), (int) Z_LVAL_P(zend_hash_index_find(Z_ARRVAL_P(pair), 1)), 0);
            added++;
        } ZEND_HASH_FOREACH_END();
        zval_ptr_dtor(&list);
    }
    zval_ptr_dtor(&hosts);
    srv_set_interval(c, ttl);
    if (!opt(c, "tls") && !opt(c, "ssl")) {
        zval tv;
        ZVAL_TRUE(&tv);
        zend_hash_str_update(Z_ARRVAL(c->options), ZEND_STRL("tls"), &tv);
    }
    return SUCCESS;
txt_fail:
    zval_ptr_dtor(&recs);
    zval_ptr_dtor(&hosts);
    return FAILURE;
}

/* SRV polling for mongos discovery: before a scan of a Sharded or Unknown topology once rescanSRVIntervalMS has
 * passed. Unverified hosts are left out; a failed lookup changes nothing and retries after heartbeatFrequencyMS. */
static void srv_rescan(swm_client *c)
{
    zval hosts, add, *pair;
    zend_long ttl, maxh = opt_long(c, "srvmaxhosts", 0);
    swm_error err;
    int have = 0;
    if (!c->srv_host || c->load_balanced || c->direct || (c->topo != TOPO_SHARDED && c->topo != TOPO_UNKNOWN)) return;
    if (swm_now_us() - c->srv_last < c->srv_interval) return;
    swm_error_init(&err);
    if (srv_lookup(c, 0, &hosts, &ttl, &err) == FAILURE) {
        zval_ptr_dtor(&hosts);
        swm_error_clear(&err);
        c->srv_interval = c->heartbeat;
        c->srv_last = swm_now_us();
        return;
    }
    /* hosts gone from DNS leave; the others stay as they are */
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        zend_string *key;
        if (s->removed) continue;
        key = zend_strpprintf(0, "%s:%d", ZSTR_VAL(s->host), s->port);
        if (zend_hash_exists(Z_ARRVAL(hosts), key)) { zend_hash_del(Z_ARRVAL(hosts), key); have++; }
        else remove_server(s);
        zend_string_release(key);
    }
    array_init(&add);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(hosts), pair) { Z_ADDREF_P(pair); add_next_index_zval(&add, pair); } ZEND_HASH_FOREACH_END();
    if (maxh > 0) shuffle_list(&add);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(add), pair) {
        if (maxh > 0 && have >= maxh) break;
        add_server(c, Z_STR_P(zend_hash_index_find(Z_ARRVAL_P(pair), 0)), (int) Z_LVAL_P(zend_hash_index_find(Z_ARRVAL_P(pair), 1)), 0);
        have++;
    } ZEND_HASH_FOREACH_END();
    zval_ptr_dtor(&add);
    zval_ptr_dtor(&hosts);
    srv_set_interval(c, ttl);
}

static int parse_read_pref(zval *v, readpref *rp, swm_error *err);

static int interpret_options(swm_client *c, zend_bool srv, swm_error *err)
{
    zend_string *s;
    zend_long l;
    zval *v;

    if (!srv && (opt(c, "srvservicename") || opt(c, "srvmaxhosts") || opt(c, "srvallowedhostssuffix"))) {
        swm_error_set(err, SWM_ERR_ARG, 0, "srvServiceName, srvMaxHosts and srvAllowedHostsSuffix require a mongodb+srv URI");
        return FAILURE;
    }
    c->connect_timeout = opt_long(c, "connecttimeoutms", 10000) * 1000;
    c->socket_timeout = opt_long(c, "sockettimeoutms", 0) * 1000;
    c->sst = opt_long(c, "serverselectiontimeoutms", 30000) * 1000;
    c->heartbeat = opt_long(c, "heartbeatfrequencyms", 10000) * 1000;
    if (c->heartbeat < 500000) c->heartbeat = 500000;
    c->local_threshold = opt_long(c, "localthresholdms", 15) * 1000;
    if ((s = opt_str(c, "servermonitoringmode"))) {
        if (zend_string_equals_literal_ci(s, "auto")) c->monitor_mode = 0;
        else if (zend_string_equals_literal_ci(s, "stream")) c->monitor_mode = 1;
        else if (zend_string_equals_literal_ci(s, "poll")) c->monitor_mode = 2;
        else {
            swm_error_set(err, SWM_ERR_ARG, 0, "serverMonitoringMode must be \"auto\", \"stream\" or \"poll\", got \"%s\"", ZSTR_VAL(s));
            return FAILURE;
        }
    }
    /* maxPoolSize, minPoolSize, maxConnecting, maxIdleTimeMS, waitQueueTimeoutMS: accepted and ignored, like
     * ext-mongodb: a client has one connection per server (pool clients yourself if you need more) */
    c->timeout = opt_long(c, "timeoutms", 0) * 1000;
    c->retry_writes = opt_bool(c, "retrywrites", 1);
    c->retry_reads = opt_bool(c, "retryreads", 1);
    c->max_adaptive_retries = opt_long(c, "maxadaptiveretries", 2);
    if (c->max_adaptive_retries < 0) {
        swm_error_set(err, SWM_ERR_ARG, 0, "maxAdaptiveRetries must be greater than or equal to 0");
        return FAILURE;
    }
    c->overload_retargeting = opt_bool(c, "enableoverloadretargeting", 0);
    c->direct = opt_bool(c, "directconnection", 0);
    c->set_name = opt_str(c, "replicaset");
    c->appname = opt_str(c, "appname");
    c->auth_mechanism = opt_str(c, "authmechanism");
    c->tls = opt_bool(c, "tls", 0) || opt_bool(c, "ssl", 0);

    c->load_balanced = opt_bool(c, "loadbalanced", 0);
    if (c->load_balanced && (c->nseeds > 1 || c->direct || opt(c, "replicaset"))) {
        swm_error_set(err, SWM_ERR_ARG, 0, "loadBalanced=true requires a single host and is incompatible with directConnection and replicaSet");
        return FAILURE;
    }
    if (c->direct && c->nseeds > 1) {
        swm_error_set(err, SWM_ERR_ARG, 0, "directConnection=true requires exactly one host");
        return FAILURE;
    }
    if (c->direct && srv) {
        swm_error_set(err, SWM_ERR_ARG, 0, "directConnection=true is incompatible with mongodb+srv");
        return FAILURE;
    }

    /* credentials */
    if ((s = opt_str(c, "username"))) { if (c->username) zend_string_release(c->username); c->username = s; }
    if ((s = opt_str(c, "password"))) { if (c->password) zend_string_release(c->password); c->password = s; }
    c->auth_source = opt_str(c, "authsource");
    if (!c->auth_source) {
        if (c->auth_mechanism && (zend_string_equals_literal_ci(c->auth_mechanism, "PLAIN")
                                  || zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-X509")
                                  || zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-AWS")
                                  || zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-OIDC")
                                  || zend_string_equals_literal_ci(c->auth_mechanism, "GSSAPI"))) {
            c->auth_source = zend_string_init(ZEND_STRL("$external"), 0);
        } else if (c->default_db) {
            c->auth_source = zend_string_copy(c->default_db);
        } else {
            c->auth_source = zend_string_init(ZEND_STRL("admin"), 0);
        }
    }
    if (c->auth_mechanism) {
        const char *m = ZSTR_VAL(c->auth_mechanism);
        if (strcasecmp(m, "SCRAM-SHA-1") && strcasecmp(m, "SCRAM-SHA-256") && strcasecmp(m, "PLAIN") && strcasecmp(m, "MONGODB-X509")
            && strcasecmp(m, "MONGODB-AWS") && strcasecmp(m, "MONGODB-OIDC") && strcasecmp(m, "GSSAPI")) {
            swm_error_set(err, SWM_ERR_ARG, 0, "Unsupported authMechanism (expected SCRAM-SHA-1, SCRAM-SHA-256, PLAIN, MONGODB-X509, MONGODB-AWS, MONGODB-OIDC or GSSAPI)");
            return FAILURE;
        }
    }

    /* authMechanismProperties: "KEY:VALUE,KEY:VALUE" or array */
    array_init(&c->auth_props);
    if ((v = opt(c, "authmechanismproperties"))) {
        if (Z_TYPE_P(v) == IS_ARRAY) {
            zend_string *k;
            zval *pv;
            ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(v), k, pv) {
                if (k) { Z_TRY_ADDREF_P(pv); zend_hash_update(Z_ARRVAL(c->auth_props), k, pv); }
            } ZEND_HASH_FOREACH_END();
        } else if (Z_TYPE_P(v) == IS_STRING) {
            parse_tags_string(Z_STRVAL_P(v), Z_STRLEN_P(v), &c->auth_props);
        }
    }
#ifndef SWM_HAVE_GSSAPI
    if (c->auth_mechanism && zend_string_equals_literal_ci(c->auth_mechanism, "GSSAPI")) {
        swm_error_set(err, SWM_ERR_ARG, 0, "GSSAPI (Kerberos) support was not compiled in; rebuild async-mongo with --with-async-mongo-gssapi");
        return FAILURE;
    }
#endif
    if (c->auth_mechanism && zend_string_equals_literal_ci(c->auth_mechanism, "GSSAPI") && !c->username) {
        swm_error_set(err, SWM_ERR_ARG, 0, "GSSAPI requires a username (the Kerberos principal)");
        return FAILURE;
    }
    if (c->auth_mechanism && zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-OIDC")) {
        zval *env = hfind(&c->auth_props, "ENVIRONMENT");
        if (c->password) { swm_error_set(err, SWM_ERR_ARG, 0, "MONGODB-OIDC does not accept a password"); return FAILURE; }
        if (!env && Z_TYPE(c->oidc_callback) == IS_UNDEF) {
            swm_error_set(err, SWM_ERR_ARG, 0, "MONGODB-OIDC requires authMechanismProperties ENVIRONMENT or the \"oidcCallback\" driver option");
            return FAILURE;
        }
        if (env && Z_TYPE_P(env) == IS_STRING && (!strcmp(Z_STRVAL_P(env), "azure") || !strcmp(Z_STRVAL_P(env), "gcp")) && !hfind(&c->auth_props, "TOKEN_RESOURCE")) {
            swm_error_set(err, SWM_ERR_ARG, 0, "MONGODB-OIDC ENVIRONMENT:%s requires TOKEN_RESOURCE", Z_STRVAL_P(env));
            return FAILURE;
        }
    }

    /* compression */
    if ((s = opt_str(c, "compressors"))) {
        const char *p = ZSTR_VAL(s), *e = p + ZSTR_LEN(s);
        while (p < e && c->ncompressors < 3) {
            const char *comma = memchr(p, ',', e - p);
            size_t l = (comma ? comma : e) - p;
            int id = 0;
            if (l == 4 && !strncasecmp(p, "zlib", 4)) id = 2;
            else if (l == 4 && !strncasecmp(p, "zstd", 4) && zend_hash_str_exists(EG(function_table), ZEND_STRL("zstd_compress"))) id = 3;
            else if (l == 6 && !strncasecmp(p, "snappy", 6) && zend_hash_str_exists(EG(function_table), ZEND_STRL("snappy_compress"))) id = 1;
            if (id) c->compressors[c->ncompressors++] = id;
            p = comma ? comma + 1 : e;
        }
        zend_string_release(s);
    }
    c->zlib_level = (int) opt_long(c, "zlibcompressionlevel", -1);
    if (c->zlib_level < -1 || c->zlib_level > 9) c->zlib_level = -1;

    /* TLS stream context */
    if (c->tls) {
        zval z;
        c->ctx = php_stream_context_alloc();
        ZVAL_RES(&c->ctx_zv, c->ctx->res);
        Z_ADDREF(c->ctx_zv);
        if ((s = opt_str(c, "tlscafile"))) {
            ZVAL_STR(&z, s); php_stream_context_set_option(c->ctx, "ssl", "cafile", &z); zval_ptr_dtor(&z);
        }
        if ((s = opt_str(c, "tlscertificatekeyfile"))) {
            /* PHP streams read the key from local_cert, Swoole's hooked TLS from local_pk */
            ZVAL_STR(&z, s);
            php_stream_context_set_option(c->ctx, "ssl", "local_cert", &z);
            php_stream_context_set_option(c->ctx, "ssl", "local_pk", &z);
            zval_ptr_dtor(&z);
        }
        if ((s = opt_str(c, "tlscertificatekeyfilepassword"))) {
            ZVAL_STR(&z, s); php_stream_context_set_option(c->ctx, "ssl", "passphrase", &z); zval_ptr_dtor(&z);
        }
        /* Verification is set explicitly: PHP streams verify by default but Swoole's hooked TLS does not */
        ZVAL_TRUE(&z);
        php_stream_context_set_option(c->ctx, "ssl", "verify_peer", &z);
        php_stream_context_set_option(c->ctx, "ssl", "verify_peer_name", &z);
        ZVAL_FALSE(&z);
        php_stream_context_set_option(c->ctx, "ssl", "allow_self_signed", &z);
        if (opt_bool(c, "tlsinsecure", 0) || opt_bool(c, "tlsallowinvalidcertificates", 0)) {
            ZVAL_FALSE(&z);
            php_stream_context_set_option(c->ctx, "ssl", "verify_peer", &z);
            php_stream_context_set_option(c->ctx, "ssl", "verify_peer_name", &z);
            ZVAL_TRUE(&z);
            php_stream_context_set_option(c->ctx, "ssl", "allow_self_signed", &z);
        } else if (opt_bool(c, "tlsallowinvalidhostnames", 0)) {
            ZVAL_FALSE(&z);
            php_stream_context_set_option(c->ctx, "ssl", "verify_peer_name", &z);
        }
    } else {
        ZVAL_UNDEF(&c->ctx_zv);
    }

    /* read preference */
    array_init(&c->read_pref);
    if ((s = opt_str(c, "readpreference"))) {
        readpref rp = {0};
        zval tmp;
        ZVAL_STR(&tmp, s);
        if (parse_read_pref(&tmp, &rp, err) == FAILURE) { zval_ptr_dtor(&tmp); return FAILURE; }
        add_assoc_zval(&c->read_pref, "mode", &tmp);
    } else {
        add_assoc_string(&c->read_pref, "mode", "primary");
    }
    if ((v = opt(c, "readpreferencetags")) && Z_TYPE_P(v) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL_P(v))) {
        Z_ADDREF_P(v);
        add_assoc_zval(&c->read_pref, "tags", v);
    }
    if ((l = opt_long(c, "maxstalenessseconds", -1)) > 0) add_assoc_long(&c->read_pref, "maxStalenessSeconds", l);
    {
        readpref rp = {0};
        if (parse_read_pref(&c->read_pref, &rp, err) == FAILURE) return FAILURE;
    }

    /* write concern */
    ZVAL_UNDEF(&c->write_concern);
    if (opt(c, "w") || opt(c, "journal") || opt(c, "wtimeoutms")) {
        array_init(&c->write_concern);
        if ((v = opt(c, "w"))) {
            if (Z_TYPE_P(v) == IS_STRING && is_numeric_string(Z_STRVAL_P(v), Z_STRLEN_P(v), &l, NULL, 0) == IS_LONG) {
                add_assoc_long(&c->write_concern, "w", l);
            } else {
                Z_TRY_ADDREF_P(v);
                add_assoc_zval(&c->write_concern, "w", v);
            }
        }
        if (opt(c, "journal")) add_assoc_bool(&c->write_concern, "j", opt_bool(c, "journal", 0));
        if ((l = opt_long(c, "wtimeoutms", 0)) > 0) add_assoc_long(&c->write_concern, "wtimeout", l);
    }
    ZVAL_UNDEF(&c->read_concern);
    if ((s = opt_str(c, "readconcernlevel"))) {
        array_init(&c->read_concern);
        add_assoc_str(&c->read_concern, "level", s);
    }
    return SUCCESS;
}

static int parse_uri(swm_client *c, zend_string *uri, zval *uri_options, swm_error *err)
{
    const char *s = ZSTR_VAL(uri), *end = ZSTR_VAL(uri) + ZSTR_LEN(uri), *hostend, *at = NULL, *hp, *q;
    zend_bool srv = 0;

    /* Error messages name the faulty component but never include text from the URI: any part of it may be a
     * credential (connection string spec, "Disclosure of Sensitive Values"). */
#define URI_ERR(msg) do { swm_error_set(err, SWM_ERR_ARG, 0, "Invalid URI: %s", msg); return FAILURE; } while (0)
    if (ZSTR_LEN(uri) >= 10 && strncmp(s, "mongodb://", 10) == 0) {
        s += 10;
    } else if (ZSTR_LEN(uri) >= 14 && strncmp(s, "mongodb+srv://", 14) == 0) {
        s += 14;
        srv = 1;
    } else {
        URI_ERR("expected scheme mongodb:// or mongodb+srv://");
    }
    q = memchr(s, '?', end - s);
    if (!q) q = end;
    /* userinfo ends at the last '@' before the options; it may not contain an unescaped '@', '/' or second ':' */
    for (const char *p = s; p < q; p++) if (*p == '@') at = p;
    if (at) {
        const char *colon = memchr(s, ':', at - s);
        for (const char *p = s; p < at; p++) {
            if (*p == '@' || *p == '/' || *p == '?' || *p == '[' || *p == ']') URI_ERR("the userinfo contains an unescaped delimiter");
        }
        if (colon && memchr(colon + 1, ':', at - colon - 1)) URI_ERR("the password contains an unescaped ':'");
        if (!pct_valid(s, at - s)) URI_ERR("the userinfo contains an invalid percent-escape");
        if ((colon ? colon : at) == s) URI_ERR("the username is empty");
        c->username = url_decode(s, (colon ? colon : at) - s);
        if (colon) c->password = url_decode(colon + 1, at - colon - 1);
        hp = at + 1;
    } else {
        hp = s;
    }
    hostend = hp;
    while (hostend < q && *hostend != '/') hostend++;
    if (hostend < q) {
        /* auth database: may not contain / \ space " $ (after decoding) */
        const char *db = hostend + 1;
        if (q > db) {
            if (!pct_valid(db, q - db)) URI_ERR("the auth database contains an invalid percent-escape");
            c->default_db = url_decode(db, q - db);
            if (strpbrk(ZSTR_VAL(c->default_db), "/\\ \"$") || memchr(ZSTR_VAL(c->default_db), 0, ZSTR_LEN(c->default_db))) {
                URI_ERR("the auth database contains an invalid character");
            }
        }
    }
    if (q < end && parse_query(c, q + 1, end - q - 1) == FAILURE) URI_ERR("an option is missing its '=' sign");
    if (uri_options) {
        zend_string *k;
        zval *v;
        ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(uri_options), k, v) {
            if (k) set_option(c, k, v);
        } ZEND_HASH_FOREACH_END();
    }

    /* hosts */
    if (srv) {
        zend_string *host;
        int port;
        zend_bool is_unix;
        if (memchr(hp, ',', hostend - hp) || memchr(hp, ':', hostend - hp)) {
            swm_error_set(err, SWM_ERR_ARG, 0, "mongodb+srv URI must contain exactly one host and no port");
            return FAILURE;
        }
        if (parse_host(hp, hostend - hp, &host, &port, &is_unix) == FAILURE) URI_ERR("the host identifier is invalid");
        if (resolve_srv(c, host, err) == FAILURE) { zend_string_release(host); return FAILURE; }
        zend_string_release(host);
        c->nseeds = c->nservers;
    } else {
        const char *p = hp;
        int n = 0;
        if (hp == hostend) URI_ERR("no host identifier");
        while (p <= hostend) {
            const char *comma = memchr(p, ',', hostend - p);
            const char *e = comma ? comma : hostend;
            zend_string *host;
            int port;
            zend_bool is_unix;
            n++;
            if (parse_host(p, e - p, &host, &port, &is_unix) == FAILURE) {
                swm_error_set(err, SWM_ERR_ARG, 0, "Invalid URI: host identifier #%d is invalid", n);
                return FAILURE;
            }
            add_server(c, host, port, is_unix);
            zend_string_release(host);
            c->nseeds++;
            if (!comma) break;
            p = comma + 1;
        }
    }
    if (c->nservers == 0) {
        swm_error_set(err, SWM_ERR_ARG, 0, "URI must contain at least one host");
        return FAILURE;
    }
    if (interpret_options(c, srv, err) == FAILURE) return FAILURE;
    /* SDAM: the initial topology type (Single for directConnection, ReplicaSetNoPrimary with a replica set name) */
    c->topo = c->load_balanced ? TOPO_LOAD_BALANCED : c->direct ? TOPO_SINGLE : c->set_name ? TOPO_RS_NO_PRIMARY : TOPO_UNKNOWN;
    return SUCCESS;
#undef URI_ERR
}

/* ============================================================ read prefs */
static int parse_read_pref(zval *v, readpref *rp, swm_error *err)
{
    zval *mode = NULL;
    rp->mode = RP_PRIMARY;
    rp->tags = NULL;
    rp->max_staleness = -1;
    if (!v || Z_TYPE_P(v) == IS_NULL) return SUCCESS;
    if (Z_TYPE_P(v) == IS_OBJECT && Z_OBJCE_P(v) == swm_ce_ReadPreference) {
        zval *t = OBJ_PROP_NUM(Z_OBJ_P(v), 1);
        mode = OBJ_PROP_NUM(Z_OBJ_P(v), 0);
        if (Z_TYPE_P(t) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL_P(t))) rp->tags = t;
        rp->max_staleness = Z_TYPE_P(OBJ_PROP_NUM(Z_OBJ_P(v), 2)) == IS_LONG ? Z_LVAL_P(OBJ_PROP_NUM(Z_OBJ_P(v), 2)) : -1;
    } else if (Z_TYPE_P(v) == IS_STRING) {
        mode = v;
    } else if (Z_TYPE_P(v) == IS_ARRAY) {
        zval *t;
        mode = hfind(v, "mode");
        t = hfind(v, "tags");
        if (t && Z_TYPE_P(t) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL_P(t))) rp->tags = t;
        rp->max_staleness = zv_long(hfind(v, "maxStalenessSeconds"), -1);
    } else {
        swm_error_set(err, SWM_ERR_ARG, 0, "readPreference must be a string or an array");
        return FAILURE;
    }
    if (mode) {
        int found = 0;
        if (Z_TYPE_P(mode) != IS_STRING) {
            swm_error_set(err, SWM_ERR_ARG, 0, "readPreference mode must be a string");
            return FAILURE;
        }
        for (int i = 0; i < 5; i++) {
            if (strcasecmp(Z_STRVAL_P(mode), rp_names[i]) == 0) { rp->mode = (rp_mode) i; found = 1; break; }
        }
        if (!found) {
            swm_error_set(err, SWM_ERR_ARG, 0, "Invalid readPreference mode (expected primary, primaryPreferred, secondary, secondaryPreferred or nearest)");
            return FAILURE;
        }
    }
    if (rp->mode == RP_PRIMARY && (rp->tags || rp->max_staleness > 0)) {
        swm_error_set(err, SWM_ERR_ARG, 0, "Primary read preference mode conflicts with tags or maxStalenessSeconds");
        return FAILURE;
    }
    return SUCCESS;
}

static void read_pref_doc(readpref *rp, zval *out)
{
    array_init(out);
    add_assoc_string(out, "mode", rp_names[rp->mode]);
    if (rp->tags) {
        Z_ADDREF_P(rp->tags);
        add_assoc_zval(out, "tags", rp->tags);
    }
    if (rp->max_staleness > 0) add_assoc_long(out, "maxStalenessSeconds", rp->max_staleness);
}

/* ===================================================== wire protocol I/O */
static int32_t next_request_id(void)
{
    static int32_t id = 0;
    if (++id <= 0) id = 1;
    return id;
}

static php_socket_t conn_fd(swm_conn *conn)
{
    php_socket_t fd = -1;
    if (!conn->stream || php_stream_cast(conn->stream, PHP_STREAM_AS_SOCKETD, (void **) &fd, 0) != SUCCESS) return -1;
    return fd;
}

/* A connection inherited through fork() shares its socket with the parent: point the child's descriptor at
 * /dev/null first, so closing it (TLS close_notify included) cannot reach the peer. */
static void conn_abandon_fd(swm_conn *conn)
{
    php_socket_t fd = conn_fd(conn);
    if (fd >= 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) { (void) dup2(devnull, fd); close(devnull); }
    }
}

static void conn_close(swm_conn *conn)
{
    if (conn->abandon && conn->stream) conn_abandon_fd(conn);
    if (conn->stream) {
        if (conn->persist_id) php_stream_pclose(conn->stream); else php_stream_close(conn->stream);
        conn->stream = NULL;
    }
    if (conn->persist_id) zend_string_release(conn->persist_id);
    if (conn->server) server_release(conn->server);
    zval_ptr_dtor(&conn->service_id);
    if (conn->svc_key) zend_string_release(conn->svc_key);
    efree(conn);
}

/* Swoole / OpenSwoole hook a socket when it is opened: one opened outside their coroutines is a plain blocking
 * socket (it would stall the whole worker inside a coroutine), and a hooked one cannot be used outside them. Such a
 * connection is closed instead of reused. The other runtimes switch any socket's mode on use. */
static zend_bool conn_fits_runtime(swm_conn *conn)
{
    int now = swm_rt_current();
    zend_bool hooked = conn->rt_kind == SWM_RT_SWOOLE || conn->rt_kind == SWM_RT_OPENSWOOLE;
    return hooked == (now == SWM_RT_SWOOLE || now == SWM_RT_OPENSWOOLE);
}

static void io_error(swm_conn *conn, const char *what, swm_error *err)
{
    zval meta;
    zend_bool timed_out = 0;
    conn->broken = 1;
    array_init(&meta);
    if (php_stream_set_option(conn->stream, PHP_STREAM_OPTION_META_DATA_API, 0, &meta) == PHP_STREAM_OPTION_RETURN_OK) {
        zval *t = hfind(&meta, "timed_out");
        timed_out = t && Z_TYPE_P(t) == IS_TRUE;
    }
    zval_ptr_dtor(&meta);
    /* hooked streams (Swoole) report the timeout only in the stream metadata, and their timer can fire a little
     * before our deadline: remember it so a timeoutMS deadline is reported as such */
    if (timed_out) conn->timed_out = 1;
    if (conn->interrupted) {
        /* the pool was cleared with interruptInUseConnections (the server monitor timed out): retryable */
        swm_error_set(err, SWM_ERR_NETWORK, 0, "Connection to %s interrupted due to server monitor timeout", ZSTR_VAL(conn->server->address));
        err->flags |= SWM_ERRF_POOL_CLEARED | SWM_ERRF_SOCKET;
    } else if (conn->timed_out) {
        swm_error_set(err, SWM_ERR_TIMEOUT, 0, "Socket timed out while %s %s", what, ZSTR_VAL(conn->server->address));
    } else {
        swm_error_set(err, SWM_ERR_NETWORK, 0, "Connection to %s closed while %s", ZSTR_VAL(conn->server->address), what);
        err->flags |= SWM_ERRF_SOCKET;
    }
}

/* Read / write timeout: PHP's socket timeout for blocking and hooked streams, conn->io_timeout for the event loop
 * runtimes (non blocking streams). us <= 0: no timeout. */
static void conn_set_timeout(swm_conn *conn, int64_t us)
{
    struct timeval tv;
    /* at least 1 ms: the coroutine runtimes keep timeouts in milliseconds, a smaller one could become "no timeout" */
    if (us > 0 && us < 1000) us = 1000;
    if (us > 0) { tv.tv_sec = (time_t) (us / 1000000); tv.tv_usec = (suseconds_t) (us % 1000000); }
    else { tv.tv_sec = -1; tv.tv_usec = 0; }
    php_stream_set_option(conn->stream, PHP_STREAM_OPTION_READ_TIMEOUT, 0, &tv);
    conn->io_timeout = us > 0 ? us : 0;
}

static int write_all(swm_conn *conn, const char *buf, size_t len, swm_error *err)
{
    while (len > 0) {
        ssize_t n = swm_io_write(conn->stream, &conn->nonblock, buf, len, conn->io_timeout);
        if (n <= 0) { conn->timed_out = n == -2; io_error(conn, "writing to", err); return FAILURE; }
        buf += n;
        len -= (size_t) n;
    }
    return SUCCESS;
}

static int read_all(swm_conn *conn, char *buf, size_t len, swm_error *err)
{
    while (len > 0) {
        ssize_t n = swm_io_read(conn->stream, &conn->nonblock, buf, len, conn->io_timeout);
        if (n <= 0) { conn->timed_out = n == -2; io_error(conn, "reading from", err); return FAILURE; }
        buf += n;
        len -= (size_t) n;
    }
    return SUCCESS;
}

static zend_bool compressible(zval *cmd)
{
    static const char *never[] = {"hello", "ismaster", "saslstart", "saslcontinue", "getnonce", "authenticate",
                                  "createuser", "updateuser", "copydbsaslstart", "copydbgetnonce", "copydb", NULL};
    zend_string *k = NULL;
    zend_ulong idx;
    zval *v;
    ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(cmd), idx, k, v) { (void) idx; (void) v; break; } ZEND_HASH_FOREACH_END();
    if (!k) return 0;
    for (int i = 0; never[i]; i++) if (strcasecmp(ZSTR_VAL(k), never[i]) == 0) return 0;
    return 1;
}

/* Puts OP_MSG document sequences ({id: [docs]}) back into the command document (array) as plain arrays */
static void fold_sequences(zval *cmd, zval *sequences)
{
    zend_string *id;
    zval *docs, *d;
    ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(sequences), id, docs) {
        zval list;
        if (!id || Z_TYPE_P(docs) != IS_ARRAY) continue;
        array_init(&list);
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(docs), d) {
            zval item;
            ZVAL_DEREF(d);
            if (Z_TYPE_P(d) == IS_STRING) swm_new_document_raw(&item, swm_ce_Document, Z_STRVAL_P(d), Z_STRLEN_P(d));
            else ZVAL_COPY(&item, d);
            add_next_index_zval(&list, &item);
        } ZEND_HASH_FOREACH_END();
        zend_hash_update(Z_ARRVAL_P(cmd), id, &list);
    } ZEND_HASH_FOREACH_END();
}

static int encode_sequences(smart_str *body, zval *sequences, swm_error *err)
{
    zend_string *id;
    zval *docs, *d;
    ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(sequences), id, docs) {
        size_t start;
        if (!id || Z_TYPE_P(docs) != IS_ARRAY) {
            swm_error_set(err, SWM_ERR_ARG, 0, "sequences must map an identifier to a list of documents");
            return FAILURE;
        }
        smart_str_appendc(body, 1);
        start = sstr_len(body);
        put_i32(body, 0);
        smart_str_append(body, id);
        smart_str_appendc(body, '\0');
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(docs), d) {
            ZVAL_DEREF(d);
            if (Z_TYPE_P(d) == IS_STRING) {
                if (Z_STRLEN_P(d) < 5 || (size_t) rd_i32(Z_STRVAL_P(d)) != Z_STRLEN_P(d)) {
                    swm_error_set(err, SWM_ERR_BSON, 0, "Pre-encoded document in sequence \"%s\" is not valid BSON", ZSTR_VAL(id));
                    return FAILURE;
                }
                smart_str_append(body, Z_STR_P(d));
            } else if (swm_bson_encode(body, d, err) == FAILURE) {
                return FAILURE;
            }
        } ZEND_HASH_FOREACH_END();
        patch_i32(body, start, (int32_t) (sstr_len(body) - start));
    } ZEND_HASH_FOREACH_END();
    return SUCCESS;
}

/* Sends cmd (an array we own; "$db" is added) and reads the reply document. */
static int monitor_await(swm_client *c, swm_conn *conn, swm_error *err);

static int conn_command(swm_client *c, swm_conn *conn, const char *db, zval *cmd, zval *sequences,
                        zval *reply, zend_string **raw, zend_bool allow_compress, swm_error *err)
{
    smart_str body = {0}, msg = {0};
    int32_t req_id = next_request_id(), mlen, opcode;
    char hdr[16];
    zend_string *payload = NULL;
    const char *p;
    size_t plen, pos, end;
    uint32_t flags;
    zval doc;

    zend_bool more_to_come = conn->more_to_come_next;
    int64_t deadline = conn->deadline;
    conn->more_to_come_next = 0;
    conn->deadline = 0;
    ZVAL_UNDEF(reply);
    add_assoc_string(cmd, "$db", (char *) db);
    put_i32(&body, more_to_come ? 2 : 0);
    smart_str_appendc(&body, 0);
    if (swm_bson_encode(&body, cmd, err) == FAILURE) { smart_str_free(&body); return FAILURE; }
    if (sequences && Z_TYPE_P(sequences) == IS_ARRAY && encode_sequences(&body, sequences, err) == FAILURE) {
        smart_str_free(&body);
        return FAILURE;
    }
    if (sstr_len(&body) + 16 > (size_t) conn->server->max_msg) {
        swm_error_set(err, SWM_ERR_ARG, 0, "Message size %zu exceeds maxMessageSizeBytes %ld",
                      sstr_len(&body) + 16, (long) conn->server->max_msg);
        smart_str_free(&body);
        return FAILURE;
    }
    if (allow_compress && conn->compressor && compressible(cmd)) {
        zend_string *cz = NULL;
        if (conn->compressor == 2) {
            uLongf clen = compressBound((uLong) ZSTR_LEN(body.s));
            cz = zend_string_alloc(clen, 0);
            if (compress2((Bytef *) ZSTR_VAL(cz), &clen, (Bytef *) ZSTR_VAL(body.s), (uLong) ZSTR_LEN(body.s), c->zlib_level) != Z_OK) {
                zend_string_efree(cz);
                cz = NULL;
            } else {
                ZSTR_LEN(cz) = clen;
            }
        } else {
            zval a, r;
            ZVAL_STR_COPY(&a, body.s);
            if (swm_call_function(conn->compressor == 3 ? "zstd_compress" : "snappy_compress", &r, 1, &a) == SUCCESS && Z_TYPE(r) == IS_STRING) {
                cz = Z_STR(r);
            } else {
                zval_ptr_dtor(&r);
            }
            zval_ptr_dtor(&a);
        }
        if (!cz) {
            smart_str_free(&body);
            swm_error_set(err, SWM_ERR_PROTOCOL, 0, "Message compression failed");
            return FAILURE;
        }
        put_i32(&msg, (int32_t) (16 + 9 + ZSTR_LEN(cz)));
        put_i32(&msg, req_id);
        put_i32(&msg, 0);
        put_i32(&msg, OP_COMPRESSED);
        put_i32(&msg, OP_MSG);
        put_i32(&msg, (int32_t) ZSTR_LEN(body.s));
        smart_str_appendc(&msg, (char) conn->compressor);
        smart_str_append(&msg, cz);
        zend_string_release(cz);
    } else {
        put_i32(&msg, (int32_t) (16 + ZSTR_LEN(body.s)));
        put_i32(&msg, req_id);
        put_i32(&msg, 0);
        put_i32(&msg, OP_MSG);
        smart_str_append(&msg, body.s);
    }
    smart_str_free(&body);

    if (deadline) {
        int64_t rem = deadline - swm_now_us();
        if (rem <= 0) {
            smart_str_free(&msg);
            swm_error_set(err, SWM_ERR_SERVER, 50, "Operation exceeded the timeoutMS limit");
            return FAILURE;
        }
        conn_set_timeout(conn, rem);
    }
    if (write_all(conn, ZSTR_VAL(msg.s), ZSTR_LEN(msg.s), err) == FAILURE) { smart_str_free(&msg); return FAILURE; }
    smart_str_free(&msg);
    if (more_to_come) {
        /* OP_MSG moreToCome: the server sends no reply (w:0) */
        array_init(reply);
        add_assoc_long(reply, "ok", 1);
        return SUCCESS;
    }

    if (conn->awaiting && monitor_await(c, conn, err) == FAILURE) return FAILURE;
    if (read_all(conn, hdr, 16, err) == FAILURE) {
        if (deadline && (conn->timed_out || swm_now_us() >= deadline)) swm_error_set(err, SWM_ERR_SERVER, 50, "Operation exceeded the timeoutMS limit");
        return FAILURE;
    }
    mlen = rd_i32(hdr);
    opcode = rd_i32(hdr + 12);
    if (mlen < 21 || mlen > SWM_MAX_REPLY || rd_i32(hdr + 8) != req_id) {
        conn->broken = 1;
        swm_error_set(err, SWM_ERR_PROTOCOL, 0, "Invalid reply header from %s", ZSTR_VAL(conn->server->address));
        return FAILURE;
    }
    payload = zend_string_alloc((size_t) mlen - 16, 0);
    if (read_all(conn, ZSTR_VAL(payload), (size_t) mlen - 16, err) == FAILURE) {
        zend_string_release(payload);
        if (deadline && (conn->timed_out || swm_now_us() >= deadline)) swm_error_set(err, SWM_ERR_SERVER, 50, "Operation exceeded the timeoutMS limit");
        return FAILURE;
    }
    if (opcode == OP_COMPRESSED) {
        int32_t orig, usize;
        uint8_t cid;
        zend_string *u;
        if (ZSTR_LEN(payload) < 9) goto proto;
        orig = rd_i32(ZSTR_VAL(payload));
        usize = rd_i32(ZSTR_VAL(payload) + 4);
        cid = (uint8_t) ZSTR_VAL(payload)[8];
        if (usize < 5 || usize > SWM_MAX_REPLY) goto proto;
        u = zend_string_alloc((size_t) usize, 0);
        if (cid == 2) {
            uLongf dl = (uLongf) usize;
            if (uncompress((Bytef *) ZSTR_VAL(u), &dl, (Bytef *) ZSTR_VAL(payload) + 9, (uLong) ZSTR_LEN(payload) - 9) != Z_OK
                || dl != (uLongf) usize) {
                zend_string_release(u);
                goto proto;
            }
        } else if (cid == 0 && ZSTR_LEN(payload) - 9 == (size_t) usize) {
            memcpy(ZSTR_VAL(u), ZSTR_VAL(payload) + 9, usize);
        } else if (cid == 1 || cid == 3) {
            zval a, r;
            int ok = 0;
            ZVAL_STRINGL(&a, ZSTR_VAL(payload) + 9, ZSTR_LEN(payload) - 9);
            if (swm_call_function(cid == 3 ? "zstd_uncompress" : "snappy_uncompress", &r, 1, &a) == SUCCESS
                && Z_TYPE(r) == IS_STRING && Z_STRLEN(r) == (size_t) usize) {
                memcpy(ZSTR_VAL(u), Z_STRVAL(r), usize);
                ok = 1;
            }
            zval_ptr_dtor(&r);
            zval_ptr_dtor(&a);
            if (!ok) { zend_string_release(u); goto proto; }
        } else {
            zend_string_release(u);
            goto proto;
        }
        zend_string_release(payload);
        payload = u;
        opcode = orig;
    }
    if (opcode != OP_MSG) goto proto;
    p = ZSTR_VAL(payload);
    plen = ZSTR_LEN(payload);
    flags = (uint32_t) rd_i32(p);
    end = plen - ((flags & 1) ? 4 : 0);
    pos = 4;
    ZVAL_UNDEF(&doc);
    while (pos < end) {
        uint8_t kind = (uint8_t) p[pos++];
        if (kind == 0) {
            size_t used;
            if (Z_TYPE(doc) != IS_UNDEF) zval_ptr_dtor(&doc);
            if (swm_bson_decode_one(p + pos, end - pos, &used, &doc, err) == FAILURE) {
                conn->broken = 1;
                zend_string_release(payload);
                return FAILURE;
            }
            if (raw) {
                if (*raw) zend_string_release(*raw);
                *raw = zend_string_init(p + pos, used, 0);
            }
            pos += used;
        } else if (kind == 1) {
            int32_t sz;
            if (end - pos < 4) break;
            sz = rd_i32(p + pos);
            if (sz < 4 || (size_t) sz > end - pos) break;
            pos += (size_t) sz;
        } else {
            break;
        }
    }
    zend_string_release(payload);
    if (Z_TYPE(doc) == IS_UNDEF) {
        conn->broken = 1;
        swm_error_set(err, SWM_ERR_PROTOCOL, 0, "Reply from %s contains no document", ZSTR_VAL(conn->server->address));
        return FAILURE;
    }
    ZVAL_COPY_VALUE(reply, &doc);
    if (deadline) conn_set_timeout(conn, c->socket_timeout);
    return SUCCESS;
proto:
    zend_string_release(payload);
    conn->broken = 1;
    swm_error_set(err, SWM_ERR_PROTOCOL, 0, "Malformed reply from %s", ZSTR_VAL(conn->server->address));
    return FAILURE;
}

/* ======================================================= authentication */
static zend_string *call_str(const char *fn, int argc, zval *args)
{
    zval r;
    if (swm_call_function(fn, &r, argc, args) == FAILURE || Z_TYPE(r) != IS_STRING) {
        zval_ptr_dtor(&r);
        return NULL;
    }
    return Z_STR(r);
}

static zend_string *hmac(const char *alg, zend_string *key, const char *data, size_t dlen)
{
    zval a[4];
    zend_string *r;
    ZVAL_STRING(&a[0], alg);
    ZVAL_STRINGL(&a[1], data, dlen);
    ZVAL_STR_COPY(&a[2], key);
    ZVAL_TRUE(&a[3]);
    r = call_str("hash_hmac", 4, a);
    zval_ptr_dtor(&a[0]); zval_ptr_dtor(&a[1]); zval_ptr_dtor(&a[2]);
    return r;
}

static zend_string *hash_raw(const char *alg, zend_string *data)
{
    zval a[3];
    zend_string *r;
    ZVAL_STRING(&a[0], alg);
    ZVAL_STR_COPY(&a[1], data);
    ZVAL_TRUE(&a[2]);
    r = call_str("hash", 3, a);
    zval_ptr_dtor(&a[0]); zval_ptr_dtor(&a[1]);
    return r;
}

static zend_string *sasl_name(zend_string *u)
{
    smart_str s = {0};
    for (size_t i = 0; i < ZSTR_LEN(u); i++) {
        char ch = ZSTR_VAL(u)[i];
        if (ch == '=') smart_str_appendl(&s, "=3D", 3);
        else if (ch == ',') smart_str_appendl(&s, "=2C", 3);
        else smart_str_appendc(&s, ch);
    }
    smart_str_0(&s);
    return s.s ? s.s : ZSTR_EMPTY_ALLOC();
}

static zend_string *payload_of(zval *reply)
{
    zval *p = hfind(reply, "payload");
    zend_string *d;
    if (!p) return NULL;
    d = swm_binary_data(p);
    return d;
}

static const char *scram_field(zend_string *msg, char name, size_t *len)
{
    const char *p = ZSTR_VAL(msg), *end = p + ZSTR_LEN(msg);
    while (p < end) {
        const char *comma = memchr(p, ',', end - p);
        const char *e = comma ? comma : end;
        if (e - p >= 2 && p[0] == name && p[1] == '=') {
            *len = (size_t) (e - p - 2);
            return p + 2;
        }
        p = comma ? comma + 1 : end;
    }
    return NULL;
}

static int sasl_command(swm_client *c, swm_conn *conn, zval *cmd, zval *reply, swm_error *err)
{
    if (conn_command(c, conn, ZSTR_VAL(c->auth_source), cmd, NULL, reply, NULL, 0, err) == FAILURE) return FAILURE;
    if (!reply_ok(reply)) {
        zval *m = hfind(reply, "errmsg");
        swm_error_set(err, SWM_ERR_AUTH, zv_long(hfind(reply, "code"), 0), "Authentication failed: %s",
                      m && Z_TYPE_P(m) == IS_STRING ? Z_STRVAL_P(m) : "unknown error");
        zval_ptr_dtor(reply);
        ZVAL_UNDEF(reply);
        return FAILURE;
    }
    return SUCCESS;
}

static zend_string *saslprep(zend_string *in, swm_error *err);

static int auth_scram(swm_client *c, swm_conn *conn, zend_bool sha256, swm_error *err)
{
    const char *alg = sha256 ? "sha256" : "sha1";
    const char *mech = sha256 ? "SCRAM-SHA-256" : "SCRAM-SHA-1";
    uint8_t nb[24];
    zend_string *nonce, *uname, *first_bare, *server_first = NULL, *password = NULL, *salt = NULL;
    zend_string *salted = NULL, *client_key = NULL, *stored = NULL, *client_sig = NULL, *server_key = NULL, *server_sig = NULL;
    zend_string *auth_msg = NULL, *without_proof = NULL, *proof_b64 = NULL, *final_msg = NULL, *expected = NULL;
    zval cmd, reply, payload, conv, opts;
    const char *r, *s, *i;
    size_t rl, sl, il;
    long iters;
    int rc = FAILURE;

    ZVAL_UNDEF(&reply);
    ZVAL_UNDEF(&conv);
    php_random_bytes_silent(nb, sizeof(nb));
    nonce = php_base64_encode(nb, sizeof(nb));
    uname = sasl_name(c->username);
    first_bare = zend_strpprintf(0, "n=%s,r=%s", ZSTR_VAL(uname), ZSTR_VAL(nonce));

    array_init(&cmd);
    add_assoc_long(&cmd, "saslStart", 1);
    add_assoc_string(&cmd, "mechanism", (char *) mech);
    {
        zend_string *first = zend_strpprintf(0, "n,,%s", ZSTR_VAL(first_bare));
        swm_new_binary(&payload, ZSTR_VAL(first), ZSTR_LEN(first), 0);
        zend_string_release(first);
    }
    add_assoc_zval(&cmd, "payload", &payload);
    add_assoc_long(&cmd, "autoAuthorize", 1);
    array_init(&opts);
    add_assoc_bool(&opts, "skipEmptyExchange", 1);
    add_assoc_zval(&cmd, "options", &opts);
    rc = sasl_command(c, conn, &cmd, &reply, err);
    zval_ptr_dtor(&cmd);
    if (rc == FAILURE) goto done;
    rc = FAILURE;

    {
        zend_string *pl = payload_of(&reply);
        zval *cid = hfind(&reply, "conversationId");
        if (!pl || !cid) { swm_error_set(err, SWM_ERR_AUTH, 0, "Invalid SCRAM server response"); goto done; }
        server_first = zend_string_copy(pl);
        ZVAL_COPY(&conv, cid);
    }
    r = scram_field(server_first, 'r', &rl);
    s = scram_field(server_first, 's', &sl);
    i = scram_field(server_first, 'i', &il);
    if (!r || !s || !i || rl < ZSTR_LEN(nonce) || strncmp(r, ZSTR_VAL(nonce), ZSTR_LEN(nonce)) != 0) {
        swm_error_set(err, SWM_ERR_AUTH, 0, "Invalid SCRAM server nonce");
        goto done;
    }
    iters = strtol(i, NULL, 10);
    if (iters < 4096) { swm_error_set(err, SWM_ERR_AUTH, 0, "SCRAM iteration count too low"); goto done; }

    if (sha256) {
        password = saslprep(c->password, err);
        if (!password) goto done;
    } else {
        zval a;
        ZVAL_STR(&a, zend_strpprintf(0, "%s:mongo:%s", ZSTR_VAL(c->username), ZSTR_VAL(c->password)));
        password = call_str("md5", 1, &a);
        zval_ptr_dtor(&a);
        if (!password) goto done;
    }
    salt = php_base64_decode((unsigned char *) s, sl);
    if (!salt) { swm_error_set(err, SWM_ERR_AUTH, 0, "Invalid SCRAM salt"); goto done; }

    {
        zend_string *key = zend_strpprintf(0, "%s|%s|%ld|%s|%.*s", mech, ZSTR_VAL(c->username), iters, ZSTR_VAL(password), (int) sl, s);
        if (c->scram_key && zend_string_equals(c->scram_key, key)) {
            salted = zend_string_copy(c->scram_salted);
            zend_string_release(key);
        } else {
            zval a[6];
            ZVAL_STRING(&a[0], alg);
            ZVAL_STR_COPY(&a[1], password);
            ZVAL_STR_COPY(&a[2], salt);
            ZVAL_LONG(&a[3], iters);
            ZVAL_LONG(&a[4], 0);
            ZVAL_TRUE(&a[5]);
            salted = call_str("hash_pbkdf2", 6, a);
            zval_ptr_dtor(&a[0]); zval_ptr_dtor(&a[1]); zval_ptr_dtor(&a[2]);
            if (!salted) { zend_string_release(key); goto done; }
            if (c->scram_key) zend_string_release(c->scram_key);
            if (c->scram_salted) zend_string_release(c->scram_salted);
            c->scram_key = key;
            c->scram_salted = zend_string_copy(salted);
        }
    }
    client_key = hmac(alg, salted, ZEND_STRL("Client Key"));
    if (!client_key) goto done;
    stored = hash_raw(alg, client_key);
    without_proof = zend_strpprintf(0, "c=biws,r=%.*s", (int) rl, r);
    auth_msg = zend_strpprintf(0, "%s,%s,%s", ZSTR_VAL(first_bare), ZSTR_VAL(server_first), ZSTR_VAL(without_proof));
    client_sig = hmac(alg, stored, ZSTR_VAL(auth_msg), ZSTR_LEN(auth_msg));
    if (!stored || !client_sig) goto done;
    {
        zend_string *proof = zend_string_alloc(ZSTR_LEN(client_key), 0);
        for (size_t k = 0; k < ZSTR_LEN(client_key); k++) ZSTR_VAL(proof)[k] = ZSTR_VAL(client_key)[k] ^ ZSTR_VAL(client_sig)[k];
        ZSTR_VAL(proof)[ZSTR_LEN(proof)] = '\0';
        proof_b64 = php_base64_encode((unsigned char *) ZSTR_VAL(proof), ZSTR_LEN(proof));
        zend_string_release(proof);
    }
    final_msg = zend_strpprintf(0, "%s,p=%s", ZSTR_VAL(without_proof), ZSTR_VAL(proof_b64));
    server_key = hmac(alg, salted, ZEND_STRL("Server Key"));
    if (!server_key) goto done;
    server_sig = hmac(alg, server_key, ZSTR_VAL(auth_msg), ZSTR_LEN(auth_msg));
    if (!server_sig) goto done;
    expected = php_base64_encode((unsigned char *) ZSTR_VAL(server_sig), ZSTR_LEN(server_sig));

    zval_ptr_dtor(&reply);
    array_init(&cmd);
    add_assoc_long(&cmd, "saslContinue", 1);
    Z_TRY_ADDREF(conv);
    add_assoc_zval(&cmd, "conversationId", &conv);
    swm_new_binary(&payload, ZSTR_VAL(final_msg), ZSTR_LEN(final_msg), 0);
    add_assoc_zval(&cmd, "payload", &payload);
    rc = sasl_command(c, conn, &cmd, &reply, err);
    zval_ptr_dtor(&cmd);
    if (rc == FAILURE) goto done;
    rc = FAILURE;
    {
        zend_string *pl = payload_of(&reply);
        const char *v;
        size_t vl;
        if (!pl) { swm_error_set(err, SWM_ERR_AUTH, 0, "Invalid SCRAM final message"); goto done; }
        if ((v = scram_field(pl, 'e', &vl))) {
            swm_error_set(err, SWM_ERR_AUTH, 0, "Authentication failed: %.*s", (int) vl, v);
            goto done;
        }
        v = scram_field(pl, 'v', &vl);
        if (!v || vl != ZSTR_LEN(expected) || memcmp(v, ZSTR_VAL(expected), vl) != 0) {
            swm_error_set(err, SWM_ERR_AUTH, 0, "Server signature verification failed");
            goto done;
        }
    }
    {
        int guard = 0;
        while (!zend_is_true(hfind(&reply, "done") ? hfind(&reply, "done") : &EG(uninitialized_zval)) && guard++ < 5) {
            zval_ptr_dtor(&reply);
            array_init(&cmd);
            add_assoc_long(&cmd, "saslContinue", 1);
            Z_TRY_ADDREF(conv);
            add_assoc_zval(&cmd, "conversationId", &conv);
            swm_new_binary(&payload, "", 0, 0);
            add_assoc_zval(&cmd, "payload", &payload);
            rc = sasl_command(c, conn, &cmd, &reply, err);
            zval_ptr_dtor(&cmd);
            if (rc == FAILURE) goto done;
            rc = FAILURE;
        }
    }
    rc = SUCCESS;
done:
    zval_ptr_dtor(&reply);
    zval_ptr_dtor(&conv);
    zend_string_release(nonce);
    zend_string_release(uname);
    zend_string_release(first_bare);
#define REL(x) if (x) zend_string_release(x)
    REL(server_first); REL(password); REL(salt); REL(salted); REL(client_key); REL(stored); REL(client_sig);
    REL(server_key); REL(server_sig); REL(auth_msg); REL(without_proof); REL(proof_b64); REL(final_msg); REL(expected);
#undef REL
    return rc;
}

/* ------------------------------------------------------------- SASLprep */
static int utf8_next(const unsigned char *s, size_t len, size_t *i, uint32_t *cp)
{
    unsigned char b = s[*i];
    int n;
    if (b < 0x80) { *cp = b; n = 1; }
    else if ((b & 0xE0) == 0xC0) { *cp = b & 0x1F; n = 2; }
    else if ((b & 0xF0) == 0xE0) { *cp = b & 0x0F; n = 3; }
    else if ((b & 0xF8) == 0xF0) { *cp = b & 0x07; n = 4; }
    else return FAILURE;
    if (*i + n > len) return FAILURE;
    for (int k = 1; k < n; k++) {
        if ((s[*i + k] & 0xC0) != 0x80) return FAILURE;
        *cp = (*cp << 6) | (s[*i + k] & 0x3F);
    }
    *i += n;
    return SUCCESS;
}

static void utf8_put(smart_str *o, uint32_t cp)
{
    if (cp < 0x80) smart_str_appendc(o, (char) cp);
    else if (cp < 0x800) { smart_str_appendc(o, (char) (0xC0 | (cp >> 6))); smart_str_appendc(o, (char) (0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { smart_str_appendc(o, (char) (0xE0 | (cp >> 12))); smart_str_appendc(o, (char) (0x80 | ((cp >> 6) & 0x3F))); smart_str_appendc(o, (char) (0x80 | (cp & 0x3F))); }
    else { smart_str_appendc(o, (char) (0xF0 | (cp >> 18))); smart_str_appendc(o, (char) (0x80 | ((cp >> 12) & 0x3F))); smart_str_appendc(o, (char) (0x80 | ((cp >> 6) & 0x3F))); smart_str_appendc(o, (char) (0x80 | (cp & 0x3F))); }
}

static zend_bool saslprep_prohibited(uint32_t cp)
{
    return cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F) || (cp >= 0xE000 && cp <= 0xF8FF)
        || (cp >= 0xF0000 && cp <= 0xFFFFD) || (cp >= 0x100000 && cp <= 0x10FFFD) || (cp >= 0xFDD0 && cp <= 0xFDEF)
        || (cp & 0xFFFE) == 0xFFFE || (cp >= 0xD800 && cp <= 0xDFFF) || (cp >= 0xFFF9 && cp <= 0xFFFD)
        || (cp >= 0x2FF0 && cp <= 0x2FFB) || cp == 0x340 || cp == 0x341 || (cp >= 0x200E && cp <= 0x200F)
        || (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x206A && cp <= 0x206F) || cp == 0xE0001 || (cp >= 0xE0020 && cp <= 0xE007F);
}

/* RFC 4013 SASLprep (mapping, NFKC via ext/intl when available, prohibited output) */
static zend_string *saslprep(zend_string *in, swm_error *err)
{
    const unsigned char *p = (const unsigned char *) ZSTR_VAL(in);
    size_t len = ZSTR_LEN(in), i = 0;
    zend_bool ascii = 1;
    smart_str o = {0};
    zend_string *mapped, *norm = NULL;
    for (size_t k = 0; k < len; k++) if (p[k] >= 0x80) { ascii = 0; break; }
    if (ascii) {
        for (size_t k = 0; k < len; k++) {
            if (p[k] < 0x20 || p[k] == 0x7F) { swm_error_set(err, SWM_ERR_AUTH, 0, "Password contains prohibited characters (SASLprep)"); return NULL; }
        }
        return zend_string_copy(in);
    }
    while (i < len) {
        uint32_t cp;
        if (utf8_next(p, len, &i, &cp) == FAILURE) { smart_str_free(&o); swm_error_set(err, SWM_ERR_AUTH, 0, "Password is not valid UTF-8"); return NULL; }
        if (cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000) cp = 0x20;
        else if (cp == 0xAD || cp == 0x34F || cp == 0x1806 || (cp >= 0x180B && cp <= 0x180D) || (cp >= 0x200B && cp <= 0x200D)
                 || cp == 0x2060 || (cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0xFEFF) continue;
        utf8_put(&o, cp);
    }
    smart_str_0(&o);
    mapped = o.s ? o.s : ZSTR_EMPTY_ALLOC();
    if (zend_hash_str_exists(EG(function_table), ZEND_STRL("normalizer_normalize"))) {
        zval a[2], r;
        zend_string *cn = zend_string_init(ZEND_STRL("Normalizer::FORM_KC"), 0);
        zval *form = zend_get_constant_ex(cn, NULL, 0);
        zend_string_release(cn);
        ZVAL_STR_COPY(&a[0], mapped);
        ZVAL_LONG(&a[1], form && Z_TYPE_P(form) == IS_LONG ? Z_LVAL_P(form) : 5);
        if (swm_call_function("normalizer_normalize", &r, 2, a) == SUCCESS && Z_TYPE(r) == IS_STRING) norm = Z_STR(r);
        else zval_ptr_dtor(&r);
        zval_ptr_dtor(&a[0]);
    }
    if (norm) { zend_string_release(mapped); mapped = norm; }
    p = (const unsigned char *) ZSTR_VAL(mapped);
    len = ZSTR_LEN(mapped);
    i = 0;
    while (i < len) {
        uint32_t cp;
        if (utf8_next(p, len, &i, &cp) == FAILURE || saslprep_prohibited(cp)) {
            zend_string_release(mapped);
            swm_error_set(err, SWM_ERR_AUTH, 0, "Password contains prohibited characters (SASLprep)");
            return NULL;
        }
    }
    return mapped;
}

/* -------------------------------------------------------- HTTP / JSON helpers */
/* Blocking-looking but coroutine friendly when Swoole hooks streams (HOOK_TCP/SSL/FILE). */
static zend_string *http_request(const char *method, const char *url, const char *headers, const char *body, swm_error *err)
{
    zval opts, http, ctx, args[3], r;
    zend_string *res = NULL;
    array_init(&opts);
    array_init(&http);
    add_assoc_string(&http, "method", (char *) method);
    if (headers) add_assoc_string(&http, "header", (char *) headers);
    if (body) add_assoc_string(&http, "content", (char *) body);
    add_assoc_long(&http, "timeout", 10);
    add_assoc_bool(&http, "ignore_errors", 1);
    add_assoc_zval(&opts, "http", &http);
    if (swm_call_function("stream_context_create", &ctx, 1, &opts) == FAILURE) {
        zval_ptr_dtor(&opts);
        swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to create HTTP context");
        return NULL;
    }
    ZVAL_STRING(&args[0], url);
    ZVAL_FALSE(&args[1]);
    ZVAL_COPY_VALUE(&args[2], &ctx);
    {
        int saved = EG(error_reporting);
        EG(error_reporting) = 0;
        if (swm_call_function("file_get_contents", &r, 3, args) == SUCCESS && Z_TYPE(r) == IS_STRING) {
            res = zend_string_copy(Z_STR(r));
        }
        EG(error_reporting) = saved;
    }
    zval_ptr_dtor(&r);
    zval_ptr_dtor(&args[0]);
    zval_ptr_dtor(&ctx);
    zval_ptr_dtor(&opts);
    if (!res) swm_error_set(err, SWM_ERR_AUTH, 0, "HTTP request to %s failed", url);
    return res;
}

static int json_decode_assoc(zend_string *s, zval *out)
{
    if (php_json_decode_ex(out, ZSTR_VAL(s), ZSTR_LEN(s), PHP_JSON_OBJECT_AS_ARRAY, 64) == FAILURE || Z_TYPE_P(out) != IS_ARRAY) {
        zval_ptr_dtor(out);
        ZVAL_UNDEF(out);
        return FAILURE;
    }
    return SUCCESS;
}

static zend_string *read_file(const char *path)
{
    zval a, r;
    zend_string *res = NULL;
    ZVAL_STRING(&a, path);
    {
        int saved = EG(error_reporting);
        EG(error_reporting) = 0;
        if (swm_call_function("file_get_contents", &r, 1, &a) == SUCCESS && Z_TYPE(r) == IS_STRING) res = zend_string_copy(Z_STR(r));
        EG(error_reporting) = saved;
    }
    zval_ptr_dtor(&r);
    zval_ptr_dtor(&a);
    if (res) {
        while (ZSTR_LEN(res) && (ZSTR_VAL(res)[ZSTR_LEN(res) - 1] == '\n' || ZSTR_VAL(res)[ZSTR_LEN(res) - 1] == '\r' || ZSTR_VAL(res)[ZSTR_LEN(res) - 1] == ' ')) {
            ZSTR_LEN(res)--;
        }
        ZSTR_VAL(res)[ZSTR_LEN(res)] = '\0';
    }
    return res;
}

static int64_t parse_iso_expiration(const char *s)
{
    int y, mo, d, h, mi, sec;
    struct tm tmv;
    if (!s || sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = y - 1900; tmv.tm_mon = mo - 1; tmv.tm_mday = d; tmv.tm_hour = h; tmv.tm_min = mi; tmv.tm_sec = sec;
    return (int64_t) timegm(&tmv) * 1000000;
}

static zend_string *hex_lower(zend_string *bin)
{
    static const char hx[] = "0123456789abcdef";
    zend_string *o = zend_string_alloc(ZSTR_LEN(bin) * 2, 0);
    for (size_t i = 0; i < ZSTR_LEN(bin); i++) {
        ZSTR_VAL(o)[i * 2] = hx[(unsigned char) ZSTR_VAL(bin)[i] >> 4];
        ZSTR_VAL(o)[i * 2 + 1] = hx[(unsigned char) ZSTR_VAL(bin)[i] & 15];
    }
    ZSTR_VAL(o)[ZSTR_LEN(o)] = '\0';
    return o;
}

static int bson_payload_cmd(swm_client *c, swm_conn *conn, zval *cmd_base, zval *payload_doc, zval *reply, swm_error *err)
{
    smart_str b = {0};
    zval bin;
    int rc;
    if (swm_bson_encode(&b, payload_doc, err) == FAILURE) { smart_str_free(&b); return FAILURE; }
    swm_new_binary(&bin, ZSTR_VAL(b.s), ZSTR_LEN(b.s), 0);
    smart_str_free(&b);
    add_assoc_zval(cmd_base, "payload", &bin);
    rc = sasl_command(c, conn, cmd_base, reply, err);
    return rc;
}

/* ----------------------------------------------------------- MONGODB-AWS */
static int aws_credentials(swm_client *c, zend_string **key, zend_string **secret, zend_string **token, swm_error *err)
{
    const char *ek = getenv("AWS_ACCESS_KEY_ID"), *es = getenv("AWS_SECRET_ACCESS_KEY");
    zval *pt;
    *key = *secret = *token = NULL;
    if (c->username) {
        if (!c->password) { swm_error_set(err, SWM_ERR_AUTH, 0, "MONGODB-AWS requires a secret access key"); return FAILURE; }
        *key = zend_string_copy(c->username);
        *secret = zend_string_copy(c->password);
        if ((pt = hfind(&c->auth_props, "AWS_SESSION_TOKEN")) && Z_TYPE_P(pt) == IS_STRING) *token = zend_string_copy(Z_STR_P(pt));
        return SUCCESS;
    }
    if (ek && es && *ek && *es) {
        const char *et = getenv("AWS_SESSION_TOKEN");
        *key = zend_string_init(ek, strlen(ek), 0);
        *secret = zend_string_init(es, strlen(es), 0);
        if (et && *et) *token = zend_string_init(et, strlen(et), 0);
        return SUCCESS;
    }
    if (c->aws_key && swm_now_us() < c->aws_expire - 300000000) {
        *key = zend_string_copy(c->aws_key);
        *secret = zend_string_copy(c->aws_secret);
        if (c->aws_token) *token = zend_string_copy(c->aws_token);
        return SUCCESS;
    }
    {
        zend_string *resp = NULL;
        zval j, *creds = NULL;
        const char *kf = "AccessKeyId", *sf = "SecretAccessKey", *tf = "Token";
        const char *wif = getenv("AWS_WEB_IDENTITY_TOKEN_FILE"), *role = getenv("AWS_ROLE_ARN"), *rel = getenv("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI");
        ZVAL_UNDEF(&j);
        if (wif && role && *wif && *role) {
            zend_string *jwt = read_file(wif), *ejwt, *erole, *url;
            const char *sess = getenv("AWS_ROLE_SESSION_NAME");
            if (!jwt) { swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to read AWS_WEB_IDENTITY_TOKEN_FILE"); return FAILURE; }
            ejwt = php_url_encode(ZSTR_VAL(jwt), ZSTR_LEN(jwt));
            erole = php_url_encode(role, strlen(role));
            url = zend_strpprintf(0, "https://sts.amazonaws.com/?Action=AssumeRoleWithWebIdentity&RoleSessionName=%s&RoleArn=%s&WebIdentityToken=%s&Version=2011-06-15",
                                  sess && *sess ? sess : "async-mongo", ZSTR_VAL(erole), ZSTR_VAL(ejwt));
            resp = http_request("GET", ZSTR_VAL(url), "Accept: application/json\r\n", NULL, err);
            zend_string_release(url); zend_string_release(ejwt); zend_string_release(erole); zend_string_release(jwt);
            if (resp && json_decode_assoc(resp, &j) == SUCCESS) {
                creds = hfind(hfind(hfind(&j, "AssumeRoleWithWebIdentityResponse"), "AssumeRoleWithWebIdentityResult"), "Credentials");
                tf = "SessionToken";
            }
        } else if (rel && *rel) {
            zend_string *url = zend_strpprintf(0, "http://169.254.170.2%s", rel);
            resp = http_request("GET", ZSTR_VAL(url), NULL, NULL, err);
            zend_string_release(url);
            if (resp && json_decode_assoc(resp, &j) == SUCCESS) creds = &j;
        } else {
            zend_string *tok = http_request("PUT", "http://169.254.169.254/latest/api/token", "X-aws-ec2-metadata-token-ttl-seconds: 30\r\n", "", err);
            if (tok) {
                zend_string *hdr = zend_strpprintf(0, "X-aws-ec2-metadata-token: %s\r\n", ZSTR_VAL(tok));
                zend_string *rolename = http_request("GET", "http://169.254.169.254/latest/meta-data/iam/security-credentials/", ZSTR_VAL(hdr), NULL, err);
                if (rolename) {
                    zend_string *url = zend_strpprintf(0, "http://169.254.169.254/latest/meta-data/iam/security-credentials/%s", ZSTR_VAL(rolename));
                    resp = http_request("GET", ZSTR_VAL(url), ZSTR_VAL(hdr), NULL, err);
                    zend_string_release(url);
                    zend_string_release(rolename);
                    if (resp && json_decode_assoc(resp, &j) == SUCCESS) creds = &j;
                }
                zend_string_release(hdr);
                zend_string_release(tok);
            }
        }
        if (resp) zend_string_release(resp);
        if (!creds || !hfind(creds, kf) || !hfind(creds, sf)) {
            zval_ptr_dtor(&j);
            if (!err->msg) swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to obtain AWS credentials");
            else swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to obtain AWS credentials: %s", ZSTR_VAL(err->msg));
            return FAILURE;
        }
        swm_error_clear(err);
        *key = zval_get_string(hfind(creds, kf));
        *secret = zval_get_string(hfind(creds, sf));
        if (hfind(creds, tf)) *token = zval_get_string(hfind(creds, tf));
#define REPL(f, v) do { if (c->f) zend_string_release(c->f); c->f = (v) ? zend_string_copy(v) : NULL; } while (0)
        REPL(aws_key, *key); REPL(aws_secret, *secret); REPL(aws_token, *token);
#undef REPL
        c->aws_expire = hfind(creds, "Expiration") && Z_TYPE_P(hfind(creds, "Expiration")) == IS_STRING
            ? parse_iso_expiration(Z_STRVAL_P(hfind(creds, "Expiration"))) : swm_now_us() + 3600000000LL;
        zval_ptr_dtor(&j);
        return SUCCESS;
    }
}

static int auth_aws(swm_client *c, swm_conn *conn, swm_error *err)
{
    zend_string *key, *secret, *token, *server_nonce = NULL, *host = NULL;
    zval cmd, reply, pdoc, nonce, *pl, sdoc, *v;
    uint8_t nb[32];
    int rc = FAILURE;
    if (aws_credentials(c, &key, &secret, &token, err) == FAILURE) return FAILURE;
    ZVAL_UNDEF(&sdoc);
    php_random_bytes_silent(nb, sizeof(nb));
    array_init(&cmd);
    add_assoc_long(&cmd, "saslStart", 1);
    add_assoc_string(&cmd, "mechanism", "MONGODB-AWS");
    array_init(&pdoc);
    swm_new_binary(&nonce, (char *) nb, 32, 0);
    add_assoc_zval(&pdoc, "r", &nonce);
    add_assoc_long(&pdoc, "p", 110);
    rc = bson_payload_cmd(c, conn, &cmd, &pdoc, &reply, err);
    zval_ptr_dtor(&cmd);
    zval_ptr_dtor(&pdoc);
    if (rc == FAILURE) goto out;
    rc = FAILURE;
    pl = hfind(&reply, "payload");
    if (!pl || !swm_binary_data(pl) || swm_bson_decode(ZSTR_VAL(swm_binary_data(pl)), ZSTR_LEN(swm_binary_data(pl)), &sdoc, err) == FAILURE) {
        swm_error_set(err, SWM_ERR_AUTH, 0, "Invalid MONGODB-AWS server payload");
        zval_ptr_dtor(&reply);
        goto out;
    }
    if (!(v = hfind(&sdoc, "s")) || !swm_binary_data(v) || ZSTR_LEN(swm_binary_data(v)) != 64
        || memcmp(ZSTR_VAL(swm_binary_data(v)), nb, 32) != 0 || !(v = hfind(&sdoc, "h")) || Z_TYPE_P(v) != IS_STRING
        || Z_STRLEN_P(v) == 0 || Z_STRLEN_P(v) > 255 || strstr(Z_STRVAL_P(v), "..")) {
        swm_error_set(err, SWM_ERR_AUTH, 0, "Invalid MONGODB-AWS server nonce or host");
        zval_ptr_dtor(&reply);
        goto out;
    }
    server_nonce = zend_string_copy(swm_binary_data(hfind(&sdoc, "s")));
    host = zend_string_copy(Z_STR_P(hfind(&sdoc, "h")));
    {
        static const char *body = "Action=GetCallerIdentity&Version=2011-06-15";
        char amzdate[17], date[9], region[64];
        time_t now = time(NULL);
        struct tm g;
        zend_string *nonce_b64 = php_base64_encode((unsigned char *) ZSTR_VAL(server_nonce), ZSTR_LEN(server_nonce));
        zend_string *body_hash, *body_hex, *canon, *canon_hash, *canon_hex, *sts, *k1, *k2, *k3, *k4, *sig, *sig_hex, *authz, *sk;
        zend_string *b = zend_string_init(body, strlen(body), 0);
        const char *signed_headers = token ? "content-length;content-type;host;x-amz-date;x-amz-security-token;x-mongodb-gs2-cb-flag;x-mongodb-server-nonce"
                                           : "content-length;content-type;host;x-amz-date;x-mongodb-gs2-cb-flag;x-mongodb-server-nonce";
        zval cdoc;
        gmtime_r(&now, &g);
        strftime(amzdate, sizeof(amzdate), "%Y%m%dT%H%M%SZ", &g);
        strftime(date, sizeof(date), "%Y%m%d", &g);
        if (zend_string_equals_literal(host, "sts.amazonaws.com") || !memchr(ZSTR_VAL(host), '.', ZSTR_LEN(host))) {
            strcpy(region, "us-east-1");
        } else {
            const char *d1 = memchr(ZSTR_VAL(host), '.', ZSTR_LEN(host));
            const char *d2 = memchr(d1 + 1, '.', ZSTR_VAL(host) + ZSTR_LEN(host) - d1 - 1);
            size_t rl = (d2 ? d2 : ZSTR_VAL(host) + ZSTR_LEN(host)) - d1 - 1;
            if (rl >= sizeof(region)) rl = sizeof(region) - 1;
            memcpy(region, d1 + 1, rl);
            region[rl] = 0;
        }
        body_hash = hash_raw("sha256", b);
        body_hex = hex_lower(body_hash);
        if (token) {
            canon = zend_strpprintf(0, "POST\n/\n\ncontent-length:%zu\ncontent-type:application/x-www-form-urlencoded\nhost:%s\nx-amz-date:%s\nx-amz-security-token:%s\nx-mongodb-gs2-cb-flag:n\nx-mongodb-server-nonce:%s\n\n%s\n%s",
                                    strlen(body), ZSTR_VAL(host), amzdate, ZSTR_VAL(token), ZSTR_VAL(nonce_b64), signed_headers, ZSTR_VAL(body_hex));
        } else {
            canon = zend_strpprintf(0, "POST\n/\n\ncontent-length:%zu\ncontent-type:application/x-www-form-urlencoded\nhost:%s\nx-amz-date:%s\nx-mongodb-gs2-cb-flag:n\nx-mongodb-server-nonce:%s\n\n%s\n%s",
                                    strlen(body), ZSTR_VAL(host), amzdate, ZSTR_VAL(nonce_b64), signed_headers, ZSTR_VAL(body_hex));
        }
        canon_hash = hash_raw("sha256", canon);
        canon_hex = hex_lower(canon_hash);
        sts = zend_strpprintf(0, "AWS4-HMAC-SHA256\n%s\n%s/%s/sts/aws4_request\n%s", amzdate, date, region, ZSTR_VAL(canon_hex));
        sk = zend_strpprintf(0, "AWS4%s", ZSTR_VAL(secret));
        k1 = hmac("sha256", sk, date, strlen(date));
        k2 = hmac("sha256", k1, region, strlen(region));
        k3 = hmac("sha256", k2, "sts", 3);
        k4 = hmac("sha256", k3, "aws4_request", 12);
        sig = hmac("sha256", k4, ZSTR_VAL(sts), ZSTR_LEN(sts));
        sig_hex = hex_lower(sig);
        authz = zend_strpprintf(0, "AWS4-HMAC-SHA256 Credential=%s/%s/%s/sts/aws4_request, SignedHeaders=%s, Signature=%s",
                                ZSTR_VAL(key), date, region, signed_headers, ZSTR_VAL(sig_hex));
        array_init(&cmd);
        add_assoc_long(&cmd, "saslContinue", 1);
        if ((v = hfind(&reply, "conversationId"))) { Z_TRY_ADDREF_P(v); add_assoc_zval(&cmd, "conversationId", v); }
        array_init(&cdoc);
        add_assoc_str(&cdoc, "a", authz);
        add_assoc_string(&cdoc, "d", amzdate);
        if (token) add_assoc_str(&cdoc, "t", zend_string_copy(token));
        zval_ptr_dtor(&reply);
        rc = bson_payload_cmd(c, conn, &cmd, &cdoc, &reply, err);
        if (rc == SUCCESS) zval_ptr_dtor(&reply);
        zval_ptr_dtor(&cmd);
        zval_ptr_dtor(&cdoc);
#define REL2(x) zend_string_release(x)
        REL2(nonce_b64); REL2(b); REL2(body_hash); REL2(body_hex); REL2(canon); REL2(canon_hash); REL2(canon_hex); REL2(sts);
        REL2(sk); REL2(k1); REL2(k2); REL2(k3); REL2(k4); REL2(sig); REL2(sig_hex);
#undef REL2
    }
out:
    zval_ptr_dtor(&sdoc);
    if (server_nonce) zend_string_release(server_nonce);
    if (host) zend_string_release(host);
    zend_string_release(key);
    zend_string_release(secret);
    if (token) zend_string_release(token);
    return rc;
}

/* ---------------------------------------------------------- MONGODB-OIDC */
static zend_string *oidc_fetch_token(swm_client *c, swm_error *err)
{
    zval *env = hfind(&c->auth_props, "ENVIRONMENT"), *res = hfind(&c->auth_props, "TOKEN_RESOURCE");
    if (Z_TYPE(c->oidc_callback) != IS_UNDEF) {
        zval params, r, *tok;
        zend_string *t = NULL;
        array_init(&params);
        add_assoc_long(&params, "version", 1);
        add_assoc_long(&params, "timeoutMS", 60000);
        if (c->username) add_assoc_str(&params, "username", zend_string_copy(c->username));
        if (call_user_function(NULL, NULL, &c->oidc_callback, &r, 1, &params) == SUCCESS && !EG(exception)) {
            if (Z_TYPE(r) == IS_STRING) t = zend_string_copy(Z_STR(r));
            else if ((tok = hfind(&r, "accessToken")) && Z_TYPE_P(tok) == IS_STRING) t = zend_string_copy(Z_STR_P(tok));
        }
        zval_ptr_dtor(&r);
        zval_ptr_dtor(&params);
        if (!t && !EG(exception)) swm_error_set(err, SWM_ERR_AUTH, 0, "oidcCallback must return ['accessToken' => string]");
        return t;
    }
    if (!env || Z_TYPE_P(env) != IS_STRING) { swm_error_set(err, SWM_ERR_AUTH, 0, "MONGODB-OIDC has no token source"); return NULL; }
    if (!strcmp(Z_STRVAL_P(env), "test")) {
        const char *f = getenv("OIDC_TOKEN_FILE");
        zend_string *t = f ? read_file(f) : NULL;
        if (!t) swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to read OIDC_TOKEN_FILE");
        return t;
    }
    if (!strcmp(Z_STRVAL_P(env), "k8s")) {
        const char *f = getenv("AZURE_FEDERATED_TOKEN_FILE");
        zend_string *t;
        if (!f || !*f) f = getenv("AWS_WEB_IDENTITY_TOKEN_FILE");
        if (!f || !*f) f = "/var/run/secrets/kubernetes.io/serviceaccount/token";
        t = read_file(f);
        if (!t) swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to read Kubernetes token file %s", f);
        return t;
    }
    if (!strcmp(Z_STRVAL_P(env), "azure") || !strcmp(Z_STRVAL_P(env), "gcp")) {
        zend_string *eres = php_url_encode(Z_STRVAL_P(res), Z_STRLEN_P(res)), *url, *body, *t = NULL;
        zend_bool azure = !strcmp(Z_STRVAL_P(env), "azure");
        if (azure) {
            zend_string *cid = c->username ? php_url_encode(ZSTR_VAL(c->username), ZSTR_LEN(c->username)) : NULL;
            url = zend_strpprintf(0, "http://169.254.169.254/metadata/identity/oauth2/token?api-version=2018-02-01&resource=%s%s%s",
                                  ZSTR_VAL(eres), cid ? "&client_id=" : "", cid ? ZSTR_VAL(cid) : "");
            if (cid) zend_string_release(cid);
        } else {
            url = zend_strpprintf(0, "http://metadata/computeMetadata/v1/instance/service-accounts/default/identity?audience=%s", ZSTR_VAL(eres));
        }
        body = http_request("GET", ZSTR_VAL(url), azure ? "Accept: application/json\r\nMetadata: true\r\n" : "Metadata-Flavor: Google\r\n", NULL, err);
        zend_string_release(url);
        zend_string_release(eres);
        if (body) {
            if (azure) {
                zval j, *at;
                if (json_decode_assoc(body, &j) == SUCCESS && (at = hfind(&j, "access_token")) && Z_TYPE_P(at) == IS_STRING) t = zend_string_copy(Z_STR_P(at));
                zval_ptr_dtor(&j);
            } else {
                t = zend_string_copy(body);
            }
            zend_string_release(body);
        }
        if (!t) swm_error_set(err, SWM_ERR_AUTH, 0, "Unable to obtain an OIDC token from the %s metadata service", Z_STRVAL_P(env));
        return t;
    }
    swm_error_set(err, SWM_ERR_AUTH, 0, "Unsupported MONGODB-OIDC ENVIRONMENT \"%s\"", Z_STRVAL_P(env));
    return NULL;
}

static int auth_oidc(swm_client *c, swm_conn *conn, swm_error *err)
{
    for (int attempt = 0; attempt < 2; attempt++) {
        zval cmd, reply, pdoc;
        int rc;
        zend_bool cached = c->oidc_token != NULL;
        if (!c->oidc_token && !(c->oidc_token = oidc_fetch_token(c, err))) return FAILURE;
        array_init(&cmd);
        add_assoc_long(&cmd, "saslStart", 1);
        add_assoc_string(&cmd, "mechanism", "MONGODB-OIDC");
        array_init(&pdoc);
        add_assoc_str(&pdoc, "jwt", zend_string_copy(c->oidc_token));
        rc = bson_payload_cmd(c, conn, &cmd, &pdoc, &reply, err);
        zval_ptr_dtor(&cmd);
        zval_ptr_dtor(&pdoc);
        if (rc == SUCCESS) { zval_ptr_dtor(&reply); return SUCCESS; }
        /* a cached token may have expired: drop it and try once with a fresh one */
        zend_string_release(c->oidc_token);
        c->oidc_token = NULL;
        if (!cached || err->code != 18) return FAILURE;
        swm_error_clear(err);
    }
    return FAILURE;
}

#ifdef SWM_HAVE_GSSAPI
/* ------------------------------------------------------- GSSAPI (Kerberos) */
static void gss_errmsg(OM_uint32 major, OM_uint32 minor, smart_str *out)
{
    OM_uint32 ctx = 0, min2;
    gss_buffer_desc b;
    int type = GSS_C_GSS_CODE;
    OM_uint32 code = major;
    for (int pass = 0; pass < 2; pass++) {
        do {
            if (gss_display_status(&min2, code, type, GSS_C_NO_OID, &ctx, &b) != GSS_S_COMPLETE) break;
            if (out->s && ZSTR_LEN(out->s)) smart_str_appends(out, "; ");
            smart_str_appendl(out, b.value, b.length);
            gss_release_buffer(&min2, &b);
        } while (ctx != 0);
        type = GSS_C_MECH_CODE;
        code = minor;
        ctx = 0;
    }
    smart_str_0(out);
}

static void gss_fail(swm_error *err, const char *what, OM_uint32 major, OM_uint32 minor)
{
    smart_str m = {0};
    gss_errmsg(major, minor, &m);
    swm_error_set(err, SWM_ERR_AUTH, 0, "GSSAPI %s failed: %s", what, m.s ? ZSTR_VAL(m.s) : "unknown error");
    smart_str_free(&m);
}

static int auth_gssapi(swm_client *c, swm_conn *conn, swm_error *err)
{
    zval *v;
    const char *service = "mongodb";
    zend_string *host = NULL, *target_str;
    OM_uint32 major, minor;
    gss_name_t target = GSS_C_NO_NAME;
    gss_cred_id_t cred = GSS_C_NO_CREDENTIAL;
    gss_ctx_id_t ctx = GSS_C_NO_CONTEXT;
    gss_buffer_desc in = GSS_C_EMPTY_BUFFER, out = GSS_C_EMPTY_BUFFER, nb;
    zval reply, conv;
    int rc = FAILURE, step = 0;
    zend_bool complete = 0;

    ZVAL_UNDEF(&reply);
    ZVAL_UNDEF(&conv);
    if ((v = hfind(&c->auth_props, "SERVICE_NAME")) && Z_TYPE_P(v) == IS_STRING) service = Z_STRVAL_P(v);
    if ((v = hfind(&c->auth_props, "SERVICE_HOST")) && Z_TYPE_P(v) == IS_STRING) {
        host = zend_string_copy(Z_STR_P(v));
    } else {
        zval *canon = hfind(&c->auth_props, "CANONICALIZE_HOST_NAME");
        host = zend_string_copy(conn->server->host);
        if (canon && Z_TYPE_P(canon) == IS_STRING && (!strcasecmp(Z_STRVAL_P(canon), "true") || !strcasecmp(Z_STRVAL_P(canon), "forward"))) {
            struct addrinfo hints, *res = NULL;
            memset(&hints, 0, sizeof(hints));
            hints.ai_flags = AI_CANONNAME;
            if (getaddrinfo(ZSTR_VAL(host), NULL, &hints, &res) == 0 && res && res->ai_canonname) {
                zend_string_release(host);
                host = zend_string_init(res->ai_canonname, strlen(res->ai_canonname), 0);
            }
            if (res) freeaddrinfo(res);
        }
    }
    if ((v = hfind(&c->auth_props, "SERVICE_REALM")) && Z_TYPE_P(v) == IS_STRING) {
        target_str = zend_strpprintf(0, "%s/%s@%s", service, ZSTR_VAL(host), Z_STRVAL_P(v));
        nb.value = ZSTR_VAL(target_str);
        nb.length = ZSTR_LEN(target_str);
        major = gss_import_name(&minor, &nb, (gss_OID) GSS_KRB5_NT_PRINCIPAL_NAME, &target);
    } else {
        target_str = zend_strpprintf(0, "%s@%s", service, ZSTR_VAL(host));
        nb.value = ZSTR_VAL(target_str);
        nb.length = ZSTR_LEN(target_str);
        major = gss_import_name(&minor, &nb, GSS_C_NT_HOSTBASED_SERVICE, &target);
    }
    zend_string_release(target_str);
    zend_string_release(host);
    if (GSS_ERROR(major)) { gss_fail(err, "import_name", major, minor); goto out; }

    if (c->password) {
#ifdef SWM_HAVE_GSS_PASSWORD
        gss_name_t user = GSS_C_NO_NAME;
        gss_buffer_desc pw;
        nb.value = ZSTR_VAL(c->username);
        nb.length = ZSTR_LEN(c->username);
        major = gss_import_name(&minor, &nb, GSS_C_NT_USER_NAME, &user);
        if (GSS_ERROR(major)) { gss_fail(err, "import_name(user)", major, minor); goto out; }
        pw.value = ZSTR_VAL(c->password);
        pw.length = ZSTR_LEN(c->password);
        major = gss_acquire_cred_with_password(&minor, user, &pw, GSS_C_INDEFINITE, GSS_C_NO_OID_SET, GSS_C_INITIATE, &cred, NULL, NULL);
        gss_release_name(&minor, &user);
        if (GSS_ERROR(major)) { gss_fail(err, "acquire_cred_with_password", major, minor); goto out; }
#else
        swm_error_set(err, SWM_ERR_AUTH, 0, "GSSAPI with a password requires MIT Kerberos (gss_acquire_cred_with_password); use kinit instead");
        goto out;
#endif
    }

    for (step = 0; step < 10; step++) {
        zval cmd, payload, *pl;
        zend_string *srv;
        if (!complete) {
            major = gss_init_sec_context(&minor, cred, &ctx, target, GSS_C_NO_OID, GSS_C_MUTUAL_FLAG, 0,
                                         GSS_C_NO_CHANNEL_BINDINGS, &in, NULL, &out, NULL, NULL);
            if (GSS_ERROR(major)) { gss_fail(err, "init_sec_context", major, minor); goto out; }
            if (major == GSS_S_COMPLETE) complete = 1;
        } else {
            /* RFC 4752: unwrap the server's security layer offer, answer "no layer" + authzid */
            gss_buffer_desc wrapped, unwrapped = GSS_C_EMPTY_BUFFER, msg;
            int conf = 0;
            unsigned char *buf;
            wrapped.value = in.value;
            wrapped.length = in.length;
            major = gss_unwrap(&minor, ctx, &wrapped, &unwrapped, &conf, NULL);
            if (GSS_ERROR(major) || unwrapped.length < 4) { gss_fail(err, "unwrap", major, minor); gss_release_buffer(&minor, &unwrapped); goto out; }
            msg.length = 4 + ZSTR_LEN(c->username);
            buf = emalloc(msg.length);
            memcpy(buf, unwrapped.value, 4);
            buf[0] = 1;
            memcpy(buf + 4, ZSTR_VAL(c->username), ZSTR_LEN(c->username));
            msg.value = buf;
            gss_release_buffer(&minor, &unwrapped);
            major = gss_wrap(&minor, ctx, 0, GSS_C_QOP_DEFAULT, &msg, &conf, &out);
            efree(buf);
            if (GSS_ERROR(major)) { gss_fail(err, "wrap", major, minor); goto out; }
        }
        array_init(&cmd);
        if (Z_TYPE(conv) == IS_UNDEF) {
            add_assoc_long(&cmd, "saslStart", 1);
            add_assoc_string(&cmd, "mechanism", "GSSAPI");
            add_assoc_long(&cmd, "autoAuthorize", 1);
        } else {
            add_assoc_long(&cmd, "saslContinue", 1);
            Z_TRY_ADDREF(conv);
            add_assoc_zval(&cmd, "conversationId", &conv);
        }
        swm_new_binary(&payload, out.value ? (char *) out.value : "", out.length, 0);
        add_assoc_zval(&cmd, "payload", &payload);
        gss_release_buffer(&minor, &out);
        if (in.value && step > 0) { efree(in.value); }
        in.value = NULL;
        in.length = 0;
        zval_ptr_dtor(&reply);
        rc = sasl_command(c, conn, &cmd, &reply, err);
        zval_ptr_dtor(&cmd);
        if (rc == FAILURE) goto out;
        rc = FAILURE;
        if (Z_TYPE(conv) == IS_UNDEF && (v = hfind(&reply, "conversationId"))) ZVAL_COPY(&conv, v);
        if ((v = hfind(&reply, "done")) && zend_is_true(v)) { rc = SUCCESS; goto out; }
        pl = hfind(&reply, "payload");
        srv = pl ? swm_binary_data(pl) : NULL;
        if (srv && ZSTR_LEN(srv)) {
            in.value = emalloc(ZSTR_LEN(srv));
            memcpy(in.value, ZSTR_VAL(srv), ZSTR_LEN(srv));
            in.length = ZSTR_LEN(srv);
        }
    }
    swm_error_set(err, SWM_ERR_AUTH, 0, "GSSAPI conversation did not complete");
out:
    if (in.value) efree(in.value);
    zval_ptr_dtor(&reply);
    zval_ptr_dtor(&conv);
    if (ctx != GSS_C_NO_CONTEXT) gss_delete_sec_context(&minor, &ctx, GSS_C_NO_BUFFER);
    if (cred != GSS_C_NO_CREDENTIAL) gss_release_cred(&minor, &cred);
    if (target != GSS_C_NO_NAME) gss_release_name(&minor, &target);
    return rc;
}
#endif

static int authenticate(swm_client *c, swm_conn *conn, zval *hello, swm_error *err)
{
    const char *mech = c->auth_mechanism ? ZSTR_VAL(c->auth_mechanism) : NULL;
    zval cmd, reply;
    int rc;
    if (!mech) {
        zval *mechs = hfind(hello, "saslSupportedMechs"), *m;
        mech = "SCRAM-SHA-1";
        if (mechs && Z_TYPE_P(mechs) == IS_ARRAY) {
            ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(mechs), m) {
                if (Z_TYPE_P(m) == IS_STRING && strcmp(Z_STRVAL_P(m), "SCRAM-SHA-256") == 0) mech = "SCRAM-SHA-256";
            } ZEND_HASH_FOREACH_END();
        }
    }
    if (!strcasecmp(mech, "MONGODB-AWS")) return auth_aws(c, conn, err);
#ifdef SWM_HAVE_GSSAPI
    if (!strcasecmp(mech, "GSSAPI")) return auth_gssapi(c, conn, err);
#endif
    if (!strcasecmp(mech, "MONGODB-OIDC")) return auth_oidc(c, conn, err);
    if (!strcasecmp(mech, "MONGODB-X509")) {
        array_init(&cmd);
        add_assoc_long(&cmd, "authenticate", 1);
        add_assoc_string(&cmd, "mechanism", "MONGODB-X509");
        if (c->username) add_assoc_str(&cmd, "user", zend_string_copy(c->username));
        rc = sasl_command(c, conn, &cmd, &reply, err);
        zval_ptr_dtor(&cmd);
        if (rc == SUCCESS) zval_ptr_dtor(&reply);
        return rc;
    }
    if (!c->password) {
        swm_error_set(err, SWM_ERR_AUTH, 0, "A password is required for %s", mech);
        return FAILURE;
    }
    if (!strcasecmp(mech, "PLAIN")) {
        zend_string *pl = zend_strpprintf(0, "%c%s%c%s", 0, ZSTR_VAL(c->username), 0, ZSTR_VAL(c->password));
        zval payload;
        array_init(&cmd);
        add_assoc_long(&cmd, "saslStart", 1);
        add_assoc_string(&cmd, "mechanism", "PLAIN");
        swm_new_binary(&payload, ZSTR_VAL(pl), ZSTR_LEN(pl), 0);
        zend_string_release(pl);
        add_assoc_zval(&cmd, "payload", &payload);
        add_assoc_long(&cmd, "autoAuthorize", 1);
        rc = sasl_command(c, conn, &cmd, &reply, err);
        zval_ptr_dtor(&cmd);
        if (rc == SUCCESS) zval_ptr_dtor(&reply);
        return rc;
    }
    return auth_scram(c, conn, strcasecmp(mech, "SCRAM-SHA-256") == 0, err);
}

/* ========================================================== connections */
static void build_hello(swm_client *c, zval *cmd, zend_bool legacy, zend_bool handshake, zend_bool for_auth)
{
    array_init(cmd);
    add_assoc_long(cmd, legacy ? "isMaster" : "hello", 1);
    add_assoc_bool(cmd, "helloOk", 1);
    if (handshake) add_assoc_string(cmd, "backpressure", "2");   /* client backpressure spec version */
    if (c->api_version) {
        add_assoc_str(cmd, "apiVersion", zend_string_copy(c->api_version));
        if (c->api_strict >= 0) add_assoc_bool(cmd, "apiStrict", c->api_strict);
        if (c->api_deprecation >= 0) add_assoc_bool(cmd, "apiDeprecationErrors", c->api_deprecation);
    }
    if (handshake && c->load_balanced) add_assoc_bool(cmd, "loadBalanced", 1);
    if (handshake) {
        zval client, driver, os, comp;
        array_init(&client);
        array_init(&driver);
        add_assoc_string(&driver, "name", SWM_DRIVER_NAME);
        add_assoc_string(&driver, "version", PHP_ASYNC_MONGO_VERSION);
        add_assoc_zval(&client, "driver", &driver);
        array_init(&os);
        add_assoc_string(&os, "type", PHP_OS_FAMILY);
        add_assoc_zval(&client, "os", &os);
        {
        int kind = swm_rt_current();
        add_assoc_str(&client, "platform", zend_strpprintf(0, "PHP %s%s%s", PHP_VERSION, kind != SWM_RT_BLOCKING ? " / " : "",
                                                           kind != SWM_RT_BLOCKING ? swm_rt_name(kind) : ""));
    }
        if (c->appname) {
            zval app;
            array_init(&app);
            add_assoc_str(&app, "name", zend_string_copy(c->appname));
            add_assoc_zval(&client, "application", &app);
        }
        add_assoc_zval(cmd, "client", &client);
        array_init(&comp);
        for (int i = 0; i < c->ncompressors; i++) {
            add_next_index_string(&comp, c->compressors[i] == 2 ? "zlib" : c->compressors[i] == 3 ? "zstd" : "snappy");
        }
        add_assoc_zval(cmd, "compression", &comp);
        if (for_auth && c->username && !c->auth_mechanism) {
            add_assoc_str(cmd, "saslSupportedMechs", zend_strpprintf(0, "%s.%s", ZSTR_VAL(c->auth_source), ZSTR_VAL(c->username)));
        }
    }
}

/* RFC 1928 SOCKS5 CONNECT (+ RFC 1929 username/password), then optional TLS */
static php_stream_context *conn_tls_ctx(swm_client *c, swm_server *s, zend_bool php_openssl);

static int socks5_connect(swm_client *c, swm_conn *conn, swm_server *s, swm_error *err)
{
    zend_string *user = opt_str(c, "proxyusername"), *pass = opt_str(c, "proxypassword");
    unsigned char buf[600];
    size_t n = 0, hl = ZSTR_LEN(s->host);
    int rc = FAILURE;
    if (hl > 255) { swm_error_set(err, SWM_ERR_ARG, 0, "Host name too long for SOCKS5"); goto out; }
    buf[n++] = 5;
    if (user) { buf[n++] = 2; buf[n++] = 0; buf[n++] = 2; } else { buf[n++] = 1; buf[n++] = 0; }
    if (write_all(conn, (char *) buf, n, err) == FAILURE || read_all(conn, (char *) buf, 2, err) == FAILURE) goto out;
    if (buf[0] != 5 || buf[1] == 0xFF) { swm_error_set(err, SWM_ERR_NETWORK, 0, "SOCKS5 proxy rejected the authentication methods"); goto out; }
    if (buf[1] == 2) {
        size_t ul = user ? ZSTR_LEN(user) : 0, pl = pass ? ZSTR_LEN(pass) : 0;
        if (ul > 255 || pl > 255) { swm_error_set(err, SWM_ERR_ARG, 0, "SOCKS5 credentials too long"); goto out; }
        n = 0;
        buf[n++] = 1;
        buf[n++] = (unsigned char) ul; if (ul) memcpy(buf + n, ZSTR_VAL(user), ul); n += ul;
        buf[n++] = (unsigned char) pl; if (pl) memcpy(buf + n, ZSTR_VAL(pass), pl); n += pl;
        if (write_all(conn, (char *) buf, n, err) == FAILURE || read_all(conn, (char *) buf, 2, err) == FAILURE) goto out;
        if (buf[1] != 0) { swm_error_set(err, SWM_ERR_AUTH, 0, "SOCKS5 proxy authentication failed"); goto out; }
    }
    n = 0;
    buf[n++] = 5; buf[n++] = 1; buf[n++] = 0; buf[n++] = 3;
    buf[n++] = (unsigned char) hl;
    memcpy(buf + n, ZSTR_VAL(s->host), hl); n += hl;
    buf[n++] = (unsigned char) (s->port >> 8);
    buf[n++] = (unsigned char) (s->port & 0xFF);
    if (write_all(conn, (char *) buf, n, err) == FAILURE || read_all(conn, (char *) buf, 4, err) == FAILURE) goto out;
    if (buf[1] != 0) { swm_error_set(err, SWM_ERR_NETWORK, 0, "SOCKS5 proxy could not connect to %s (code %d)", ZSTR_VAL(s->address), buf[1]); goto out; }
    {
        size_t skip = buf[3] == 1 ? 4 : buf[3] == 4 ? 16 : 0;
        if (buf[3] == 3) { if (read_all(conn, (char *) buf, 1, err) == FAILURE) goto out; skip = buf[0]; }
        if (read_all(conn, (char *) buf, skip + 2, err) == FAILURE) goto out;
    }
    if (c->tls) {
        php_stream_context *ctx = conn_tls_ctx(c, s, conn->nonblock);
        php_stream_context_set(conn->stream, ctx);
        zend_list_delete(ctx->res);
        int kind = swm_io_prepare(conn->stream, &conn->nonblock);
        zend_string *why = NULL;
        int hs;
        if (conn->nonblock) {
            hs = swm_io_tls_handshake(kind, conn->stream, c->connect_timeout, &why);
        } else {
            swm_quiet q;
            swm_quiet_begin(&q);
            hs = php_stream_xport_crypto_setup(conn->stream, STREAM_CRYPTO_METHOD_TLS_CLIENT, NULL) < 0
                 || php_stream_xport_crypto_enable(conn->stream, 1) < 0 ? FAILURE : SUCCESS;
            why = swm_quiet_end(&q);
        }
        if (hs == FAILURE) {
            conn->broken = 1;
            swm_error_set(err, SWM_ERR_NETWORK, 0, "TLS handshake with %s through the SOCKS5 proxy failed%s%s", ZSTR_VAL(s->address),
                          why ? ": " : "", why ? ZSTR_VAL(why) : "");
            if (why) zend_string_release(why);
            goto out;
        }
        if (why) zend_string_release(why);
    }
    rc = SUCCESS;
out:
    if (user) zend_string_release(user);
    if (pass) zend_string_release(pass);
    return rc;
}

/* A TLS context for one connection: the client's ssl options plus peer_name = the host being dialled (the shared
 * context cannot carry it: concurrent connects to different hosts would race). The caller releases it with
 * zend_list_delete() once the stream holds its own reference. */
static php_stream_context *conn_tls_ctx(swm_client *c, swm_server *s, zend_bool php_openssl)
{
    php_stream_context *ctx = php_stream_context_alloc();
    zval peer, *opts;
    if (c->ctx && (opts = zend_hash_str_find(Z_ARRVAL(c->ctx->options), ZEND_STRL("ssl")))) {
        zend_string *k;
        zval *v;
        ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(opts), k, v) { if (k) php_stream_context_set_option(ctx, "ssl", ZSTR_VAL(k), v); } ZEND_HASH_FOREACH_END();
    }
    /* Swoole checks the host name whenever peer_name is set and ignores verify_peer_name, so leave it unset when
     * host name verification is disabled (tlsAllowInvalidHostnames / tlsInsecure) */
    if (php_openssl || (!opt_bool(c, "tlsinsecure", 0) && !opt_bool(c, "tlsallowinvalidcertificates", 0) && !opt_bool(c, "tlsallowinvalidhostnames", 0))) {
        ZVAL_STR_COPY(&peer, s->host);
        php_stream_context_set_option(ctx, "ssl", "peer_name", &peer);
        zval_ptr_dtor(&peer);
    }
    return ctx;
}

/* Backpressure (CMAP): network errors and timeouts while connecting or during the hello may mean the server is
 * overloaded. They get the SystemOverloadedError / RetryableError labels, which tell SDAM not to clear the pool.
 * Errors that cannot come from overload (DNS, certificate / host name checks, SOCKS5) do not. */
static void add_backpressure_labels(swm_error *err)
{
    if (err->kind != SWM_ERR_NETWORK && err->kind != SWM_ERR_TIMEOUT) return;
    if (err->msg) {
        const char *m = ZSTR_VAL(err->msg);
        if (strstr(m, "getaddrinfo") || strstr(m, "not known") || strstr(m, "nodename nor servname") || strstr(m, "No address")
            || strstr(m, "certificate") || strstr(m, "verify") || strstr(m, "host name") || strstr(m, "hostname")
            || strstr(m, "Peer") || strstr(m, "SOCKS5") || strstr(m, "TLS requires")) return;
    }
    if (!swm_error_has_label(err, "SystemOverloadedError")) swm_error_add_label(err, "SystemOverloadedError");
    if (!swm_error_has_label(err, "RetryableError")) swm_error_add_label(err, "RetryableError");
}

/* Opens and sets up a connection: TCP / TLS, hello, compression, authentication. slot: the pool's pending entry
 * (NULL for monitoring connections): the connection is published there as soon as its socket exists, so a pool
 * clear can interrupt it. */
static swm_conn *conn_open(swm_client *c, swm_server *s, zend_bool do_auth, zval *hello_out, swm_pending *slot, swm_error *err)
{
    zend_string *target, *errstr = NULL;
    int errcode = 0;
    struct timeval tv;
    php_stream *stream;
    swm_conn *conn;
    zval cmd, reply;
    int kind = swm_rt_current();
    zend_bool polling_connect = swm_rt_polling_connect(kind);
    zend_string *persist_id = NULL;

    zend_string *proxy = s->is_unix ? NULL : opt_str(c, "proxyhost");
    zend_bool proxy_used = proxy != NULL;
    if (s->is_unix) {
        target = zend_strpprintf(0, "unix://%s", ZSTR_VAL(s->host));
    } else if (proxy) {
        /* SOCKS5: plain TCP to the proxy, TLS (if any) is negotiated after the tunnel is up */
        target = zend_strpprintf(0, "tcp://%s:%ld", ZSTR_VAL(proxy), (long) opt_long(c, "proxyport", 1080));
        zend_string_release(proxy);
    } else {
        target = zend_strpprintf(0, "%s://%s", c->tls ? "tls" : "tcp", ZSTR_VAL(s->address));
    }
    check_hooks(c, s->is_unix);
    tv.tv_sec = (time_t) (c->connect_timeout / 1000000);
    tv.tv_usec = (suseconds_t) (c->connect_timeout % 1000000);
    {
        php_stream_context *ctx = c->tls && !proxy_used && !s->is_unix ? conn_tls_ctx(c, s, polling_connect) : c->ctx;
        if (polling_connect) {
            /* event loop runtimes: non blocking connect and TLS handshake, waiting through the loop */
            zend_string *proxy2 = proxy_used ? opt_str(c, "proxyhost") : NULL;
            stream = swm_io_connect(kind, s->is_unix ? "unix" : "tcp", proxy2 ? ZSTR_VAL(proxy2) : ZSTR_VAL(s->host),
                                    proxy2 ? (int) opt_long(c, "proxyport", 1080) : s->port, c->connect_timeout, ctx, &errstr, &errcode);
            if (proxy2) zend_string_release(proxy2);
            if (stream && c->tls && !proxy_used && !s->is_unix && swm_io_tls_handshake(kind, stream, c->connect_timeout, &errstr) == FAILURE) {
                php_stream_close(stream);
                stream = NULL;
            }
            if (EG(exception) && stream) { php_stream_close(stream); stream = NULL; }
        } else {
            swm_quiet q;
            zend_string *why;
            swm_quiet_begin(&q);
            if (!persist_id) persist_id = persist_stream_id(c, s);
            stream = php_stream_xport_create(ZSTR_VAL(target), ZSTR_LEN(target), 0, STREAM_XPORT_CLIENT | STREAM_XPORT_CONNECT,
                                             persist_id ? ZSTR_VAL(persist_id) : NULL, &tv, ctx, &errstr, &errcode);
            if (!stream && persist_id) { zend_string_release(persist_id); persist_id = NULL; }
            why = swm_quiet_end(&q);
            if (!stream && why && (!errstr || !zend_string_equals(errstr, why))) {
                /* TLS: the stream layer only says "Failed to enable crypto"; the OpenSSL reason was the warning */
                zend_string *full = errstr ? zend_strpprintf(0, "%s (%s)", ZSTR_VAL(errstr), ZSTR_VAL(why)) : zend_string_copy(why);
                if (errstr) zend_string_release(errstr);
                errstr = full;
            }
            if (why) zend_string_release(why);
        }
        if (ctx != c->ctx) zend_list_delete(ctx->res);
    }
    zend_string_release(target);
    if (!stream) {
        if (c->tls && !proxy_used && (kind == SWM_RT_SWOOLE || kind == SWM_RT_OPENSWOOLE) && !zend_get_constant_str(ZEND_STRL("SWOOLE_SSL"))) {
            /* Swoole's hooked tls:// transport needs Swoole itself built with OpenSSL; otherwise it fails without a reason */
            swm_error_set(err, SWM_ERR_NETWORK, errcode, "Failed to connect to %s: TLS requires Swoole built with OpenSSL "
                          "(pecl install -D 'enable-openssl=\"yes\"' swoole)", ZSTR_VAL(s->address));
            if (errstr) zend_string_release(errstr);
            return NULL;
        }
        swm_error_set(err, SWM_ERR_NETWORK, errcode, "Failed to connect to %s: %s", ZSTR_VAL(s->address),
                      errstr ? ZSTR_VAL(errstr) : "unknown error");
        if (errstr) zend_string_release(errstr);
        if (slot) add_backpressure_labels(err);
        return NULL;
    }
    if (errstr) zend_string_release(errstr);
    if (!s->is_unix) {
        /* like the Node.js / Java drivers: no Nagle delay on the last segment of a message */
        php_socket_t fd;
        if (php_stream_cast(stream, PHP_STREAM_AS_SOCKETD, (void **) &fd, 0) == SUCCESS && fd >= 0) {
            int one = 1;
            (void) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (char *) &one, sizeof(one));
        }
    }

    conn = ecalloc(1, sizeof(*conn));
    conn->stream = stream;
    conn->persist_id = persist_id;
    conn->rt_kind = kind;
    conn->nonblock = polling_connect; /* the actual socket mode; swm_io_prepare() switches it for the runtime in use */
    /* SDAM: monitoring connections (no authentication) use connectTimeoutMS as their socket timeout. The handshake of
     * the others gets at least connectTimeoutMS too (a tiny socketTimeoutMS is for commands), see the end. */
    conn_set_timeout(conn, !do_auth || (c->socket_timeout > 0 && c->socket_timeout < c->connect_timeout) ? c->connect_timeout : c->socket_timeout);
    conn->server = s;
    server_addref(s);
    conn->generation = s->generation;
    conn->last_used = swm_now_us();
#define CONN_FAIL() do { if (slot) slot->conn = NULL; conn_close(conn); } while (0)
    if (slot) {
        slot->conn = conn;
        if (slot->interrupted) {
            CONN_FAIL();
            swm_error_set(err, SWM_ERR_NETWORK, 0, "Connection to %s interrupted due to server monitor timeout", ZSTR_VAL(s->address));
            err->flags |= SWM_ERRF_POOL_CLEARED;
            return NULL;
        }
    }

    if (!s->is_unix && opt(c, "proxyhost") && socks5_connect(c, conn, s, err) == FAILURE) {
        CONN_FAIL();
        return NULL;
    }

    build_hello(c, &cmd, 0, 1, do_auth);
    /* the round trip of the hello alone: the connect (and TLS) time is not part of the server's RTT */
    conn->hello_rtt = swm_now_us();
    if (conn_command(c, conn, "admin", &cmd, NULL, &reply, NULL, 0, err) == FAILURE) goto fail_hello;
    if (!c->api_version && !reply_ok(&reply) && zv_long(hfind(&reply, "code"), 0) == 59) {
        /* pre 4.4.2 server: no "hello" command */
        zval_ptr_dtor(&cmd);
        zval_ptr_dtor(&reply);
        conn->legacy_hello = 1;
        build_hello(c, &cmd, 1, 1, do_auth);
        conn->hello_rtt = swm_now_us();
        if (conn_command(c, conn, "admin", &cmd, NULL, &reply, NULL, 0, err) == FAILURE) goto fail_hello;
    }
    conn->hello_rtt = swm_now_us() - conn->hello_rtt;
    zval_ptr_dtor(&cmd);
    if (!reply_ok(&reply)) {
        error_from_reply(err, &reply);
        zval_ptr_dtor(&reply);
        CONN_FAIL();
        return NULL;
    }
    conn->server_conn_id = zv_long(hfind(&reply, "connectionId"), 0);
    if (hfind(&reply, "serviceId")) {
        ZVAL_COPY(&conn->service_id, hfind(&reply, "serviceId"));
        if (c->load_balanced) {
            conn->svc_key = zval_try_get_string(&conn->service_id);
            if (!conn->svc_key) zend_clear_exception();
            conn->svc_generation = svc_generation(s, conn->svc_key);
        }
    }
    if (c->load_balanced) {
        if (!hfind(&reply, "serviceId")) {
            zval_ptr_dtor(&reply);
            CONN_FAIL();
            swm_error_set(err, SWM_ERR_NETWORK, 0, "driver attempted to initialize in load balancing mode, but the server does not support this mode");
            return NULL;
        }
        s->max_wire = zv_long(hfind(&reply, "maxWireVersion"), s->max_wire);
        s->max_bson = zv_long(hfind(&reply, "maxBsonObjectSize"), s->max_bson);
        s->max_batch = zv_long(hfind(&reply, "maxWriteBatchSize"), s->max_batch);
        s->session_timeout = zv_long(hfind(&reply, "logicalSessionTimeoutMinutes"), s->session_timeout);
        if (Z_TYPE(s->hello) == IS_UNDEF) ZVAL_COPY(&s->hello, &reply);
    }
    {
        zval *comp = hfind(&reply, "compression"), *v;
        if (comp && Z_TYPE_P(comp) == IS_ARRAY) {
            ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(comp), v) {
                if (conn->compressor || Z_TYPE_P(v) != IS_STRING) continue;
                if (!strcmp(Z_STRVAL_P(v), "zlib")) conn->compressor = 2;
                else if (!strcmp(Z_STRVAL_P(v), "zstd")) conn->compressor = 3;
                else if (!strcmp(Z_STRVAL_P(v), "snappy")) conn->compressor = 1;
            } ZEND_HASH_FOREACH_END();
        }
        s->max_msg = zv_long(hfind(&reply, "maxMessageSizeBytes"), s->max_msg);
    }
    if (do_auth && (c->username || (c->auth_mechanism && (zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-X509")
                                                         || zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-AWS")
                                                         || zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-OIDC"))))) {
        zval *arb = hfind(&reply, "arbiterOnly");
        if (!(arb && zend_is_true(arb)) && authenticate(c, conn, &reply, err) == FAILURE) {
            zval_ptr_dtor(&reply);
            CONN_FAIL();
            return NULL;
        }
    }
    if (hello_out) ZVAL_COPY_VALUE(hello_out, &reply); else zval_ptr_dtor(&reply);
    if (slot) slot->conn = NULL;
    if (do_auth) conn_set_timeout(conn, c->socket_timeout);
    return conn;
fail_hello:
    zval_ptr_dtor(&cmd);
    if (slot && conn->interrupted) {
        swm_error_set(err, SWM_ERR_NETWORK, 0, "Connection to %s interrupted due to server monitor timeout", ZSTR_VAL(s->address));
        err->flags |= SWM_ERRF_POOL_CLEARED;
    } else if (slot) {
        add_backpressure_labels(err);
    }
    CONN_FAIL();
    return NULL;
#undef CONN_FAIL
}

/* ============================================================ subscribers */
/* global subscribers (AsyncMongo\Driver\Monitoring\addSubscriber): notified for every client, request scoped */
static zval g_global_subs;

static zend_bool global_subs_empty(void)
{
    return Z_TYPE(g_global_subs) != IS_ARRAY || zend_hash_num_elements(Z_ARRVAL(g_global_subs)) == 0;
}

static zend_bool has_subscribers(swm_client *c)
{
    return (Z_TYPE(c->subscribers) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL(c->subscribers))) || !global_subs_empty();
}

/* global subscribers first, then the client's own; a subscriber registered in both is notified once */
static void collect_subscribers(swm_client *c, zval *out)
{
    zval *v, *w;
    if (global_subs_empty()) {
        if (Z_TYPE(c->subscribers) == IS_ARRAY) ZVAL_COPY(out, &c->subscribers); else array_init(out);
        return;
    }
    array_init(out);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(g_global_subs), v) { Z_TRY_ADDREF_P(v); add_next_index_zval(out, v); } ZEND_HASH_FOREACH_END();
    if (Z_TYPE(c->subscribers) != IS_ARRAY) return;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(c->subscribers), v) {
        zend_bool dup = 0;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(g_global_subs), w) { if (Z_OBJ_P(w) == Z_OBJ_P(v)) { dup = 1; break; } } ZEND_HASH_FOREACH_END();
        if (!dup) { Z_TRY_ADDREF_P(v); add_next_index_zval(out, v); }
    } ZEND_HASH_FOREACH_END();
}

/* =============================================================== topology */
static zend_bool has_sdam(swm_client *c)
{
    zval *sub, subs;
    zend_bool found = 0;
    if (!has_subscribers(c)) return 0;
    collect_subscribers(c, &subs);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(subs), sub) {
        if (Z_TYPE_P(sub) == IS_OBJECT && instanceof_function(Z_OBJCE_P(sub), swm_ce_SDAMSubscriber)) { found = 1; break; }
    } ZEND_HASH_FOREACH_END();
    zval_ptr_dtor(&subs);
    return found;
}

/* Calls a monitoring subscriber. What it throws is discarded; an exception already propagating (a client freed
 * during unwinding publishes its closing events) is kept. */
static void swm_call_subscriber(zval *sub, const char *method, zval *event)
{
    zval ret;
    swm_exc_park_t st;
    swm_exc_park(&st);
    zend_call_method(Z_OBJ_P(sub), Z_OBJCE_P(sub), NULL, method, strlen(method), &ret, 1, event, NULL);
    zval_ptr_dtor(&ret);
    swm_exc_done(&st);
}

static void notify_sdam(swm_client *c, const char *method, zval *event)
{
    zval *sub, subs;
    collect_subscribers(c, &subs);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(subs), sub) {
        if (Z_TYPE_P(sub) != IS_OBJECT || !instanceof_function(Z_OBJCE_P(sub), swm_ce_SDAMSubscriber)) continue;
        swm_call_subscriber(sub, method, event); /* subscribers must not break the operation */
    } ZEND_HASH_FOREACH_END();
    zval_ptr_dtor(&subs);
}

static void server_desc(swm_server *s, zval *out)
{
    swm_new_server_description(out, s->host, s->port, srv_type_names[s->type], &s->hello, s->last_update,
                               s->type == SRV_UNKNOWN ? -1 : s->rtt / 1000);
}

static void topology_desc(swm_client *c, zval *out)
{
    zval list;
    array_init(&list);
    for (int i = 0; i < c->nservers; i++) {
        zval d;
        if (c->servers[i]->removed) continue;
        server_desc(c->servers[i], &d);
        add_next_index_zval(&list, &d);
    }
    swm_new_topology_description(out, topo_names[c->topo], &list);
    zval_ptr_dtor(&list);
}

static void emit_server_event(swm_client *c, int kind, const char *method, swm_server *s)
{
    zval ev;
    swm_new_sdam_event(&ev, kind, s->host, s->port, &c->topology_id, NULL, NULL, 0, NULL, NULL);
    notify_sdam(c, method, &ev);
    zval_ptr_dtor(&ev);
}

/* What makes two server descriptions different for SDAM events (server discovery and monitoring spec, "Server
 * Description Equality"): everything but the round trip time and the update time. */
static void server_signature(swm_server *s, smart_str *sig)
{
    static const char *keys[] = {"setName", "setVersion", "electionId", "primary", "hosts", "passives", "arbiters",
        "tags", "logicalSessionTimeoutMinutes", "topologyVersion", "minWireVersion", "maxWireVersion", "me", NULL};
    smart_str_appends(sig, srv_type_names[s->type]);
    smart_str_appendc(sig, '\x1f');
    if (s->error) smart_str_append(sig, s->error);
    if (s->type != SRV_UNKNOWN && Z_TYPE(s->hello) == IS_ARRAY) {
        zval sub, *v;
        swm_error e;
        array_init(&sub);
        for (int i = 0; keys[i]; i++) {
            if ((v = hfind(&s->hello, keys[i]))) { Z_TRY_ADDREF_P(v); add_assoc_zval(&sub, keys[i], v); }
        }
        swm_error_init(&e);
        smart_str_appendc(sig, '\x1f');
        swm_bson_encode(sig, &sub, &e);
        swm_error_clear(&e);
        zval_ptr_dtor(&sub);
    }
}

static zend_string *server_signature_str(swm_server *s)
{
    smart_str sig = {0};
    server_signature(s, &sig);
    smart_str_0(&sig);
    return sig.s ? sig.s : ZSTR_EMPTY_ALLOC();
}

static zend_string *topology_signature(swm_client *c)
{
    smart_str sig = {0};
    smart_str_appends(&sig, topo_names[c->topo]);
    for (int i = 0; i < c->nservers; i++) {
        if (c->servers[i]->removed) continue;
        smart_str_appendc(&sig, '|');
        smart_str_append(&sig, c->servers[i]->address);
        smart_str_appendc(&sig, '=');
        server_signature(c->servers[i], &sig);
    }
    smart_str_0(&sig);
    return sig.s;
}

/* clear_pool: 0 keep the pool, 1 clear it, 2 clear it and interrupt the connections in use */
static void server_set_unknown(swm_client *c, swm_server *s, const char *msg, int clear_pool)
{
    s->type = SRV_UNKNOWN;
    zval_ptr_dtor(&s->tv);
    ZVAL_UNDEF(&s->tv);
    if (s->error) zend_string_release(s->error);
    s->error = msg ? zend_string_init(msg, strlen(msg), 0) : NULL;
    s->last_update = swm_now_us();
    c->last_scan = 0; /* force a rescan before the next selection */
    if (clear_pool) pool_clear(c, s, clear_pool == 2);
}

static void update_topology_type(swm_client *c);

/* SDAM monitoring: publishes a TopologyDescriptionChanged when the topology description differs from the last one
 * published. Called after every server description update, so each one gets its own event. */
static void topology_publish(swm_client *c)
{
    zend_string *sig;
    if (!has_sdam(c) || c->closed) return;
    update_topology_type(c);
    sig = topology_signature(c);
    if (c->topo_published_sig && zend_string_equals(sig, c->topo_published_sig)) { zend_string_release(sig); return; }
    {
        zval ev, now, empty, none;
        topology_desc(c, &now);
        if (Z_TYPE(c->topo_published) == IS_UNDEF) {
            array_init(&none);
            swm_new_topology_description(&empty, "Unknown", &none);
            zval_ptr_dtor(&none);
            ZVAL_COPY_VALUE(&c->topo_published, &empty);
        }
        swm_new_sdam_event(&ev, 6, NULL, 0, &c->topology_id, &now, &c->topo_published, 0, NULL, NULL);
        zval_ptr_dtor(&c->topo_published);
        ZVAL_COPY_VALUE(&c->topo_published, &now);
        if (c->topo_published_sig) zend_string_release(c->topo_published_sig);
        c->topo_published_sig = sig;
        notify_sdam(c, "topologychanged", &ev);
        zval_ptr_dtor(&ev);
    }
}

/* server_set_unknown() for errors seen outside a server check (application errors, a stale primary): the server
 * description changes here, not in server_check(), so emit ServerDescriptionChanged (and TopologyDescriptionChanged
 * unless a scan is running, which reports the topology change itself) before clearing the pool. */
static void server_mark_unknown(swm_client *c, swm_server *s, const char *msg, int clear_pool)
{
    zend_bool sdam = has_sdam(c);
    zval prev;
    zend_string *prev_ssig = NULL;
    if (sdam) {
        prev_ssig = server_signature_str(s);
        server_desc(s, &prev);
    }
    server_set_unknown(c, s, msg, 0);
    if (s->streaming) s->cancel_check = 1; /* the monitor checks again at once rather than wait for its hello */
    if (!c->scanning) update_topology_type(c);
    if (sdam) {
        zval ev, now;
        zend_string *ssig = server_signature_str(s);
        if (!zend_string_equals(ssig, prev_ssig)) {
            server_desc(s, &now);
            swm_new_sdam_event(&ev, 0, s->host, s->port, &c->topology_id, &now, &prev, 0, NULL, NULL);
            notify_sdam(c, "serverchanged", &ev);
            zval_ptr_dtor(&ev);
            zval_ptr_dtor(&now);
        }
        zend_string_release(ssig);
        zend_string_release(prev_ssig);
        zval_ptr_dtor(&prev);
        topology_publish(c);
    }
    if (clear_pool) pool_clear(c, s, clear_pool == 2);
}

static void collect_hosts(zval *reply, const char *key, zval *out)
{
    zval *list = hfind(reply, key), *h;
    if (!list || Z_TYPE_P(list) != IS_ARRAY) return;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(list), h) {
        if (Z_TYPE_P(h) == IS_STRING) add_next_index_str(out, zend_string_tolower(Z_STR_P(h)));
    } ZEND_HASH_FOREACH_END();
}

/* CSOT: the minimum of the last 10 round trip times, 0 until there are 2 of them */
static int64_t server_min_rtt(swm_server *s)
{
    int64_t m = 0;
    int n = s->rtt_n < 10 ? s->rtt_n : 10;
    if (n < 2) return 0;
    for (int i = 0; i < n; i++) if (!i || s->rtt_samples[i] < m) m = s->rtt_samples[i];
    return m;
}

static int tv_compare(zval *a, zval *b);

/* applies a hello reply to the server's description; 0: ignored, an older topologyVersion than the one known */
static int server_update(swm_client *c, swm_server *s, zval *reply, int64_t rtt, zend_bool sample)
{
    zval *v;
    if ((v = hfind(reply, "topologyVersion")) && tv_compare(v, &s->tv) == -1) return 0;
    if (!reply_ok(reply)) {
        zval *m = hfind(reply, "errmsg");
        char buf[512];
        snprintf(buf, sizeof(buf), "hello command failed: %s", m && Z_TYPE_P(m) == IS_STRING ? Z_STRVAL_P(m) : "unknown error");
        server_set_unknown(c, s, buf, 1);
        return 1;
    }
    if ((v = hfind(reply, "msg")) && Z_TYPE_P(v) == IS_STRING && strcmp(Z_STRVAL_P(v), "isdbgrid") == 0) {
        s->type = SRV_MONGOS;
    } else if ((v = hfind(reply, "isreplicaset")) && zend_is_true(v)) {
        s->type = SRV_RS_GHOST;
    } else if ((v = hfind(reply, "setName")) && Z_TYPE_P(v) == IS_STRING) {
        zval *w = hfind(reply, "isWritablePrimary");
        if (!w) w = hfind(reply, "ismaster");
        if (w && zend_is_true(w)) s->type = SRV_RS_PRIMARY;
        else if ((w = hfind(reply, "hidden")) && zend_is_true(w)) s->type = SRV_RS_OTHER; /* hidden: not selectable */
        else if ((w = hfind(reply, "secondary")) && zend_is_true(w)) s->type = SRV_RS_SECONDARY;
        else if ((w = hfind(reply, "arbiterOnly")) && zend_is_true(w)) s->type = SRV_RS_ARBITER;
        else s->type = SRV_RS_OTHER;
    } else {
        s->type = SRV_STANDALONE;
    }
    if (s->set_name) { zend_string_release(s->set_name); s->set_name = NULL; }
    if ((v = hfind(reply, "setName")) && Z_TYPE_P(v) == IS_STRING) s->set_name = zend_string_copy(Z_STR_P(v));
    if (rtt >= 0) { /* an awaited hello says nothing about the round trip time */
        s->rtt = s->rtt == 0 ? rtt : (rtt + 4 * s->rtt) / 5;
        if (sample) s->rtt_samples[s->rtt_n++ % 10] = rtt; /* CSOT minimum RTT: this client's own measurements only */
    }
    s->max_wire = zv_long(hfind(reply, "maxWireVersion"), 0);
    s->max_bson = zv_long(hfind(reply, "maxBsonObjectSize"), 16 * 1024 * 1024);
    s->max_msg = zv_long(hfind(reply, "maxMessageSizeBytes"), SWM_MAX_MESSAGE);
    s->max_batch = zv_long(hfind(reply, "maxWriteBatchSize"), 100000);
    s->session_timeout = zv_long(hfind(reply, "logicalSessionTimeoutMinutes"), -1);
    zval_ptr_dtor(&s->tags);
    if ((v = hfind(reply, "tags")) && Z_TYPE_P(v) == IS_ARRAY) ZVAL_COPY(&s->tags, v); else array_init(&s->tags);
    zval_ptr_dtor(&s->hello);
    ZVAL_COPY(&s->hello, reply);
    zval_ptr_dtor(&s->tv);
    ZVAL_UNDEF(&s->tv);
    if ((v = hfind(reply, "topologyVersion")) && Z_TYPE_P(v) == IS_ARRAY) ZVAL_COPY(&s->tv, v);
    {
        zval *lw = hfind(reply, "lastWrite"), *d;
        s->last_write_ms = 0;
        if (lw && (d = hfind(lw, "lastWriteDate")) && Z_TYPE_P(d) == IS_OBJECT && Z_OBJCE_P(d) == swm_ce_UTCDateTime) {
            s->last_write_ms = Z_LVAL_P(OBJ_PROP_NUM(Z_OBJ_P(d), 0));
        }
    }
    zval_ptr_dtor(&s->hosts);
    array_init(&s->hosts);
    collect_hosts(reply, "hosts", &s->hosts);
    collect_hosts(reply, "passives", &s->hosts);
    collect_hosts(reply, "arbiters", &s->hosts);
    if (s->error) { zend_string_release(s->error); s->error = NULL; }
    s->last_update = swm_now_us();
    /* SDAM "Connection Pool Management": a successful check marks the pool of a data bearing server ready */
    if (c->direct || s->type == SRV_STANDALONE || s->type == SRV_MONGOS || s->type == SRV_RS_PRIMARY || s->type == SRV_RS_SECONDARY) {
        pool_ready(c, s);
    }
    return 1;
}

/* heartbeat events, the new description and ServerDescriptionChanged, after a check (awaited: a streaming hello,
 * whose duration is not a round trip time) */
static void check_finish(swm_client *c, swm_server *s, int ok, zval *reply, swm_error *err, int64_t t0, int64_t hello_rtt,
                         zend_string *prev_sig, zval *prev, zend_bool awaited)
{
    if (prev_sig) {
        zval ev;
        if (ok == SUCCESS) swm_new_sdam_event(&ev, 4, s->host, s->port, NULL, NULL, NULL, swm_now_us() - t0, reply, NULL);
        else swm_new_sdam_event(&ev, 5, s->host, s->port, NULL, NULL, NULL, swm_now_us() - t0, NULL, err);
        if (awaited) swm_sdam_event_awaited(&ev);
        notify_sdam(c, ok == SUCCESS ? "serverheartbeatsucceeded" : "serverheartbeatfailed", &ev);
        zval_ptr_dtor(&ev);
    }
    if (ok == SUCCESS) {
        server_update(c, s, reply, awaited ? -1 : (hello_rtt >= 0 ? hello_rtt : swm_now_us() - t0), !awaited);
    } else {
        /* Server Monitoring spec: a check that timed out also interrupts the connections in use */
        server_set_unknown(c, s, err->msg ? ZSTR_VAL(err->msg) : "unknown error", err->kind == SWM_ERR_TIMEOUT ? 2 : 1);
    }
    if (prev_sig) {
        zend_string *sig = server_signature_str(s);
        if (!zend_string_equals(sig, prev_sig)) {
            zval ev, now;
            server_desc(s, &now);
            swm_new_sdam_event(&ev, 0, s->host, s->port, &c->topology_id, &now, prev, 0, NULL, NULL);
            notify_sdam(c, "serverchanged", &ev);
            zval_ptr_dtor(&ev);
            zval_ptr_dtor(&now);
        }
        zend_string_release(sig);
    }
}

static void heartbeat_started(swm_client *c, swm_server *s, zval *prev, zend_bool awaited)
{
    zval ev;
    server_desc(s, prev);
    swm_new_sdam_event(&ev, 3, s->host, s->port, NULL, NULL, NULL, 0, NULL, NULL);
    if (awaited) swm_sdam_event_awaited(&ev);
    notify_sdam(c, "serverheartbeatstarted", &ev);
    zval_ptr_dtor(&ev);
}

static void server_check(swm_client *c, swm_server *s)
{
    swm_error err;
    zval reply, prev;
    int64_t t0 = swm_now_us();
    int64_t hello_rtt = -1; /* the RTT sample: the hello's round trip alone */
    int ok = FAILURE;
    zend_bool sdam = has_sdam(c);
    zend_string *prev_sig = sdam ? server_signature_str(s) : NULL;
    swm_error_init(&err);
    ZVAL_UNDEF(&reply);
    ZVAL_UNDEF(&prev);
    check_fork(c);
    if (s->monitor && !conn_fits_runtime(s->monitor)) { conn_close(s->monitor); s->monitor = NULL; }
    if (!s->monitor) s->monitor = persist_take_monitor(c, s);
    if (sdam) heartbeat_started(c, s, &prev, 0);
    if (s->monitor) {
        zval cmd;
        swm_conn *m = s->monitor;
        int64_t h0;
        build_hello(c, &cmd, m->legacy_hello, 0, 0);
        h0 = swm_now_us();
        ok = conn_command(c, m, "admin", &cmd, NULL, &reply, NULL, 0, &err);
        hello_rtt = swm_now_us() - h0;
        zval_ptr_dtor(&cmd);
        if (ok == FAILURE || m->broken) {
            if (s->monitor == m) s->monitor = NULL;
            conn_close(m);
            if (Z_TYPE(reply) != IS_UNDEF) { zval_ptr_dtor(&reply); ZVAL_UNDEF(&reply); }
            ok = FAILURE;
            hello_rtt = -1;
            swm_error_clear(&err);
            t0 = swm_now_us();
        }
    }
    if (ok == FAILURE) {
        swm_conn *m = conn_open(c, s, 0, &reply, NULL, &err);
        if (m) {
            if (s->monitor) conn_close(s->monitor);
            s->monitor = m;
            ok = SUCCESS;
            hello_rtt = m->hello_rtt; /* not the connect time */
        }
    }
    check_finish(c, s, ok, &reply, &err, t0, hello_rtt, prev_sig, &prev, 0);
    if (prev_sig) zend_string_release(prev_sig);
    zval_ptr_dtor(&prev);
    zval_ptr_dtor(&reply);
    swm_error_clear(&err);
}

static zend_bool is_rs_member(swm_server *s)
{
    return s->type == SRV_RS_PRIMARY || s->type == SRV_RS_SECONDARY || s->type == SRV_RS_ARBITER
        || s->type == SRV_RS_OTHER || s->type == SRV_RS_GHOST;
}

static void remove_server(swm_server *s)
{
    s->removed = 1;
}

/* ---- SDAM: the topology state machine of the server discovery and monitoring spec, run after every server check */

/* topologyVersion order: -2 not comparable (a missing one, or another process), else -1 / 0 / 1 */
static int tv_compare(zval *a, zval *b)
{
    zval *pa, *pb;
    zend_bool ok;
    int64_t ca, cb;
    if (!a || !b || Z_TYPE_P(a) != IS_ARRAY || Z_TYPE_P(b) != IS_ARRAY) return -2;
    pa = hfind(a, "processId");
    pb = hfind(b, "processId");
    if (!pa || !pb || Z_TYPE_P(pa) != IS_OBJECT || Z_TYPE_P(pb) != IS_OBJECT || Z_OBJCE_P(pa) != swm_ce_ObjectId
        || Z_OBJCE_P(pb) != swm_ce_ObjectId) return -2;
    if (!zend_string_equals_ci(Z_STR_P(OBJ_PROP_NUM(Z_OBJ_P(pa), 0)), Z_STR_P(OBJ_PROP_NUM(Z_OBJ_P(pb), 0)))) return -2;
    if (!hfind(a, "counter") || !hfind(b, "counter")) return -2;
    ca = swm_zval_to_int64(hfind(a, "counter"), &ok);
    cb = swm_zval_to_int64(hfind(b, "counter"), &ok);
    return ca < cb ? -1 : ca > cb ? 1 : 0;
}

/* an ObjectId's hex string, or NULL */
static zend_string *oid_hex(zval *v)
{
    if (!v || Z_TYPE_P(v) != IS_OBJECT || Z_OBJCE_P(v) != swm_ce_ObjectId) return NULL;
    v = OBJ_PROP_NUM(Z_OBJ_P(v), 0);
    return Z_TYPE_P(v) == IS_STRING ? Z_STR_P(v) : NULL;
}

/* null sorts first */
static int oid_compare(zval *a, zval *b)
{
    zend_string *x = oid_hex(a), *y = oid_hex(b);
    int r;
    if (!x || !y) return x ? 1 : y ? -1 : 0;
    r = strcasecmp(ZSTR_VAL(x), ZSTR_VAL(y));
    return r < 0 ? -1 : r > 0;
}

static zend_bool sdam_has_primary(swm_client *c)
{
    for (int i = 0; i < c->nservers; i++) if (!c->servers[i]->removed && c->servers[i]->type == SRV_RS_PRIMARY) return 1;
    return 0;
}

static void sdam_check_if_has_primary(swm_client *c)
{
    if (c->topo == TOPO_RS_WITH_PRIMARY || c->topo == TOPO_RS_NO_PRIMARY) {
        c->topo = sdam_has_primary(c) ? TOPO_RS_WITH_PRIMARY : TOPO_RS_NO_PRIMARY;
    }
}

/* the server's "me" differs from the address it was reached at */
static zend_bool sdam_me_mismatch(swm_server *s)
{
    zval *me = Z_TYPE(s->hello) == IS_ARRAY ? hfind(&s->hello, "me") : NULL;
    return me && Z_TYPE_P(me) == IS_STRING && !zend_string_equals_ci(Z_STR_P(me), s->address);
}

static zend_bool sdam_set_name_mismatch(swm_client *c, swm_server *s)
{
    return !s->set_name || !c->set_name || !zend_string_equals(c->set_name, s->set_name);
}

static void sdam_add_hosts(swm_client *c, swm_server *s)
{
    zval *h;
    if (Z_TYPE(s->hosts) != IS_ARRAY) return;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(s->hosts), h) {
        add_server_address(c, Z_STRVAL_P(h), Z_STRLEN_P(h));
    } ZEND_HASH_FOREACH_END();
}

/* replaces a server's description by an Unknown one, with its own ServerDescriptionChanged event */
static void sdam_reset_server(swm_client *c, swm_server *s, const char *msg)
{
    zend_bool sdam = has_sdam(c);
    zval prev;
    zend_string *prev_sig = NULL;
    if (sdam) { prev_sig = server_signature_str(s); server_desc(s, &prev); }
    server_set_unknown(c, s, msg, 0);
    if (sdam) {
        zend_string *sig = server_signature_str(s);
        if (!zend_string_equals(sig, prev_sig)) {
            zval ev, now;
            server_desc(s, &now);
            swm_new_sdam_event(&ev, 0, s->host, s->port, &c->topology_id, &now, &prev, 0, NULL, NULL);
            notify_sdam(c, "serverchanged", &ev);
            zval_ptr_dtor(&ev);
            zval_ptr_dtor(&now);
        }
        zend_string_release(sig);
        zend_string_release(prev_sig);
        zval_ptr_dtor(&prev);
    }
}

static void sdam_rs_without_primary(swm_client *c, swm_server *s)
{
    if (!c->set_name) c->set_name = zend_string_copy(s->set_name);
    else if (sdam_set_name_mismatch(c, s)) { remove_server(s); return; }
    sdam_add_hosts(c, s);
    /* (the "primary" a member names only makes that server a PossiblePrimary in the spec, a hint for the order of
     * checks this driver does not use: every server is checked in each scan) */
    if (sdam_me_mismatch(s)) remove_server(s);
}

static void sdam_rs_with_primary_from_member(swm_client *c, swm_server *s)
{
    if (sdam_set_name_mismatch(c, s) || sdam_me_mismatch(s)) remove_server(s);
    sdam_check_if_has_primary(c);
}

static void sdam_rs_from_primary(swm_client *c, swm_server *s)
{
    zval *eid, *svz;
    zend_long sv;
    zend_bool has_sv;
    if (!c->set_name) c->set_name = zend_string_copy(s->set_name);
    else if (sdam_set_name_mismatch(c, s)) { remove_server(s); sdam_check_if_has_primary(c); return; }
    eid = hfind(&s->hello, "electionId");
    if (eid && !oid_hex(eid)) eid = NULL;
    svz = hfind(&s->hello, "setVersion");
    has_sv = svz && (Z_TYPE_P(svz) == IS_LONG || Z_TYPE_P(svz) == IS_DOUBLE || Z_TYPE_P(svz) == IS_OBJECT);
    if (has_sv) { zend_bool ok; sv = (zend_long) swm_zval_to_int64(svz, &ok); } else sv = 0;
    if (s->max_wire >= 17) {
        /* MongoDB 6.0+: (electionId, setVersion), electionId first; null sorts first */
        int cmp = oid_compare(eid, Z_TYPE(c->max_election_id) == IS_UNDEF ? NULL : &c->max_election_id);
        if (cmp == 0) cmp = !has_sv ? (c->has_max_set_version ? -1 : 0)
                          : !c->has_max_set_version ? 1 : sv < c->max_set_version ? -1 : sv > c->max_set_version;
        if (cmp < 0) {
            sdam_reset_server(c, s, "stale primary: an older electionId / setVersion than the topology's");
            sdam_check_if_has_primary(c);
            return;
        }
        zval_ptr_dtor(&c->max_election_id);
        if (eid) ZVAL_COPY(&c->max_election_id, eid); else ZVAL_UNDEF(&c->max_election_id);
        c->has_max_set_version = has_sv;
        c->max_set_version = sv;
    } else {
        if (has_sv && eid) {
            if (c->has_max_set_version && Z_TYPE(c->max_election_id) != IS_UNDEF
                && (c->max_set_version > sv || (c->max_set_version == sv && oid_compare(&c->max_election_id, eid) > 0))) {
                sdam_reset_server(c, s, "stale primary: an older setVersion / electionId than the topology's");
                sdam_check_if_has_primary(c);
                return;
            }
            zval_ptr_dtor(&c->max_election_id);
            ZVAL_COPY(&c->max_election_id, eid);
        }
        if (has_sv && (!c->has_max_set_version || sv > c->max_set_version)) {
            c->has_max_set_version = 1;
            c->max_set_version = sv;
        }
    }
    /* there is one primary: any other one is stale */
    for (int i = 0; i < c->nservers; i++) {
        swm_server *o = c->servers[i];
        if (o != s && !o->removed && o->type == SRV_RS_PRIMARY) sdam_reset_server(c, o, "stale primary: another member is primary");
    }
    sdam_add_hosts(c, s);
    /* the primary's member list is authoritative: the servers it does not list go */
    for (int i = 0; i < c->nservers; i++) {
        swm_server *o = c->servers[i];
        zend_bool listed = 0;
        zval *h;
        if (o->removed) continue;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL(s->hosts), h) {
            if (zend_string_equals_ci(Z_STR_P(h), o->address)) { listed = 1; break; }
        } ZEND_HASH_FOREACH_END();
        if (!listed) remove_server(o);
    }
    sdam_check_if_has_primary(c);
}

/* what a new description of s (from a check, or an error) means for the topology */
static void discover(swm_client *c, swm_server *s)
{
    if (c->load_balanced || s->removed) return;
    if (c->direct) {
        c->topo = TOPO_SINGLE;
        /* Single with replicaSet: a server of another set (or none) is not usable */
        if (c->set_name && s->type != SRV_UNKNOWN && (!s->set_name || !zend_string_equals(c->set_name, s->set_name))) {
            sdam_reset_server(c, s, "the server's replica set name differs from replicaSet");
        }
        return;
    }
    switch (c->topo) {
        case TOPO_UNKNOWN:
            if (s->type == SRV_STANDALONE) {
                /* a single seed that is a standalone server: Single, otherwise it is not part of the deployment */
                if (c->nseeds == 1 && c->nservers == 1) c->topo = TOPO_SINGLE; else remove_server(s);
            } else if (s->type == SRV_MONGOS) {
                c->topo = TOPO_SHARDED;
            } else if (s->type == SRV_RS_PRIMARY) {
                c->topo = TOPO_RS_WITH_PRIMARY;
                sdam_rs_from_primary(c, s);
            } else if (s->type == SRV_RS_SECONDARY || s->type == SRV_RS_ARBITER || s->type == SRV_RS_OTHER) {
                c->topo = TOPO_RS_NO_PRIMARY;
                sdam_rs_without_primary(c, s);
            }
            break;
        case TOPO_SHARDED:
            if (s->type != SRV_UNKNOWN && s->type != SRV_MONGOS) remove_server(s);
            break;
        case TOPO_RS_NO_PRIMARY:
            if (s->type == SRV_STANDALONE || s->type == SRV_MONGOS) {
                remove_server(s);
            } else if (s->type == SRV_RS_PRIMARY) {
                c->topo = TOPO_RS_WITH_PRIMARY;
                sdam_rs_from_primary(c, s);
            } else if (s->type == SRV_RS_SECONDARY || s->type == SRV_RS_ARBITER || s->type == SRV_RS_OTHER) {
                sdam_rs_without_primary(c, s);
            }
            break;
        case TOPO_RS_WITH_PRIMARY:
            if (s->type == SRV_STANDALONE || s->type == SRV_MONGOS) {
                remove_server(s);
                sdam_check_if_has_primary(c);
            } else if (s->type == SRV_RS_PRIMARY) {
                sdam_rs_from_primary(c, s);
            } else if (s->type == SRV_RS_SECONDARY || s->type == SRV_RS_ARBITER || s->type == SRV_RS_OTHER) {
                sdam_rs_with_primary_from_member(c, s);
            } else {
                sdam_check_if_has_primary(c);
            }
            break;
        default:
            break;
    }
}

/* SDAM "Error handling": an error on an application connection (not the monitor's). conn_gen: generation of the
 * connection it came from; before_hs: during that connection's handshake; max_wire: the server's wire version. */
/* 1: a state change error ignored as stale with the same topologyVersion as the server's (see below), else 0 */
static int sdam_app_error(swm_client *c, swm_server *s, uint64_t conn_gen, swm_error *err, zend_bool before_hs, zend_long max_wire)
{
    const char *msg = err->msg ? ZSTR_VAL(err->msg) : "error";
    zend_bool network = err->kind == SWM_ERR_NETWORK || (err->kind == SWM_ERR_TIMEOUT && !(err->flags & SWM_ERRF_POOL));
    zend_bool state_change = 0;
    zval *tv = NULL;
    if (c->load_balanced || s->removed || conn_gen < s->generation || (err->flags & SWM_ERRF_POOL_CLEARED)) return 0;
    if (network) {
        /* an operation timeout after the handshake says nothing about the server */
        if (err->kind == SWM_ERR_TIMEOUT && !before_hs) return 0;
        /* backpressure: an overloaded server is not marked unknown, and its pool not cleared */
        if (swm_error_has_label(err, "SystemOverloadedError")) return 0;
        server_mark_unknown(c, s, msg, 1);
        return 0;
    }
    if (err->kind == SWM_ERR_SERVER) {
        /* the code decides; without one, the legacy messages */
        if (err->code) state_change = code_in(err->code, state_change_codes);
        else state_change = strstr(msg, "not master") || strstr(msg, "node is recovering");
    }
    if (!state_change) {
        /* any other error before the handshake completed (authentication among them) */
        if (before_hs) server_mark_unknown(c, s, msg, 1);
        return 0;
    }
    if (Z_TYPE(err->reply) == IS_ARRAY) {
        tv = hfind(&err->reply, "topologyVersion");
        if (!tv) {
            zval *wce = hfind(&err->reply, "writeConcernError");
            if (wce && Z_TYPE_P(wce) == IS_ARRAY) tv = hfind(wce, "topologyVersion");
        }
        if (tv && Z_TYPE_P(tv) != IS_ARRAY) tv = NULL;
    }
    /* stale: the server's description is already as new as the error. One as new (the same topologyVersion) still
     * gets the server checked before a retry selects it: MongoDB 9.0 interrupts operations when it steps down
     * (InterruptedDueToReplStateChange) before it increments its topologyVersion */
    if (tv && tv_compare(tv, &s->tv) != -2 && tv_compare(tv, &s->tv) <= 0) {
        return tv_compare(tv, &s->tv) == 0;
    }
    if (tv) Z_TRY_ADDREF_P(tv);
    /* the pool is cleared when the server shuts down, or before MongoDB 4.2 (which closed the connections) */
    server_mark_unknown(c, s, msg, err->code == 91 || err->code == 11600 || max_wire <= 7);
    if (tv) {
        zval_ptr_dtor(&s->tv);
        ZVAL_COPY_VALUE(&s->tv, tv);
    }
    return 0;
}

/* SDAM "Checking wire protocol compatibility": the wire versions this driver speaks */
#define SWM_MIN_WIRE 8   /* MongoDB 4.2 */
#define SWM_MAX_WIRE 30

/* 1 if every known server speaks a wire version of this driver, else 0 with the reason in buf */
static int topology_compatible(swm_client *c, char *buf, size_t n)
{
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        zend_long minw;
        if (s->removed || s->type == SRV_UNKNOWN || s->type == SRV_LOAD_BALANCER || Z_TYPE(s->hello) != IS_ARRAY) continue;
        minw = zv_long(hfind(&s->hello, "minWireVersion"), 0);
        if (minw > SWM_MAX_WIRE) {
            if (buf) snprintf(buf, n, "Server at %s requires wire version %ld, but this version of async-mongo only supports up to %d",
                              ZSTR_VAL(s->address), (long) minw, SWM_MAX_WIRE);
            return 0;
        }
        if (s->max_wire < SWM_MIN_WIRE) {
            if (buf) snprintf(buf, n, "Server at %s reports wire version %ld, but this version of async-mongo requires at least %d (MongoDB 4.2)",
                              ZSTR_VAL(s->address), (long) s->max_wire, SWM_MIN_WIRE);
            return 0;
        }
    }
    return 1;
}

static void update_topology_type(swm_client *c)
{
    int mongos = 0, rs = 0, primary = 0, standalone = 0, alive = 0;
    zend_long st = -1;
    int j = 0;
    /* compact removed servers */
    for (int i = 0; i < c->nservers; i++) {
        if (c->servers[i]->removed) {
            swm_server *gone = c->servers[i];
            if (has_sdam(c)) emit_server_event(c, 2, "serverclosed", gone);
            pool_close(c, gone);
            if (gone->monitor && !gone->streaming) { conn_close(gone->monitor); gone->monitor = NULL; } /* else its task */
            server_release(gone);
            continue;
        }
        c->servers[j++] = c->servers[i];
    }
    c->nservers = j;
    if (c->load_balanced) { c->topo = TOPO_LOAD_BALANCED; return; } /* the type never changes in load balanced mode */
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        if (s->type == SRV_UNKNOWN) continue;
        alive++;
        if (s->type == SRV_MONGOS) mongos++;
        else if (s->type == SRV_STANDALONE) standalone++;
        else if (is_rs_member(s)) rs++;
        if (s->type == SRV_RS_PRIMARY) primary++;
        if (s->type != SRV_RS_ARBITER && s->type != SRV_RS_GHOST && s->type != SRV_RS_OTHER) {
            if (s->session_timeout < 0) st = -2; /* some data bearing server lacks sessions */
            else if (st != -2 && (st == -1 || s->session_timeout < st)) st = s->session_timeout;
        }
    }
    if (st >= 0) c->session_timeout = st;
    (void) mongos; (void) rs; (void) primary; (void) standalone; (void) alive;
    /* the type itself follows the SDAM state machine (discover()); a primary may have gone */
    if (c->direct) c->topo = TOPO_SINGLE;
    sdam_check_if_has_primary(c);
}

static swm_client *client_by_id(zend_long id);

/* Runs AsyncMongo\Driver\Manager::__swmTask(id, address) concurrently (coroutine / fiber, see swm_runtime.c).
 * address == NULL means "background topology refresh". */
static int spawn_task_kind(swm_client *c, zend_string *address, zend_long kind)
{
    zval args[3];
    int rc;
    ZVAL_LONG(&args[0], c->id);
    if (address) ZVAL_STR_COPY(&args[1], address); else ZVAL_EMPTY_STRING(&args[1]);
    ZVAL_LONG(&args[2], kind);
    rc = swm_rt_spawn("AsyncMongo\\Driver\\Manager::__swmTask", 3, args);
    zval_ptr_dtor(&args[1]);
    return rc;
}

/* kind 0: server check (address) or topology refresh (NULL); 2: streaming monitor, 3: RTT monitor of address */
static int spawn_task(swm_client *c, zend_string *address)
{
    return spawn_task_kind(c, address, 0);
}

/* one server check, then what it taught about the deployment (new hosts, removed ones), then its topology event */
static void maybe_stream(swm_client *c, swm_server *s);

static void server_check_discover(swm_client *c, swm_server *s)
{
    server_check(c, s);
    if (!s->removed && !c->closed) discover(c, s);
    topology_publish(c);
    maybe_stream(c, s);
}

/* SDAM monitoring, once: TopologyOpening, the first TopologyDescriptionChanged (from an "Unknown" description with
 * no servers to the initial one), then ServerOpening for the seeds */
static void topology_open(swm_client *c)
{
    if (!c->topology_opened && has_sdam(c)) {
        zval ev;
        swm_new_sdam_event(&ev, 7, NULL, 0, &c->topology_id, NULL, NULL, 0, NULL, NULL);
        notify_sdam(c, "topologyopening", &ev);
        zval_ptr_dtor(&ev);
        c->topology_opened = 1;
        topology_publish(c);
        for (int i = 0; i < c->nservers; i++) emit_server_event(c, 1, "serveropening", c->servers[i]);
    }
    c->topology_opened = 1;
}

/* load balanced mode: no monitoring, the single seed is the load balancer (a ServerDescriptionChanged from Unknown) */
static void lb_init_servers(swm_client *c)
{
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        /* nothing is known before the first handshake: load balanced mode needs MongoDB 5.0+ and supports sessions
         * (load balancer specification); the handshake replaces these values */
        if (s->session_timeout < 0) s->session_timeout = 30;
        if (s->max_wire < 13) s->max_wire = 13;
        if (s->type != SRV_LOAD_BALANCER) {
            zend_bool sdam = has_sdam(c);
            zval prev;
            if (sdam) server_desc(s, &prev);
            s->type = SRV_LOAD_BALANCER;
            s->last_update = swm_now_us();
            if (s->error) { zend_string_release(s->error); s->error = NULL; }
            if (sdam) {
                zval ev, now;
                server_desc(s, &now);
                swm_new_sdam_event(&ev, 0, s->host, s->port, &c->topology_id, &now, &prev, 0, NULL, NULL);
                notify_sdam(c, "serverchanged", &ev);
                zval_ptr_dtor(&ev);
                zval_ptr_dtor(&now);
                zval_ptr_dtor(&prev);
            }
        }
        pool_ready(c, s); /* no monitoring: the pool is ready from the start */
    }
    c->topo = TOPO_LOAD_BALANCED;
}

static void topology_scan(swm_client *c)
{
    int round;
    if (c->scanning) {
        int64_t deadline = swm_now_us() + c->connect_timeout * 2 + 1000000;
        while (c->scanning && swm_now_us() < deadline) swm_sleep_us(2000);
        return;
    }
    topology_open(c);
    if (c->load_balanced) {
        lb_init_servers(c);
        c->last_scan = swm_now_us();
        topology_publish(c);
        return;
    }
    c->scanning = 1;
    swm_client_addref(c);
    srv_rescan(c);
    for (round = 0; round < 3 && !c->closed; round++) {
        int n = c->nservers, k = 0;
        swm_server **snap = emalloc(sizeof(swm_server *) * (n + 1));
        zend_bool parallel;
        for (int i = 0; i < n; i++) {
            swm_server *s = c->servers[i];
            if (s->removed || (round > 0 && s->last_update != 0)) continue;
            /* its monitor checks it: a wanted check ends the monitor's wait after a failed check */
            if (s->streaming) { s->check_now = 1; continue; }
            server_addref(s);
            snap[k++] = s;
        }
        if (k == 0) { efree(snap); break; }
        parallel = k > 1 && swm_rt_current() != SWM_RT_BLOCKING;
        if (parallel) {
            int64_t deadline;
            for (int i = 0; i < k; i++) {
                c->pending_checks++;
                if (spawn_task(c, snap[i]->address) == FAILURE) {
                    c->pending_checks--;
                    server_check_discover(c, snap[i]);
                }
            }
            deadline = swm_now_us() + c->connect_timeout * 2 + 1000000;
            while (c->pending_checks > 0 && swm_now_us() < deadline) swm_sleep_us(1000);
        } else {
            for (int i = 0; i < k; i++) server_check_discover(c, snap[i]);
        }
        for (int i = 0; i < k; i++) server_release(snap[i]);
        efree(snap);
    }
    update_topology_type(c);
    c->last_scan = swm_now_us();
    c->scanning = 0;
    topology_publish(c);
    swm_client_release(c);
}

/* ============================================= streaming server monitoring */
/* Server Monitoring spec, streaming protocol: in the coroutine and fiber runtimes, a server that reports a
 * topologyVersion (MongoDB 4.4+) gets a monitor task that runs awaitable hellos ({hello, topologyVersion,
 * maxAwaitTimeMS}) back to back on the monitoring connection: the server answers at once when its state changes, after
 * heartbeatFrequencyMS otherwise, so a failover or a step down is seen right away. A second task measures the round
 * trip time every heartbeatFrequencyMS on a connection of its own. Topology scans leave a streaming server to its
 * monitor. Blocking mode polls (single-threaded drivers must), and so does serverMonitoringMode=poll; "auto" polls
 * under ReactPHP, whose event loop cannot run a task that does not keep it alive.
 *
 * The tasks must not keep a finished program running: they stop when the client is closed or no longer used, at
 * shutdown, and under Swoole / OpenSwoole when nothing but them is left (Coroutine\run() returns then); Revolt's
 * watchers of theirs are unreferenced. They check this between slices of their waits. A stopped server goes back to
 * polling, and to streaming at its next check. */

#define MONITOR_SLICE 250000  /* us between checks of whether a monitor must stop */
#define MIN_HEARTBEAT 500000  /* minHeartbeatFrequencyMS */

static int g_monitor_tasks = 0;  /* every client's running monitor and RTT tasks */
static int g_monitor_waits = 0;  /* those of them waiting for a socket right now */

static zend_bool monitor_stop(swm_client *c, swm_server *s)
{
    if (c->closed || s->removed || g_shutting_down || (EG(flags) & EG_FLAGS_IN_SHUTDOWN)) return 1;
    if (c->refcount <= (uint32_t) c->monitor_tasks) return 1; /* nothing but the monitors uses the client */
    return !swm_rt_others_alive(g_monitor_tasks, g_monitor_waits);
}

static zend_bool can_stream(swm_client *c)
{
    int kind;
    if (c->monitor_mode == 2 || c->load_balanced) return 0;
    kind = swm_rt_current();
    if (kind == SWM_RT_BLOCKING) return 0;
    return c->monitor_mode == 1 || kind != SWM_RT_REACT;
}

/* conn_command() of an awaitable hello: waits for the reply in slices, abandoning it when the monitor must stop or
 * the check is cancelled */
static int monitor_await(swm_client *c, swm_conn *conn, swm_error *err)
{
    swm_server *s = conn->server;
    int64_t deadline = swm_now_us() + c->connect_timeout + c->heartbeat;
    for (;;) {
        int64_t left = deadline - swm_now_us();
        int r;
        if (monitor_stop(c, s) || s->cancel_check) {
            conn->broken = 1;
            swm_error_set(err, SWM_ERR_NETWORK, 0, "Monitoring of %s was stopped", ZSTR_VAL(s->address));
            return FAILURE;
        }
        if (left <= 0) {
            conn->broken = 1;
            conn->timed_out = 1;
            swm_error_set(err, SWM_ERR_TIMEOUT, 0, "Socket timed out while reading from %s", ZSTR_VAL(s->address));
            return FAILURE;
        }
        g_monitor_waits++;
        r = swm_rt_readable(conn->stream, MIN(left, MONITOR_SLICE));
        g_monitor_waits--;
        if (r == 1 || r == -2) return SUCCESS; /* -2: no way to wait here, the read waits */
        if (r < 0) {
            conn->broken = 1;
            swm_error_set(err, SWM_ERR_NETWORK, 0, "Monitoring of %s was stopped", ZSTR_VAL(s->address));
            return FAILURE;
        }
    }
}

/* sleeps up to us; wake: until a check is wanted */
static void monitor_sleep(swm_client *c, swm_server *s, int64_t us, zend_bool wake)
{
    int64_t end = swm_now_us() + us;
    for (;;) {
        int64_t left = end - swm_now_us();
        if (left <= 0 || monitor_stop(c, s) || (wake && (s->check_now || s->cancel_check))) return;
        swm_rt_sleep_bg(MIN(left, MONITOR_SLICE));
    }
}

/* one awaitable hello. FAILURE: the connection is gone (closed here); stopped: nothing was learned */
static int awaited_check(swm_client *c, swm_server *s, zend_bool *stopped)
{
    swm_conn *m = s->monitor;
    swm_error err;
    zval cmd, reply, prev, tv;
    int ok;
    int64_t t0 = swm_now_us();
    zend_bool sdam = has_sdam(c);
    zend_string *prev_sig = sdam ? server_signature_str(s) : NULL;
    *stopped = 0;
    swm_error_init(&err);
    ZVAL_UNDEF(&reply);
    ZVAL_UNDEF(&prev);
    if (sdam) heartbeat_started(c, s, &prev, 1);
    build_hello(c, &cmd, m->legacy_hello, 0, 0);
    /* the server wants the counter as a 64-bit integer, which a small PHP int would not be encoded as */
    {
        zval *pid = hfind(&s->tv, "processId"), *cnt = hfind(&s->tv, "counter"), n;
        array_init(&tv);
        if (pid) { Z_TRY_ADDREF_P(pid); add_assoc_zval(&tv, "processId", pid); }
        if (cnt && Z_TYPE_P(cnt) == IS_LONG) swm_new_int64(&n, Z_LVAL_P(cnt)); else if (cnt) ZVAL_COPY(&n, cnt); else swm_new_int64(&n, 0);
        add_assoc_zval(&tv, "counter", &n);
    }
    add_assoc_zval(&cmd, "topologyVersion", &tv);
    add_assoc_long(&cmd, "maxAwaitTimeMS", (zend_long) (c->heartbeat / 1000));
    conn_set_timeout(m, c->connect_timeout + c->heartbeat);
    m->awaiting = 1;
    ok = conn_command(c, m, "admin", &cmd, NULL, &reply, NULL, 0, &err);
    m->awaiting = 0;
    zval_ptr_dtor(&cmd);
    if (ok == SUCCESS && !m->broken) {
        conn_set_timeout(m, c->connect_timeout);
    } else {
        if (s->monitor == m) s->monitor = NULL;
        conn_close(m);
        ok = FAILURE;
        if (monitor_stop(c, s) || s->cancel_check) *stopped = 1;
    }
    if (!*stopped) {
        check_finish(c, s, ok, &reply, &err, t0, -1, prev_sig, &prev, 1);
        if (!s->removed && !c->closed) discover(c, s);
        topology_publish(c);
    }
    if (prev_sig) zend_string_release(prev_sig);
    zval_ptr_dtor(&prev);
    zval_ptr_dtor(&reply);
    swm_error_clear(&err);
    return ok;
}

static void monitor_enter(swm_client *c)
{
    c->monitor_tasks++;
    g_monitor_tasks++;
}

static void monitor_leave(swm_client *c)
{
    c->monitor_tasks--;
    g_monitor_tasks--;
}

/* task kind 2 */
static void stream_monitor(swm_client *c, swm_server *s)
{
    zend_bool sleep_first = 0;
    int64_t last = 0; /* the last regular check */
    monitor_enter(c);
    if (!s->rtt_running) {
        s->rtt_running = 1;
        if (spawn_task_kind(c, s->address, 3) == FAILURE) s->rtt_running = 0;
    }
    while (!monitor_stop(c, s)) {
        if (s->monitor && Z_TYPE(s->tv) == IS_ARRAY && s->type != SRV_UNKNOWN && !s->cancel_check) {
            zend_bool stopped;
            if (awaited_check(c, s, &stopped) == SUCCESS) {
                if (s->type != SRV_UNKNOWN) continue;
            } else if (stopped && !s->cancel_check) {
                break;
            }
            /* the streaming hello failed or was cancelled: a regular check at once (server monitoring spec) */
            sleep_first = 0;
        }
        if (sleep_first) {
            monitor_sleep(c, s, MIN_HEARTBEAT, 0);
            monitor_sleep(c, s, c->heartbeat - MIN_HEARTBEAT, 1);
        } else if (last && swm_now_us() - last < MIN_HEARTBEAT) {
            monitor_sleep(c, s, MIN_HEARTBEAT - (swm_now_us() - last), 0); /* minHeartbeatFrequencyMS */
        }
        if (monitor_stop(c, s)) break;
        s->check_now = 0;
        s->cancel_check = 0;
        last = swm_now_us();
        server_check(c, s);
        if (!s->removed && !c->closed) discover(c, s);
        topology_publish(c);
        sleep_first = s->type == SRV_UNKNOWN || !s->monitor;
        if (!sleep_first && Z_TYPE(s->tv) != IS_ARRAY) break; /* the server cannot stream (before MongoDB 4.4) */
    }
    s->streaming = 0;
    s->cancel_check = 0;
    if (s->monitor && (c->closed || s->removed)) { conn_close(s->monitor); s->monitor = NULL; }
    monitor_leave(c);
}

/* task kind 3: the round trip time, measured with a plain hello every heartbeatFrequencyMS */
static void rtt_monitor(swm_client *c, swm_server *s)
{
    monitor_enter(c);
    while (s->streaming && !monitor_stop(c, s)) {
        swm_error err;
        zval reply;
        int64_t rtt = -1;
        monitor_sleep(c, s, c->heartbeat, 0);
        if (!s->streaming || monitor_stop(c, s)) break;
        swm_error_init(&err);
        ZVAL_UNDEF(&reply);
        if (!s->rtt_conn) {
            swm_conn *m = conn_open(c, s, 0, &reply, NULL, &err);
            if (m) { s->rtt_conn = m; rtt = m->hello_rtt; }
        } else {
            zval cmd;
            int64_t h0 = swm_now_us();
            build_hello(c, &cmd, s->rtt_conn->legacy_hello, 0, 0);
            if (conn_command(c, s->rtt_conn, "admin", &cmd, NULL, &reply, NULL, 0, &err) == SUCCESS && !s->rtt_conn->broken) {
                rtt = swm_now_us() - h0;
            } else {
                conn_close(s->rtt_conn);
                s->rtt_conn = NULL;
            }
            zval_ptr_dtor(&cmd);
        }
        if (rtt >= 0) {
            s->rtt = s->rtt == 0 ? rtt : (rtt + 4 * s->rtt) / 5;
            s->rtt_samples[s->rtt_n++ % 10] = rtt;
        }
        zval_ptr_dtor(&reply);
        swm_error_clear(&err);
    }
    if (s->rtt_conn) { conn_close(s->rtt_conn); s->rtt_conn = NULL; }
    s->rtt_running = 0;
    monitor_leave(c);
}

/* after a successful check: a server that can stream gets its monitor task */
static void maybe_stream(swm_client *c, swm_server *s)
{
    if (s->streaming || s->removed || c->closed || !s->monitor || Z_TYPE(s->tv) != IS_ARRAY || s->type == SRV_UNKNOWN) return;
    if (!can_stream(c) || monitor_stop(c, s)) return;
    s->streaming = 1;
    if (spawn_task_kind(c, s->address, 2) == FAILURE) s->streaming = 0;
}

/* entry point of coroutines spawned by spawn_task() */
void swm_client_task(zend_long id, zend_string *address, zend_long kind)
{
    swm_client *c = client_by_id(id);
    if (!c) return;
    swm_client_addref(c);
    if (kind == 2 || kind == 3) {
        swm_server *s = address ? find_server(c, address) : NULL;
        if (s) {
            server_addref(s);
            if (kind == 2) stream_monitor(c, s); else rtt_monitor(c, s);
            server_release(s);
        }
    } else if (!address || ZSTR_LEN(address) == 0) {
        if (!c->closed) topology_scan(c);
        c->bg_scan = 0;
    } else {
        swm_server *s = find_server(c, address);
        if (s && !c->closed) {
            server_addref(s);
            server_check_discover(c, s);
            server_release(s);
        }
        if (c->pending_checks > 0) c->pending_checks--;
    }
    swm_client_release(c);
}

/* ======================================================= server selection */
static zend_bool tags_match(zval *tagset, zval *server_tags)
{
    zend_string *k;
    zval *v;
    if (Z_TYPE_P(tagset) != IS_ARRAY) return 0;
    ZEND_HASH_FOREACH_STR_KEY_VAL(Z_ARRVAL_P(tagset), k, v) {
        zval *sv;
        if (!k) return 0;
        sv = Z_TYPE_P(server_tags) == IS_ARRAY ? zend_hash_find(Z_ARRVAL_P(server_tags), k) : NULL;
        if (!sv || Z_TYPE_P(sv) != IS_STRING || Z_TYPE_P(v) != IS_STRING || !zend_string_equals(Z_STR_P(sv), Z_STR_P(v))) return 0;
    } ZEND_HASH_FOREACH_END();
    return 1;
}

static swm_server *choose(swm_client *c, swm_server **cand, int n, readpref *rp)
{
    swm_server **sel = cand;
    swm_server **tmp = NULL;
    int ns = n;
    int64_t min_rtt = -1;
    int nwin = 0;
    swm_server *r;
    if (n == 0) return NULL;
    if (rp && rp->tags) {
        zval *set;
        tmp = emalloc(sizeof(swm_server *) * n);
        ns = 0;
        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(rp->tags), set) {
            ns = 0;
            for (int i = 0; i < n; i++) if (tags_match(set, &cand[i]->tags)) tmp[ns++] = cand[i];
            if (ns) break;
        } ZEND_HASH_FOREACH_END();
        sel = tmp;
        if (!ns) { efree(tmp); return NULL; }
    }
    for (int i = 0; i < ns; i++) if (min_rtt < 0 || sel[i]->rtt < min_rtt) min_rtt = sel[i]->rtt;
    {
        swm_server **win = emalloc(sizeof(swm_server *) * ns);
        for (int i = 0; i < ns; i++) if (sel[i]->rtt <= min_rtt + c->local_threshold) win[nwin++] = sel[i];
        r = win[nwin > 1 ? php_mt_rand_range(0, nwin - 1) : 0];
        efree(win);
    }
    if (tmp) efree(tmp);
    return r;
}

/* Server Selection: the candidates without the deprioritized server, into out (may be empty) */
static int drop_avoided(swm_server **cand, int n, zend_string *avoid, swm_server **out)
{
    int m = 0;
    for (int i = 0; i < n; i++) if (!avoid || !zend_string_equals(cand[i]->address, avoid)) out[m++] = cand[i];
    return m;
}

static swm_server *pick(swm_client *c, readpref *rp, zend_bool write)
{
    swm_server *primary = NULL, *r = NULL;
    swm_server **cand;
    int n = 0;
    if (c->nservers == 0) return NULL;
    cand = emalloc(sizeof(swm_server *) * c->nservers);
    switch (c->topo) {
        case TOPO_LOAD_BALANCED:
        case TOPO_SINGLE:
            for (int i = 0; i < c->nservers; i++) {
                if (!c->servers[i]->removed && c->servers[i]->type != SRV_UNKNOWN) { r = c->servers[i]; break; }
            }
            break;
        case TOPO_SHARDED:
            for (int i = 0; i < c->nservers; i++) if (c->servers[i]->type == SRV_MONGOS) cand[n++] = c->servers[i];
            if (rp && rp->avoid) {
                /* deprioritized mongos: another one if there is any (server selection spec) */
                swm_server **f = emalloc(sizeof(swm_server *) * (n + 1));
                int m = drop_avoided(cand, n, rp->avoid, f);
                r = choose(c, f, m, NULL);
                efree(f);
                if (r) break;
            }
            r = choose(c, cand, n, NULL);
            break;
        case TOPO_RS_NO_PRIMARY:
        case TOPO_RS_WITH_PRIMARY:
            for (int i = 0; i < c->nservers; i++) {
                swm_server *s = c->servers[i];
                if (s->removed) continue;
                if (s->type == SRV_RS_PRIMARY) primary = s;
                else if (s->type == SRV_RS_SECONDARY) cand[n++] = s;
            }
            if (write || rp->mode == RP_PRIMARY) { r = primary; break; }
            if (rp->max_staleness > 0 && n > 0) {
                /* Server Selection spec: drop secondaries that are too stale */
                int64_t max_us = (int64_t) rp->max_staleness * 1000000, smax_write = 0;
                int m = 0;
                for (int i = 0; i < n; i++) if (cand[i]->last_write_ms > smax_write) smax_write = cand[i]->last_write_ms;
                for (int i = 0; i < n; i++) {
                    swm_server *x = cand[i];
                    int64_t staleness;
                    if (primary) {
                        staleness = (x->last_update - x->last_write_ms * 1000) - (primary->last_update - primary->last_write_ms * 1000) + c->heartbeat;
                    } else {
                        staleness = (smax_write - x->last_write_ms) * 1000 + c->heartbeat;
                    }
                    if (staleness <= max_us) cand[m++] = x;
                }
                n = m;
            }
            /* server selection spec: select without the deprioritized server first, then again with it */
            for (int pass = rp->avoid ? 0 : 1; pass < 2 && !r; pass++) {
                swm_server **f = emalloc(sizeof(swm_server *) * (n + 1));
                swm_server *p = primary;
                int m = drop_avoided(cand, n, pass == 0 ? rp->avoid : NULL, f);
                if (pass == 0 && p && zend_string_equals(p->address, rp->avoid)) p = NULL;
                switch (rp->mode) {
                    case RP_PRIMARY_PREFERRED: r = p ? p : choose(c, f, m, rp); break;
                    case RP_SECONDARY: r = choose(c, f, m, rp); break;
                    case RP_SECONDARY_PREFERRED: r = choose(c, f, m, rp); if (!r) r = p; break;
                    case RP_NEAREST: if (p) f[m++] = p; r = choose(c, f, m, rp); break;
                    default: break;
                }
                efree(f);
            }
            break;
        default:
            break;
    }
    efree(cand);
    return r;
}

static swm_server *select_server(swm_client *c, readpref *rp, zend_bool write, zend_string *pinned, int64_t op_deadline, swm_error *err)
{
    int64_t deadline = swm_now_us() + c->sst;
    if (op_deadline && op_deadline < deadline) deadline = op_deadline;
    zend_bool force = 0;
    for (;;) {
        swm_server *s;
        if (c->closed) {
            swm_error_set(err, SWM_ERR_LOGIC, 0, "The client has been closed");
            return NULL;
        }
        if (!write && rp->max_staleness > 0 && rp->max_staleness * 1000000 < c->heartbeat + 10000000) {
            swm_error_set(err, SWM_ERR_ARG, 0, "maxStalenessSeconds must be at least heartbeatFrequencyMS + 10 seconds");
            return NULL;
        }
        if (pinned) {
            s = find_server(c, pinned);
            if (s && s->type == SRV_UNKNOWN) s = NULL;
        } else {
            s = c->last_scan ? pick(c, rp, write) : NULL;
        }
        if (force || c->last_scan == 0 || swm_now_us() - c->last_scan >= c->heartbeat) {
            if (s && !force && c->last_scan != 0) {
                /* a usable server is known: refresh in the background instead of blocking this request */
                if (!c->scanning && !c->bg_scan) {
                    c->bg_scan = 1;
                    if (spawn_task(c, NULL) == FAILURE) {
                        /* the scan runs here: it may remove the server just picked (SDAM, SRV polling) */
                        swm_server *keep = s;
                        c->bg_scan = 0;
                        server_addref(keep);
                        topology_scan(c);
                        if (keep->removed) {
                            s = pinned ? find_server(c, pinned) : pick(c, rp, write);
                            if (pinned && s && s->type == SRV_UNKNOWN) s = NULL;
                        }
                        server_release(keep);
                    }
                }
            } else if (!(s && c->scanning)) {
                topology_scan(c);
                if (pinned) {
                    s = find_server(c, pinned);
                    if (s && s->type == SRV_UNKNOWN) s = NULL;
                } else {
                    s = pick(c, rp, write);
                }
            }
        }
        if (c->last_scan && !c->load_balanced) {
            /* SDAM: a server speaking no wire version of this driver makes the whole topology unusable */
            char why[256];
            if (!topology_compatible(c, why, sizeof(why))) {
                swm_error_set(err, SWM_ERR_SELECTION, 0, "%s", why);
                return NULL;
            }
        }
        if (s) {
            server_addref(s);
            return s;
        }
        if (swm_now_us() >= deadline) {
            smart_str msg = {0};
            smart_str_appends(&msg, "No suitable servers found");
            if (pinned) { smart_str_appends(&msg, " (pinned to "); smart_str_append(&msg, pinned); smart_str_appendc(&msg, ')'); }
            smart_str_appends(&msg, " for ");
            smart_str_appends(&msg, write ? "write" : rp_names[rp->mode]);
            smart_str_appends(&msg, ", topology ");
            smart_str_appends(&msg, topo_names[c->topo]);
            smart_str_appends(&msg, ":");
            for (int i = 0; i < c->nservers; i++) {
                swm_server *x = c->servers[i];
                smart_str_appends(&msg, " [");
                smart_str_append(&msg, x->address);
                smart_str_appends(&msg, " ");
                smart_str_appends(&msg, srv_type_names[x->type]);
                if (x->error) { smart_str_appends(&msg, ": "); smart_str_append(&msg, x->error); }
                smart_str_appendc(&msg, ']');
            }
            smart_str_0(&msg);
            swm_error_set(err, SWM_ERR_SELECTION, 0, "%s", ZSTR_VAL(msg.s));
            smart_str_free(&msg);
            return NULL;
        }
        swm_sleep_us(MIN(500000, deadline - swm_now_us()));
        force = 1;
    }
}

/* ============================================================= connection */
/* One connection per server, like ext-mongodb (pool Manager objects yourself if you need more). The tasks of a client
 * share it through a fair FIFO wait queue: a checkout takes it when it is available, establishes it when there is
 * none, and waits for it otherwise. Its life follows the SDAM-driven states of the CMAP spec: "paused" until the
 * server's first successful check, "ready" afterwards and "paused" again when cleared; a generation that makes the
 * connection stale on clear; optional interruption of the connection in use.
 * Everything runs on one thread: the tasks are coroutines / fibers, which only switch inside I/O, sleeps and
 * swm_rt_park(), so the state needs no locks; a waiting checkout parks on a runtime handle (Channel / Suspension /
 * Deferred) and is woken by whoever gives the connection back. */

/* identity of the running task (coroutine, Fiber or the main script): the first segment of its VM stack, which the
 * coroutine runtimes and Fibers each allocate for themselves */
static void *task_id(void)
{
    zend_vm_stack p = EG(vm_stack);
    while (p && p->prev) p = p->prev;
    return p;
}

/* ---- wait queue */
static void wq_push(swm_server *s, swm_waiter *w)
{
    w->next = NULL;
    w->prev = s->wq_tail;
    if (s->wq_tail) s->wq_tail->next = w; else s->wq_head = w;
    s->wq_tail = w;
    s->wq_len++;
}

static void wq_remove(swm_server *s, swm_waiter *w)
{
    if (w->prev) w->prev->next = w->next; else s->wq_head = w->next;
    if (w->next) w->next->prev = w->prev; else s->wq_tail = w->prev;
    w->next = w->prev = NULL;
    s->wq_len--;
}

static void waiter_wake(swm_waiter *w)
{
    if (Z_TYPE(w->parker) != IS_UNDEF) swm_rt_unpark(&w->parker);
    else w->permit = 1;
}

/* what the head of the queue waits for may have changed (the connection came back or was closed) */
static void wq_wake_head(swm_server *s)
{
    if (s->wq_head) waiter_wake(s->wq_head);
}

/* clear / close: every waiter fails right away. Only the head is woken here: a wake-up may switch to the woken task
 * at once (Swoole's Channel::push does), which then changes the queue; each failing waiter wakes the next one. */
static void wq_fail_all(swm_server *s)
{
    for (swm_waiter *w = s->wq_head; w; w = w->next) w->cleared = 1;
    wq_wake_head(s);
}

/* ---- the connection */
/* interrupt (clear with interruptInUseConnections): shut the socket down so the I/O in progress fails at once; the
 * owner sees conn->interrupted and reports a retryable PoolClearedError */
static void conn_interrupt(swm_conn *conn)
{
    php_socket_t fd = conn_fd(conn);
    conn->interrupted = 1;
    conn->broken = 1;
    if (fd >= 0) (void) shutdown(fd, SHUT_RDWR);
}

static void conn_list_add(swm_server *s, swm_conn *conn)
{
    conn->lprev = NULL;
    conn->lnext = s->conns;
    if (s->conns) s->conns->lprev = conn;
    s->conns = conn;
    conn->listed = 1;
}

static void conn_list_del(swm_server *s, swm_conn *conn)
{
    if (!conn->listed) return;
    if (conn->lprev) conn->lprev->lnext = conn->lnext; else s->conns = conn->lnext;
    if (conn->lnext) conn->lnext->lprev = conn->lprev;
    conn->lnext = conn->lprev = NULL;
    conn->listed = 0;
}

/* closes the server's connection, which is neither available nor in use. A connection cursors or transactions are
 * still pinned to (load balanced) loses its socket now and its memory on the last unpin. */
static void pool_close_conn(swm_client *c, swm_server *s, swm_conn *conn)
{
    (void) c;
    conn_list_del(s, conn);
    s->total--;
    if (conn->pins > 0) {
        if (conn->abandon && conn->stream) conn_abandon_fd(conn);
        if (conn->stream) {
            if (conn->persist_id) php_stream_pclose(conn->stream); else php_stream_close(conn->stream);
            conn->stream = NULL;
        }
        conn->broken = 1;
        conn->detached = 1;
    } else {
        conn_close(conn);
    }
    wq_wake_head(s);
}

static void avail_push(swm_server *s, swm_conn *conn)
{
    if (s->idle_count == s->idle_cap) {
        s->idle_cap = s->idle_cap ? s->idle_cap * 2 : 2;
        s->idle = erealloc(s->idle, sizeof(swm_conn *) * s->idle_cap);
    }
    s->idle[s->idle_count++] = conn;
    conn->available = 1;
}

static zend_bool conn_alive(swm_conn *conn)
{
    /* 0: poll without waiting. -1 would wait up to the socket timeout (default_socket_timeout when none is set) */
    return php_stream_set_option(conn->stream, PHP_STREAM_OPTION_CHECK_LIVENESS, 0, NULL) != PHP_STREAM_OPTION_RETURN_ERR;
}

/* whether the available connection must not be used any more */
static zend_bool conn_perished(swm_server *s, swm_conn *conn)
{
    if (conn->broken || conn->interrupted) return 1;
    /* a cleared generation (a state change error in load balanced mode, CMAP: closed when checked in) does not end a
     * connection a cursor or transaction is pinned to: the retry of a commit goes over it. It goes once unpinned. */
    if (conn_stale(s, conn) && conn->pins == 0) return 1;
    if (!conn_fits_runtime(conn)) return 1; /* opened before / outside the Swoole coroutines */
    /* a connection the server (or a proxy) dropped while it was idle: cheaper to notice here than on use */
    return swm_now_us() - conn->last_used > 1000000 && !conn_alive(conn);
}

static void pool_clear(swm_client *c, swm_server *s, zend_bool interrupt);

/* fork: in a child process every inherited connection is abandoned and every server cleared */
static void check_fork(swm_client *c)
{
    pid_t pid = getpid();
    if (c->pid == pid) return;
    c->pid = pid;
    c->sess_count = 0; /* server sessions may be in use by the parent */
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        for (swm_conn *x = s->conns; x; x = x->lnext) x->abandon = 1;
        if (s->monitor) {
            s->monitor->abandon = 1;
            conn_close(s->monitor);
            s->monitor = NULL;
        }
        if (s->pool_state != POOL_CLOSED) {
            pool_clear(c, s, 0);
            /* the parent's server state may be anything by now: check again before use */
            s->last_update = 0;
        }
    }
    c->last_scan = 0;
}

/* SDAM "Application errors" for a connection that failed during its handshake: mark the server unknown and clear it,
 * unless the error is stale (an older generation), came from overload (backpressure labels), is the clear's own
 * interruption, or the topology is load balanced. */
static void pool_handshake_error(swm_client *c, swm_server *s, uint64_t generation, swm_error *err)
{
    err->flags |= SWM_ERRF_HANDSHAKE;
    if (swm_error_has_label(err, "SystemOverloadedError")) return;
    sdam_app_error(c, s, generation, err, 1, s->max_wire);
}

/* Creates and establishes the connection ("pending" until then) for the checkout that asked for it. */
static swm_conn *pool_establish(swm_client *c, swm_server *s, swm_error *err)
{
    swm_pending p;
    swm_conn *conn;
    memset(&p, 0, sizeof(p));
    p.id = ++s->next_conn_id;
    p.generation = s->generation;
    p.created = swm_now_us();
    p.next = s->pend;
    if (s->pend) s->pend->prev = &p;
    s->pend = &p;
    s->pending++;
    s->total++;
    conn = conn_open(c, s, 1, NULL, &p, err);
    if (p.prev) p.prev->next = p.next; else s->pend = p.next;
    if (p.next) p.next->prev = p.prev;
    s->pending--;
    if (!conn) {
        s->total--;
        pool_handshake_error(c, s, p.generation, err);
        wq_wake_head(s);
        return NULL;
    }
    conn->id = p.id;
    conn->generation = p.generation;
    conn->last_used = swm_now_us();
    conn_list_add(s, conn);
    return conn;
}

static void pool_ready(swm_client *c, swm_server *s)
{
    if (s->pool_state != POOL_PAUSED) return;
    s->pool_state = POOL_READY;
    persist_adopt(c, s);
}

static void pool_clear(swm_client *c, swm_server *s, zend_bool interrupt)
{
    uint64_t old = s->generation;
    s->generation++;
    if (s->pool_state == POOL_CLOSED) return;
    s->pool_state = POOL_PAUSED;
    if (interrupt) {
        for (swm_conn *x = s->conns; x; x = x->lnext) {
            if (!x->available && x->generation <= old && !x->interrupted) conn_interrupt(x);
        }
        for (swm_pending *p = s->pend; p; p = p->next) {
            if (p->generation <= old && !p->interrupted) {
                p->interrupted = 1;
                if (p->conn) conn_interrupt(p->conn);
            }
        }
    }
    wq_fail_all(s);
    /* a stale available connection is closed now rather than on its next checkout */
    while (s->idle_count > 0) {
        swm_conn *x = s->idle[--s->idle_count];
        x->available = 0;
        pool_close_conn(c, s, x);
    }
}

/* load balanced: clear what belongs to one serviceId (a network or state change error on one of its connections).
 * The server is never paused; a connection in use is closed when it comes back. */
static void pool_clear_service(swm_client *c, swm_server *s, swm_conn *conn)
{
    zval g;
    int kept = 0;
    if (!conn->svc_key) return;
    if (!s->svc_gens) { ALLOC_HASHTABLE(s->svc_gens); zend_hash_init(s->svc_gens, 4, NULL, NULL, 0); }
    ZVAL_LONG(&g, (zend_long) (svc_generation(s, conn->svc_key) + 1));
    zend_hash_update(s->svc_gens, conn->svc_key, &g);
    for (int i = 0; i < s->idle_count; i++) {
        swm_conn *x = s->idle[i];
        if (conn_stale(s, x) && x->pins == 0) { /* a pinned one goes once unpinned (conn_perished) */
            x->available = 0;
            pool_close_conn(c, s, x);
        } else {
            s->idle[kept++] = x;
        }
    }
    s->idle_count = kept;
}

static void pool_close(swm_client *c, swm_server *s)
{
    if (s->pool_state == POOL_CLOSED) return;
    s->pool_state = POOL_CLOSED;
    while (s->idle_count > 0) {
        swm_conn *x = s->idle[--s->idle_count];
        x->available = 0;
        pool_close_conn(c, s, x);
    }
    wq_fail_all(s);
}

/* Takes the server's connection, establishing it if there is none and waiting while another task uses it.
 * op_deadline: timeoutMS (CSOT) of the operation, 0: wait as long as it takes. */
static swm_conn *pool_checkout(swm_client *c, swm_server *s, int64_t op_deadline, swm_error *err)
{
    swm_waiter w;
    swm_conn *conn = NULL;
    const char *fail = NULL;
    void *me = task_id();
    memset(&w, 0, sizeof(w));
    ZVAL_UNDEF(&w.parker);
    if (s->pool_state == POOL_READY) wq_push(s, &w);
    for (;;) {
        if (s->pool_state != POOL_READY || w.cleared) {
            fail = s->pool_state == POOL_CLOSED ? "poolClosed" : "connectionError";
            break;
        }
        if (s->wq_head == &w) {
            while (!conn && s->idle_count > 0) {
                swm_conn *x = s->idle[--s->idle_count];
                x->available = 0;
                if (conn_perished(s, x)) pool_close_conn(c, s, x);
                else conn = x;
            }
            if (conn) {
                wq_remove(s, &w);
                break;
            }
            if (s->total == 0) {
                wq_remove(s, &w);
                s->holder = me;
                conn = pool_establish(c, s, err);
                if (!conn) {
                    s->holder = NULL;
                    zval_ptr_dtor(&w.parker);
                    return NULL;
                }
                return conn;
            }
            /* the connection is in use: by this very task (a command run from a callback, e.g. a subscriber, of a
             * command in progress), waiting would never end */
            if (s->holder == me) { fail = "reentrant"; break; }
        }
        {
            int64_t now = swm_now_us(), left = op_deadline ? op_deadline - now : 0;
            int r;
            if (op_deadline && left <= 0) { fail = "timeout"; break; }
            if (w.permit) { w.permit = 0; continue; }
            /* the task cannot be suspended here (a destructor run by the cycle collector before PHP 8.4, under an
             * event loop on Fibers): polling would hold the whole loop, and the task that has the connection would
             * never give it back. Fail at once. */
            if (!swm_rt_can_suspend()) { fail = "noWait"; break; }
            if (Z_TYPE(w.parker) == IS_UNDEF && swm_rt_parker_new(&w.parker) == FAILURE) ZVAL_UNDEF(&w.parker);
            r = Z_TYPE(w.parker) != IS_UNDEF ? swm_rt_park(&w.parker, left) : -2;
            if (r == -2) swm_sleep_us(op_deadline ? MIN(1000, left) : 1000); /* no way to suspend: poll (blocking runtime) */
            else if (r == -1) { fail = "connectionError"; break; } /* the task is being cancelled */
        }
    }
    zval_ptr_dtor(&w.parker);
    if (w.next || w.prev || s->wq_head == &w) {
        zend_bool wake = s->wq_head == &w || w.cleared;
        wq_remove(s, &w);
        if (wake) wq_wake_head(s); /* the new head, or the next waiter to fail after a clear */
    }
    if (fail) {
        if (!strcmp(fail, "timeout")) {
            swm_error_set(err, SWM_ERR_TIMEOUT, 0, "Timed out while waiting for the connection to %s", ZSTR_VAL(s->address));
            err->flags |= SWM_ERRF_POOL;
        } else if (!strcmp(fail, "noWait")) {
            swm_error_set(err, SWM_ERR_TIMEOUT, 0, "Cannot wait for the connection to %s here: no Fiber switch is "
                          "allowed (a destructor called by the cycle collector?)", ZSTR_VAL(s->address));
            err->flags |= SWM_ERRF_POOL | SWM_ERRF_NO_WAIT;
        } else if (!strcmp(fail, "reentrant")) {
            swm_error_set(err, SWM_ERR_LOGIC, 0, "Cannot run a command on %s from inside a callback of a command on the "
                          "same connection (e.g. a monitoring subscriber): it would wait for itself", ZSTR_VAL(s->address));
            err->flags |= SWM_ERRF_POOL;
        } else if (!strcmp(fail, "poolClosed")) {
            swm_error_set(err, SWM_ERR_NETWORK, 0, "Attempted to use the connection to %s after it was closed", ZSTR_VAL(s->address));
            err->flags |= SWM_ERRF_POOL;
        } else {
            swm_error_set(err, SWM_ERR_NETWORK, 0, "Connection to %s was cleared because another operation failed",
                          ZSTR_VAL(s->address));
            err->flags |= SWM_ERRF_POOL_CLEARED;
        }
        return NULL;
    }
    s->holder = me;
    return conn;
}

static void pool_checkin(swm_client *c, swm_server *s, swm_conn *conn)
{
    s->holder = NULL;
    if (conn->broken || conn->interrupted || (conn_stale(s, conn) && conn->pins == 0) /* see conn_perished */
        || s->pool_state == POOL_CLOSED || s->removed || c->closed) {
        pool_close_conn(c, s, conn);
        return;
    }
    conn->last_used = swm_now_us();
    avail_push(s, conn);
    wq_wake_head(s);
}

/* ---- SDAM spec test runner hook (Manager::__swmSdam): feeds hello replies and application errors to the topology
 * without any I/O, and reports its state (server-discovery-and-monitoring tests: rs, single, sharded, errors) */
static void sdam_test_state(swm_client *c, zval *ret)
{
    zval servers;
    zend_long lst = -1;
    zend_bool lst_null = 0, any_data = 0;
    array_init(ret);
    array_init(&servers);
    update_topology_type(c);
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        zval d, pool, *v;
        if (s->removed) continue;
        array_init(&d);
        add_assoc_string(&d, "type", (char *) srv_type_names[s->type]);
        if (s->set_name && s->type != SRV_UNKNOWN) add_assoc_str(&d, "setName", zend_string_copy(s->set_name)); else add_assoc_null(&d, "setName");
        if (s->type != SRV_UNKNOWN && (v = hfind(&s->hello, "setVersion"))) { Z_TRY_ADDREF_P(v); add_assoc_zval(&d, "setVersion", v); } else add_assoc_null(&d, "setVersion");
        if (s->type != SRV_UNKNOWN && (v = hfind(&s->hello, "electionId"))) { Z_TRY_ADDREF_P(v); add_assoc_zval(&d, "electionId", v); } else add_assoc_null(&d, "electionId");
        if (Z_TYPE(s->tv) == IS_ARRAY) { Z_ADDREF(s->tv); add_assoc_zval(&d, "topologyVersion", &s->tv); } else add_assoc_null(&d, "topologyVersion");
        if (s->type != SRV_UNKNOWN) {
            /* as reported by the server (load balanced mode assumes sessions before any handshake) */
            if ((v = hfind(&s->hello, "logicalSessionTimeoutMinutes")) && Z_TYPE_P(v) == IS_LONG) add_assoc_long(&d, "logicalSessionTimeoutMinutes", Z_LVAL_P(v));
            else add_assoc_null(&d, "logicalSessionTimeoutMinutes");
            add_assoc_long(&d, "maxWireVersion", s->max_wire);
        }
        add_assoc_bool(&d, "pool_ready", s->pool_state == POOL_READY);
        array_init(&pool);
        add_assoc_long(&pool, "generation", (zend_long) s->generation);
        add_assoc_zval(&d, "pool", &pool);
        add_assoc_zval(&servers, ZSTR_VAL(s->address), &d);
        /* logicalSessionTimeoutMinutes of the topology: the smallest of the data bearing servers, null if one has none */
        if (s->type == SRV_STANDALONE || s->type == SRV_MONGOS || s->type == SRV_RS_PRIMARY || s->type == SRV_RS_SECONDARY) {
            any_data = 1;
            if (s->session_timeout < 0) lst_null = 1;
            else if (lst < 0 || s->session_timeout < lst) lst = s->session_timeout;
        }
    }
    add_assoc_string(ret, "topologyType", (char *) topo_names[c->topo]);
    if (c->set_name) add_assoc_str(ret, "setName", zend_string_copy(c->set_name)); else add_assoc_null(ret, "setName");
    if (c->has_max_set_version) add_assoc_long(ret, "maxSetVersion", c->max_set_version); else add_assoc_null(ret, "maxSetVersion");
    if (Z_TYPE(c->max_election_id) != IS_UNDEF) { Z_ADDREF(c->max_election_id); add_assoc_zval(ret, "maxElectionId", &c->max_election_id); }
    else add_assoc_null(ret, "maxElectionId");
    if (any_data && !lst_null && lst >= 0) add_assoc_long(ret, "logicalSessionTimeoutMinutes", lst); else add_assoc_null(ret, "logicalSessionTimeoutMinutes");
    add_assoc_bool(ret, "compatible", topology_compatible(c, NULL, 0));
    add_assoc_zval(ret, "servers", &servers);
}

void swm_client_sdam_test(swm_client *c, zend_string *op, zval *arg, zval *ret, swm_error *err)
{
    ZVAL_NULL(ret);
    if (zend_string_equals_literal(op, "open")) {
        /* what the first server selection does before any check: the opening events, the load balancer */
        topology_open(c);
        if (c->load_balanced) { lb_init_servers(c); topology_publish(c); }
        return;
    }
    topology_open(c);
    if (zend_string_equals_literal(op, "state")) {
        sdam_test_state(c, ret);
        return;
    }
    if (!arg || Z_TYPE_P(arg) != IS_ARRAY) { swm_error_set(err, SWM_ERR_ARG, 0, "array expected"); return; }
    if (zend_string_equals_literal(op, "response")) {
        /* [address, hello]: an empty hello is a network error */
        zval *a = zend_hash_index_find(Z_ARRVAL_P(arg), 0), *h = zend_hash_index_find(Z_ARRVAL_P(arg), 1);
        swm_server *s;
        if (!a || Z_TYPE_P(a) != IS_STRING || !h || Z_TYPE_P(h) != IS_ARRAY) { swm_error_set(err, SWM_ERR_ARG, 0, "[address, hello] expected"); return; }
        s = find_server(c, Z_STR_P(a));
        if (!s) return; /* not (or no longer) part of the topology */
        server_addref(s);
        {
            /* as server_check(): a ServerDescriptionChanged when the description differs */
            zend_bool sdam = has_sdam(c), applied = 1;
            zend_string *prev_sig = sdam ? server_signature_str(s) : NULL;
            zval prev;
            if (sdam) server_desc(s, &prev);
            if (zend_hash_num_elements(Z_ARRVAL_P(h)) == 0) server_set_unknown(c, s, "network error", 1);
            else applied = server_update(c, s, h, 1000, 1);
            if (sdam) {
                zend_string *sig = server_signature_str(s);
                if (!zend_string_equals(sig, prev_sig)) {
                    zval ev, now;
                    server_desc(s, &now);
                    swm_new_sdam_event(&ev, 0, s->host, s->port, &c->topology_id, &now, &prev, 0, NULL, NULL);
                    notify_sdam(c, "serverchanged", &ev);
                    zval_ptr_dtor(&ev);
                    zval_ptr_dtor(&now);
                }
                zend_string_release(sig);
                zend_string_release(prev_sig);
                zval_ptr_dtor(&prev);
            }
            if (applied) discover(c, s);
        }
        update_topology_type(c);
        topology_publish(c);
        server_release(s);
        return;
    }
    if (zend_string_equals_literal(op, "appError")) {
        /* {address, generation?, maxWireVersion, when, type: command | network | timeout, response?} */
        zval *a = hfind(arg, "address"), *g = hfind(arg, "generation"), *w = hfind(arg, "when"), *t = hfind(arg, "type");
        zval *r = hfind(arg, "response");
        swm_server *s = a && Z_TYPE_P(a) == IS_STRING ? find_server(c, Z_STR_P(a)) : NULL;
        swm_error e;
        if (!s) return;
        swm_error_init(&e);
        if (t && Z_TYPE_P(t) == IS_STRING && zend_string_equals_literal(Z_STR_P(t), "network")) {
            swm_error_set(&e, SWM_ERR_NETWORK, 0, "network error");
        } else if (t && Z_TYPE_P(t) == IS_STRING && zend_string_equals_literal(Z_STR_P(t), "timeout")) {
            swm_error_set(&e, SWM_ERR_TIMEOUT, 0, "network timeout");
        } else {
            zval *code = r ? hfind(r, "code") : NULL, *msg = r ? hfind(r, "errmsg") : NULL;
            if (r && reply_ok(r) && hfind(r, "writeConcernError")) {
                zval *wce = hfind(r, "writeConcernError");
                code = hfind(wce, "code");
                msg = hfind(wce, "errmsg");
            }
            swm_error_set(&e, SWM_ERR_SERVER, zv_long(code, 0), "%s", msg && Z_TYPE_P(msg) == IS_STRING ? Z_STRVAL_P(msg) : "");
            if (r) ZVAL_COPY(&e.reply, r);
        }
        server_addref(s);
        if (w && Z_TYPE_P(w) == IS_STRING && zend_string_equals_literal(Z_STR_P(w), "beforeHandshakeCompletes")) {
            /* as conn_open(): network errors while connecting get the backpressure labels */
            add_backpressure_labels(&e);
            pool_handshake_error(c, s, g ? (uint64_t) zv_long(g, 0) : s->generation, &e);
        } else {
            sdam_app_error(c, s, g ? (uint64_t) zv_long(g, 0) : s->generation, &e, 0, zv_long(hfind(arg, "maxWireVersion"), s->max_wire));
        }
        discover(c, s);
        update_topology_type(c);
        topology_publish(c);
        server_release(s);
        swm_error_clear(&e);
        return;
    }
    swm_error_set(err, SWM_ERR_ARG, 0, "unknown operation %s", ZSTR_VAL(op));
}

/* ============================================ persistence across requests */
/* PHP-FPM, Apache mod_php, php -S, ...: a PHP process serves request after request, and every request would otherwise
 * pay for a TCP (+TLS) connect, the hello handshake, authentication and a topology scan. Like ext-mongodb, async-mongo
 * keeps them in the process: at the end of a request the idle pool connections are parked (their sockets are
 * persistent PHP streams that outlive the request) together with a snapshot of the topology; the next client built
 * with the same URI, URI options and driver options in that process adopts both. Only for the blocking runtime (there
 * is no event loop in such a SAPI), not under ZTS (per-thread stores would be needed), not for load balanced
 * topologies, and never in the CLI, where a process runs one script. driverOptions['disableClientPersistence'] = true
 * turns it off for a client. */
#ifndef ZTS
typedef struct {
    char *pid;              /* persistent stream id */
    int compressor;
    zend_long server_conn_id;
    zend_bool legacy_hello;
    int64_t last_used;
} swm_parked_conn;

typedef struct {
    int n, cap;
    swm_parked_conn *v;
} swm_parked_list;

typedef struct {
    char *address;
    char *hello;            /* BSON */
    size_t hello_len;
    int64_t rtt;
} swm_snap_server;

typedef struct {
    int64_t at;             /* oldest server check in the snapshot */
    int n;
    swm_snap_server *v;
} swm_snap;

static HashTable g_parked;  /* "<key>|<address>" -> swm_parked_list* */
static HashTable g_snaps;   /* "<key>" -> swm_snap* */
static zend_bool g_persist_ready = 0;
static pid_t g_persist_pid = 0;
static zend_ulong g_persist_seq = 0;

static void parked_list_free(zval *zv)
{
    swm_parked_list *l = Z_PTR_P(zv);
    for (int i = 0; i < l->n; i++) pefree(l->v[i].pid, 1);
    if (l->v) pefree(l->v, 1);
    pefree(l, 1);
}

static void snap_free_ptr(swm_snap *sn)
{
    for (int i = 0; i < sn->n; i++) { pefree(sn->v[i].address, 1); pefree(sn->v[i].hello, 1); }
    if (sn->v) pefree(sn->v, 1);
    pefree(sn, 1);
}

static void snap_free(zval *zv) { snap_free_ptr(Z_PTR_P(zv)); }

static void persist_store_init(void)
{
    pid_t pid = getpid();
    if (g_persist_ready && g_persist_pid != pid) {
        /* forked: the entries belong to the parent (their streams too) */
        zend_hash_clean(&g_parked);
        zend_hash_clean(&g_snaps);
    }
    g_persist_pid = pid;
    if (g_persist_ready) return;
    zend_hash_init(&g_parked, 8, NULL, parked_list_free, 1);
    zend_hash_init(&g_snaps, 8, NULL, snap_free, 1);
    g_persist_ready = 1;
}

/* module shutdown (the streams themselves are closed with the persistent resource list) */
void swm_client_persist_free(void)
{
    if (!g_persist_ready) return;
    zend_hash_destroy(&g_parked);
    zend_hash_destroy(&g_snaps);
    g_persist_ready = 0;
}

static zend_bool serialize_into(smart_str *buf, zval *v)
{
    php_serialize_data_t vh;
    swm_exc_park_t exc;
    if (!v) { smart_str_appends(buf, "N;"); return 1; }
    swm_exc_park(&exc);
    PHP_VAR_SERIALIZE_INIT(vh);
    php_var_serialize(buf, v, &vh);
    PHP_VAR_SERIALIZE_DESTROY(vh);
    if (EG(exception)) { zend_clear_exception(); swm_exc_unpark(&exc); return 0; } /* closures and such: no persistence */
    swm_exc_unpark(&exc);
    return 1;
}

/* decides whether the client persists and computes its key: md5(uri, uri options, driver options) */
static void persist_setup(swm_client *c, zend_string *uri, zval *uri_options, zval *driver_options)
{
    smart_str buf = {0};
    PHP_MD5_CTX ctx;
    unsigned char digest[16];
    char hex[33];
    zval *off = driver_options && Z_TYPE_P(driver_options) == IS_ARRAY ? hfind(driver_options, "disableClientPersistence") : NULL;
    if (off && zend_is_true(off)) return;
    if (!sapi_module.name || !strcmp(sapi_module.name, "cli") || !strcmp(sapi_module.name, "phpdbg")) return;
    if (c->load_balanced || swm_rt_current() != SWM_RT_BLOCKING) return;
    smart_str_append(&buf, uri);
    smart_str_appendc(&buf, '\0');
    if (!serialize_into(&buf, uri_options) || (smart_str_appendc(&buf, '\0'), !serialize_into(&buf, driver_options))) {
        smart_str_free(&buf);
        return;
    }
    smart_str_0(&buf);
    PHP_MD5Init(&ctx);
    PHP_MD5Update(&ctx, ZSTR_VAL(buf.s), ZSTR_LEN(buf.s));
    PHP_MD5Final(digest, &ctx);
    make_digest_ex(hex, digest, 16);
    smart_str_free(&buf);
    c->persist_key = zend_string_init(hex, 32, 0);
    persist_store_init();
}

/* persistent stream id for a new pool connection, NULL: an ordinary stream */
static zend_string *persist_stream_id(swm_client *c, swm_server *s)
{
    if (!c->persist_key || swm_rt_current() != SWM_RT_BLOCKING || opt(c, "proxyhost")) return NULL;
    return zend_strpprintf(0, "async_mongo/%s/%s/%lu", ZSTR_VAL(c->persist_key), ZSTR_VAL(s->address), (unsigned long) ++g_persist_seq);
}

/* monitor: the server's monitoring connection (no authentication) is kept apart from the pool's */
static zend_string *parked_key(swm_client *c, swm_server *s, zend_bool monitor)
{
    return zend_strpprintf(0, "%s|%s%s", ZSTR_VAL(c->persist_key), ZSTR_VAL(s->address), monitor ? "|m" : "");
}

static swm_parked_list *parked_list(swm_client *c, swm_server *s, zend_bool monitor, zend_bool create)
{
    zend_string *pk = parked_key(c, s, monitor);
    swm_parked_list *l = zend_hash_str_find_ptr(&g_parked, ZSTR_VAL(pk), ZSTR_LEN(pk));
    if (!l && create) {
        l = pecalloc(1, sizeof(*l), 1);
        zend_hash_str_update_ptr(&g_parked, ZSTR_VAL(pk), ZSTR_LEN(pk), l); /* persistent key copy */
    }
    zend_string_release(pk);
    return l;
}

static void parked_add(swm_parked_list *l, swm_conn *x)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = perealloc(l->v, sizeof(swm_parked_conn) * l->cap, 1);
    }
    l->v[l->n].pid = pestrndup(ZSTR_VAL(x->persist_id), ZSTR_LEN(x->persist_id), 1);
    l->v[l->n].compressor = x->compressor;
    l->v[l->n].server_conn_id = x->server_conn_id;
    l->v[l->n].legacy_hello = x->legacy_hello;
    l->v[l->n].last_used = x->last_used;
    l->n++;
    /* detach: the socket stays open in the persistent resource list */
    x->stream = NULL;
    conn_close(x);
}

/* the parked connection's socket as a connection of s, NULL if it is gone, too old or dead */
static swm_conn *parked_take(swm_client *c, swm_server *s, swm_parked_conn *p)
{
    php_stream *stream = NULL;
    swm_conn *conn;
    if (php_stream_from_persistent_id(p->pid, &stream) != PHP_STREAM_PERSISTENT_SUCCESS || !stream) return NULL;
    conn = ecalloc(1, sizeof(*conn));
    conn->stream = stream;
    conn->persist_id = zend_string_init(p->pid, strlen(p->pid), 0);
    conn->server = s;
    server_addref(s);
    conn->generation = s->generation;
    conn->last_used = p->last_used;
    conn->compressor = p->compressor;
    conn->server_conn_id = p->server_conn_id;
    conn->legacy_hello = p->legacy_hello;
    conn->rt_kind = SWM_RT_BLOCKING;
    ZVAL_UNDEF(&conn->service_id);
    conn_set_timeout(conn, c->socket_timeout);
    if (!conn_alive(conn)) {
        conn_close(conn);
        return NULL;
    }
    return conn;
}

/* server check without a monitoring connection: an earlier request's, if one was kept */
static swm_conn *persist_take_monitor(swm_client *c, swm_server *s)
{
    swm_parked_list *l;
    swm_conn *conn = NULL;
    if (!c->persist_key || !g_persist_ready || getpid() != g_persist_pid || swm_rt_current() != SWM_RT_BLOCKING) return NULL;
    if (!(l = parked_list(c, s, 1, 0))) return NULL;
    while (!conn && l->n > 0) {
        swm_parked_conn *p = &l->v[--l->n];
        conn = parked_take(c, s, p);
        pefree(p->pid, 1);
    }
    return conn;
}

/* request shutdown: park the idle connections and snapshot the topology */
static void persist_park(swm_client *c)
{
    swm_snap *sn;
    int64_t oldest = 0;
    if (!c->persist_key || c->closed || !g_persist_ready || getpid() != g_persist_pid) return;
    sn = pecalloc(1, sizeof(*sn), 1);
    sn->v = pecalloc(c->nservers ? c->nservers : 1, sizeof(swm_snap_server), 1);
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        swm_parked_list *l;
        if (s->removed) continue;
        if (s->type != SRV_UNKNOWN && Z_TYPE(s->hello) == IS_ARRAY) {
            smart_str b = {0};
            swm_error e;
            swm_error_init(&e);
            if (swm_bson_encode(&b, &s->hello, &e) == SUCCESS && b.s) {
                swm_snap_server *x = &sn->v[sn->n++];
                x->address = pestrndup(ZSTR_VAL(s->address), ZSTR_LEN(s->address), 1);
                x->hello = pemalloc(ZSTR_LEN(b.s), 1);
                memcpy(x->hello, ZSTR_VAL(b.s), ZSTR_LEN(b.s));
                x->hello_len = ZSTR_LEN(b.s);
                x->rtt = s->rtt;
                if (!oldest || s->last_update < oldest) oldest = s->last_update;
            }
            smart_str_free(&b);
            swm_error_clear(&e);
        }
        if (s->monitor && s->monitor->persist_id && !s->monitor->broken && !s->streaming) { /* else its task has it */
            swm_parked_list *ml = parked_list(c, s, 1, 1);
            swm_conn *mon = s->monitor;
            s->monitor = NULL;
            if (ml->n < 4) parked_add(ml, mon); else conn_close(mon);
        }
        if (s->idle_count == 0) continue;
        l = parked_list(c, s, 0, 1);
        while (s->idle_count > 0) {
            swm_conn *x = s->idle[--s->idle_count];
            x->available = 0;
            if (!x->persist_id || x->broken || conn_stale(s, x) || l->n >= 1) {
                pool_close_conn(c, s, x);
                continue;
            }
            conn_list_del(s, x);
            s->total--;
            parked_add(l, x);
        }
    }
    if (sn->n == 0) { snap_free_ptr(sn); return; }
    sn->at = oldest;
    zend_hash_str_update_ptr(&g_snaps, ZSTR_VAL(c->persist_key), ZSTR_LEN(c->persist_key), sn);
}

/* server ready: take over the connection an earlier request parked for this server */
static void persist_adopt(swm_client *c, swm_server *s)
{
    swm_parked_list *l;
    if (!c->persist_key || !g_persist_ready || getpid() != g_persist_pid || swm_rt_current() != SWM_RT_BLOCKING) return;
    if (!(l = parked_list(c, s, 0, 0))) return;
    /* oldest first, so the most recently used connection ends up on top of the idle stack */
    for (int i = 0; i < l->n; i++) {
        swm_conn *conn = s->total > 0 ? NULL : parked_take(c, s, &l->v[i]);
        pefree(l->v[i].pid, 1);
        if (!conn) continue;
        conn->id = ++s->next_conn_id;
        s->total++;
        conn_list_add(s, conn);
        avail_push(s, conn);
    }
    l->n = 0;
}

/* client creation: a topology snapshot younger than heartbeatFrequencyMS replaces the first scan */
static void persist_restore(swm_client *c)
{
    swm_snap *sn;
    if (!c->persist_key || !g_persist_ready) return;
    sn = zend_hash_str_find_ptr(&g_snaps, ZSTR_VAL(c->persist_key), ZSTR_LEN(c->persist_key));
    if (!sn || swm_now_us() - sn->at >= c->heartbeat) return;
    for (int i = 0; i < sn->n; i++) {
        zval hello;
        swm_error e;
        swm_server *s;
        zend_string *addr = zend_string_init(sn->v[i].address, strlen(sn->v[i].address), 0);
        swm_error_init(&e);
        if (!find_server(c, addr)) add_server_address(c, ZSTR_VAL(addr), ZSTR_LEN(addr));
        s = find_server(c, addr);
        zend_string_release(addr);
        if (s && swm_bson_decode(sn->v[i].hello, sn->v[i].hello_len, &hello, &e) == SUCCESS) {
            server_update(c, s, &hello, sn->v[i].rtt, 0); /* a snapshot of an earlier client: no RTT sample */
            s->last_update = sn->at;
            zval_ptr_dtor(&hello);
        }
        swm_error_clear(&e);
    }
    for (int i = 0; i < c->nservers; i++) if (!c->servers[i]->removed && c->servers[i]->type != SRV_UNKNOWN) discover(c, c->servers[i]);
    update_topology_type(c);
    c->last_scan = sn->at;
}
#else
void swm_client_persist_free(void) {}
static void persist_setup(swm_client *c, zend_string *uri, zval *uri_options, zval *driver_options) { (void) c; (void) uri; (void) uri_options; (void) driver_options; }
static zend_string *persist_stream_id(swm_client *c, swm_server *s) { (void) c; (void) s; return NULL; }
static void persist_park(swm_client *c) { (void) c; }
static void persist_adopt(swm_client *c, swm_server *s) { (void) c; (void) s; }
static void persist_restore(swm_client *c) { (void) c; }
static swm_conn *persist_take_monitor(swm_client *c, swm_server *s) { (void) c; (void) s; return NULL; }
#endif

/* load balanced: a cursor or transaction lets go of its connection. close: it must not be used again (closed when
 * it is next given back or checked out). A connection that was closed while pinned is freed by its last unpin. */
void swm_conn_unpin(swm_client *c, void *p, zend_bool close)
{
    swm_conn *conn = (swm_conn *) p;
    (void) c;
    if (!conn) return;
    if (close) conn->broken = 1;
    if (conn->pins > 0) conn->pins--;
    if (conn->pins == 0 && conn->detached) conn_close(conn);
}

zend_bool swm_client_load_balanced(swm_client *c)
{
    return c->load_balanced;
}

int64_t swm_client_timeout_us(swm_client *c)
{
    return c->timeout;
}

/* ============================================================ sessions */
void swm_session_pool_acquire(swm_client *c, swm_server_session *out)
{
    int64_t limit = (int64_t) (c->session_timeout - 1) * 60 * 1000000;
    while (c->sess_count > 0) {
        swm_server_session ss = c->sess_pool[--c->sess_count];
        if (swm_now_us() - ss.last_use < limit) {
            *out = ss;
            out->dirty = 0;
            return;
        }
    }
    swm_uuid4(out->id);
    out->txn_number = 0;
    out->last_use = swm_now_us();
    out->dirty = 0;
}

void swm_session_pool_release(swm_client *c, swm_server_session *ss)
{
    if (ss->dirty || c->closed) return;
    if (swm_now_us() - ss->last_use >= (int64_t) (c->session_timeout - 1) * 60 * 1000000) return;
    if (c->sess_count == c->sess_cap) {
        c->sess_cap = c->sess_cap ? c->sess_cap * 2 : 16;
        c->sess_pool = erealloc(c->sess_pool, sizeof(swm_server_session) * c->sess_cap);
    }
    c->sess_pool[c->sess_count++] = *ss;
}

static void lsid_doc(swm_server_session *ss, zval *out)
{
    zval id;
    array_init(out);
    swm_new_binary(&id, (char *) ss->id, 16, 4);
    add_assoc_zval(out, "id", &id);
}

/* ============================================================== client */
static swm_client **g_clients = NULL;
static int g_nclients = 0, g_clients_cap = 0;
static zend_long g_next_client_id = 0;

static swm_client *client_by_id(zend_long id)
{
    for (int i = 0; i < g_nclients; i++) if (g_clients[i]->id == id) return g_clients[i];
    return NULL;
}

swm_client *swm_client_create(zend_string *uri, zval *uri_options, zval *driver_options, swm_error *err)
{
    swm_client *c = ecalloc(1, sizeof(*c));
    (void) driver_options;
    c->refcount = 1;
    c->session_timeout = 30;
    c->pid = getpid();
    array_init(&c->options);
    ZVAL_UNDEF(&c->cluster_time);
    ZVAL_UNDEF(&c->read_pref);
    ZVAL_UNDEF(&c->write_concern);
    ZVAL_UNDEF(&c->read_concern);
    ZVAL_UNDEF(&c->ctx_zv);
    array_init(&c->subscribers);
    array_init(&c->kill_queue);
    swm_new_objectid(&c->topology_id);
    c->api_strict = -1;
    c->api_deprecation = -1;
    ZVAL_UNDEF(&c->auth_props);
    ZVAL_UNDEF(&c->oidc_callback);
    if (driver_options && Z_TYPE_P(driver_options) == IS_ARRAY) {
        zval *cb = hfind(driver_options, "oidcCallback");
        if (cb && Z_TYPE_P(cb) != IS_NULL) {
            if (!zend_is_callable(cb, 0, NULL)) {
                swm_error_set(err, SWM_ERR_ARG, 0, "Expected \"oidcCallback\" driver option to be callable");
                swm_client_release(c);
                return NULL;
            }
            ZVAL_COPY(&c->oidc_callback, cb);
        }
    }
    if (driver_options && Z_TYPE_P(driver_options) == IS_ARRAY) {
        zval *api = hfind(driver_options, "serverApi");
        if (api && Z_TYPE_P(api) != IS_NULL) {
            zval *p;
            if (Z_TYPE_P(api) != IS_OBJECT || Z_OBJCE_P(api) != swm_ce_ServerApi) {
                swm_error_set(err, SWM_ERR_ARG, 0, "Expected \"serverApi\" driver option to be AsyncMongo\\Driver\\ServerApi");
                swm_client_release(c);
                return NULL;
            }
            c->api_version = zend_string_copy(Z_STR_P(OBJ_PROP_NUM(Z_OBJ_P(api), 0)));
            p = OBJ_PROP_NUM(Z_OBJ_P(api), 1);
            if (Z_TYPE_P(p) == IS_TRUE || Z_TYPE_P(p) == IS_FALSE) c->api_strict = Z_TYPE_P(p) == IS_TRUE;
            p = OBJ_PROP_NUM(Z_OBJ_P(api), 2);
            if (Z_TYPE_P(p) == IS_TRUE || Z_TYPE_P(p) == IS_FALSE) c->api_deprecation = Z_TYPE_P(p) == IS_TRUE;
        }
    }
    ZVAL_UNDEF(&c->srv_validator);
    if (driver_options && Z_TYPE_P(driver_options) == IS_ARRAY) {
        zval *cb = hfind(driver_options, "srvHostValidator");
        if (cb && Z_TYPE_P(cb) != IS_NULL) {
            if (!zend_is_callable(cb, 0, NULL)) {
                swm_error_set(err, SWM_ERR_ARG, 0, "Expected \"srvHostValidator\" driver option to be callable");
                swm_client_release(c);
                return NULL;
            }
            if (!(ZSTR_LEN(uri) >= 14 && !strncmp(ZSTR_VAL(uri), "mongodb+srv://", 14))) {
                swm_error_set(err, SWM_ERR_ARG, 0, "The \"srvHostValidator\" driver option requires a mongodb+srv URI");
                swm_client_release(c);
                return NULL;
            }
            ZVAL_COPY(&c->srv_validator, cb);
        }
    }
    if (parse_uri(c, uri, uri_options, err) == FAILURE) {
        swm_client_release(c);
        return NULL;
    }
    if (driver_options && Z_TYPE_P(driver_options) == IS_ARRAY) {
        zval *ae = hfind(driver_options, "autoEncryption");
        if (ae && Z_TYPE_P(ae) != IS_NULL) {
#ifdef SWM_HAVE_MONGOCRYPT
            zval *kv = hfind(ae, "keyVaultClient");
            swm_client *kvc = NULL;
            if (Z_TYPE_P(ae) != IS_ARRAY) {
                swm_error_set(err, SWM_ERR_ARG, 0, "Expected \"autoEncryption\" driver option to be an array");
                swm_client_release(c);
                return NULL;
            }
            if (kv && Z_TYPE_P(kv) != IS_NULL) {
                if (Z_TYPE_P(kv) != IS_OBJECT || Z_OBJCE_P(kv) != swm_ce_Manager) {
                    swm_error_set(err, SWM_ERR_ARG, 0, "Expected \"keyVaultClient\" option to be AsyncMongo\\Driver\\Manager");
                    swm_client_release(c);
                    return NULL;
                }
                kvc = swm_manager_from(Z_OBJ_P(kv))->client;
            }
            c->crypt = swm_crypt_new(c, ae, 1, kvc, err);
            if (!c->crypt) { swm_client_release(c); return NULL; }
#else
            swm_error_set(err, SWM_ERR_ARG, 0, "Client-side field level encryption was not compiled in; rebuild async-mongo with --with-async-mongo-mongocrypt");
            swm_client_release(c);
            return NULL;
#endif
        }
    }
    if (g_nclients == g_clients_cap) {
        g_clients_cap = g_clients_cap ? g_clients_cap * 2 : 8;
        g_clients = erealloc(g_clients, sizeof(swm_client *) * g_clients_cap);
    }
    c->id = ++g_next_client_id;
    g_clients[g_nclients++] = c;
    persist_setup(c, uri, uri_options, driver_options);
    persist_restore(c);
    return c;
}

void swm_client_addref(swm_client *c) { c->refcount++; }


/* Commands may be sent now (not closed, not in module shutdown) */
zend_bool swm_client_can_io(swm_client *c)
{
    return !c->closed && !g_shutting_down;
}


static void flush_kill_queue(swm_client *c);

/* Manager::close(): the cursors whose kill was put off are killed before the connections go */
void swm_client_flush_kills(swm_client *c)
{
    if (!c->closed && !g_shutting_down && !(EG(flags) & EG_FLAGS_IN_SHUTDOWN)) flush_kill_queue(c);
}

void swm_client_close(swm_client *c)
{
    if (!c->closed && c->topology_opened && !g_shutting_down && has_sdam(c)) {
        /* SDAM monitoring: ServerClosed for every server, the topology becomes Unknown with no servers, then
         * TopologyClosed */
        zval ev, prev, now, none;
        topology_desc(c, &prev);
        for (int i = 0; i < c->nservers; i++) {
            if (!c->servers[i]->removed) emit_server_event(c, 2, "serverclosed", c->servers[i]);
        }
        array_init(&none);
        swm_new_topology_description(&now, "Unknown", &none);
        zval_ptr_dtor(&none);
        swm_new_sdam_event(&ev, 6, NULL, 0, &c->topology_id, &now, &prev, 0, NULL, NULL);
        notify_sdam(c, "topologychanged", &ev);
        zval_ptr_dtor(&ev);
        zval_ptr_dtor(&now);
        zval_ptr_dtor(&prev);
        swm_new_sdam_event(&ev, 8, NULL, 0, &c->topology_id, NULL, NULL, 0, NULL, NULL);
        notify_sdam(c, "topologyclosed", &ev);
        zval_ptr_dtor(&ev);
    }
    c->closed = 1;
    for (int i = 0; i < c->nservers; i++) {
        swm_server *s = c->servers[i];
        pool_close(c, s);
        if (s->monitor && !s->streaming) { conn_close(s->monitor); s->monitor = NULL; } /* else its task closes it */
    }
}

/* Parsed connection string, for tests (Manager::__swmParseUri): hosts, credentials and normalized options */
void swm_client_uri_info(swm_client *c, zval *out)
{
    zval hosts;
    array_init(out);
    array_init(&hosts);
    for (int i = 0; i < c->nservers; i++) {
        zval h;
        array_init(&h);
        add_assoc_str(&h, "host", zend_string_copy(c->servers[i]->host));
        if (c->servers[i]->is_unix) add_assoc_null(&h, "port"); else add_assoc_long(&h, "port", c->servers[i]->port);
        add_assoc_bool(&h, "unix", c->servers[i]->is_unix);
        add_next_index_zval(&hosts, &h);
    }
    add_assoc_zval(out, "hosts", &hosts);
    if (c->username) add_assoc_str(out, "username", zend_string_copy(c->username)); else add_assoc_null(out, "username");
    if (c->password) add_assoc_str(out, "password", zend_string_copy(c->password)); else add_assoc_null(out, "password");
    if (c->default_db) add_assoc_str(out, "db", zend_string_copy(c->default_db)); else add_assoc_null(out, "db");
    Z_ADDREF(c->options);
    add_assoc_zval(out, "options", &c->options);
    if (Z_TYPE(c->auth_props) == IS_ARRAY) { Z_ADDREF(c->auth_props); add_assoc_zval(out, "authMechanismProperties", &c->auth_props); }
}

/* Connection string rebuilt from the parsed components, with credentials replaced by a fixed marker and only
 * known, non-sensitive options kept (connection string spec, "Disclosure of Sensitive Values"). */
zend_string *swm_client_redacted_uri(swm_client *c)
{
    static const char *keep[] = {"appname", "authmechanism", "authsource", "compressors", "connecttimeoutms", "directconnection",
        "heartbeatfrequencyms", "journal", "loadbalanced", "localthresholdms", "maxidletimems", "maxpoolsize",
        "maxstalenessseconds", "maxconnecting", "minpoolsize", "readconcernlevel", "readpreference", "replicaset", "retryreads", "retrywrites",
        "servermonitoringmode", "serverselectiontimeoutms", "sockettimeoutms", "srvmaxhosts", "srvservicename", "ssl", "timeoutms", "tls",
        "tlsallowinvalidcertificates", "tlsallowinvalidhostnames", "tlscafile", "tlsinsecure", "w", "waitqueuetimeoutms",
        "wtimeoutms", "zlibcompressionlevel", NULL};
    smart_str s = {0};
    char sep = '?';
    smart_str_appends(&s, "mongodb://");
    if (c->username) smart_str_appends(&s, c->password ? "<redacted>:<redacted>@" : "<redacted>@");
    for (int i = 0, n = 0; i < c->nservers; i++) {
        if (c->servers[i]->removed) continue;
        if (n++) smart_str_appendc(&s, ',');
        if (c->servers[i]->is_unix) {
            zend_string *e = php_raw_url_encode(ZSTR_VAL(c->servers[i]->address), ZSTR_LEN(c->servers[i]->address));
            smart_str_append(&s, e);
            zend_string_release(e);
        } else {
            smart_str_append(&s, c->servers[i]->address);
        }
    }
    smart_str_appendc(&s, '/');
    if (c->default_db) {
        zend_string *e = php_raw_url_encode(ZSTR_VAL(c->default_db), ZSTR_LEN(c->default_db));
        smart_str_append(&s, e);
        zend_string_release(e);
    }
    for (int i = 0; keep[i]; i++) {
        zval *v = opt(c, keep[i]);
        zend_string *str, *e;
        if (!v || (Z_TYPE_P(v) != IS_STRING && Z_TYPE_P(v) != IS_LONG && Z_TYPE_P(v) != IS_TRUE && Z_TYPE_P(v) != IS_FALSE)) continue;
        str = Z_TYPE_P(v) == IS_TRUE ? zend_string_init("true", 4, 0) : Z_TYPE_P(v) == IS_FALSE ? zend_string_init("false", 5, 0) : zval_get_string(v);
        e = php_raw_url_encode(ZSTR_VAL(str), ZSTR_LEN(str));
        smart_str_appendc(&s, sep);
        sep = '&';
        smart_str_appends(&s, keep[i]);
        smart_str_appendc(&s, '=');
        smart_str_append(&s, e);
        zend_string_release(e);
        zend_string_release(str);
    }
    smart_str_0(&s);
    return s.s;
}

/* Zvals of the client that can hold PHP objects (subscribers, the OIDC callback), for the cycle collector of the
 * owning Manager. Only while that Manager is the client's sole holder: a client still used elsewhere (a session, a
 * cursor, another wrapper) must not let the collector free what it may still call. */
void swm_client_gc(swm_client *c, zend_get_gc_buffer *buf)
{
    if (!c || c->refcount != 1) return;
    if (Z_TYPE(c->subscribers) == IS_ARRAY) zend_get_gc_buffer_add_zval(buf, &c->subscribers);
    if (Z_TYPE(c->oidc_callback) != IS_UNDEF) zend_get_gc_buffer_add_zval(buf, &c->oidc_callback);
}

/* the last user of the client is gone: the kills of cursors freed while no command could be sent (exit(), an
 * exception propagating) go out, its idle connections are kept for the next client with the same settings (this
 * request or a later one, unless it was closed explicitly), and it is closed. FAILURE: what the flush started still
 * holds it. */
static int client_abandoned(swm_client *c)
{
    uint32_t held = c->refcount;
    /* in shutdown the kills go out only in blocking mode, where no event loop is needed */
    if (!c->closed && !g_shutting_down && zend_hash_num_elements(Z_ARRVAL(c->kill_queue)) > 0
        && (!(EG(flags) & EG_FLAGS_IN_SHUTDOWN) || swm_rt_current() == SWM_RT_BLOCKING)) {
        c->refcount++;
        swm_client_bound_io(c);
        flush_kill_queue(c);
        if (--c->refcount > held) return FAILURE;
    }
    persist_park(c);
    swm_client_close(c);
#ifdef SWM_HAVE_MONGOCRYPT
    if (c->crypt) { swm_crypt_free(c->crypt); c->crypt = NULL; }
#endif
    return SUCCESS;
}

void swm_client_release(swm_client *c)
{
    if (--c->refcount > 0) {
        /* only its monitor tasks are left: close it now rather than when they notice (connections, libmongocrypt) */
        if (c->refcount == (uint32_t) c->monitor_tasks && !c->closed) client_abandoned(c);
        return;
    }
    c->refcount = 0;
    if (client_abandoned(c) == FAILURE) return;
    for (int i = 0; i < g_nclients; i++) {
        if (g_clients[i] == c) { g_clients[i] = g_clients[--g_nclients]; break; }
    }
    for (int i = 0; i < c->nservers; i++) server_release(c->servers[i]);
    if (c->servers) efree(c->servers);
    if (c->sess_pool) efree(c->sess_pool);
#define REL(x) if (x) zend_string_release(x)
    REL(c->set_name); REL(c->username); REL(c->password); REL(c->auth_source); REL(c->auth_mechanism);
    REL(c->default_db); REL(c->appname); REL(c->scram_key); REL(c->scram_salted); REL(c->api_version);
    REL(c->oidc_token); REL(c->aws_key); REL(c->aws_secret); REL(c->aws_token); REL(c->persist_key);
    zval_ptr_dtor(&c->auth_props);
    zval_ptr_dtor(&c->oidc_callback);
    zval_ptr_dtor(&c->srv_validator);
    if (c->srv_host) zend_string_release(c->srv_host);
    if (c->srv_suffix) zend_string_release(c->srv_suffix);
    zval_ptr_dtor(&c->max_election_id);
#undef REL
    zval_ptr_dtor(&c->options);
    zval_ptr_dtor(&c->read_pref);
    zval_ptr_dtor(&c->write_concern);
    zval_ptr_dtor(&c->read_concern);
    zval_ptr_dtor(&c->cluster_time);
    zval_ptr_dtor(&c->subscribers);
    zval_ptr_dtor(&c->kill_queue);
    zval_ptr_dtor(&c->topology_id);
    zval_ptr_dtor(&c->topo_published);
    if (c->topo_published_sig) zend_string_release(c->topo_published_sig);
    zval_ptr_dtor(&c->ctx_zv);
    efree(c);
}

swm_crypt *swm_client_crypt(swm_client *c) { return c->crypt; }

zval *swm_client_encrypted_fields_map(swm_client *c)
{
#ifdef SWM_HAVE_MONGOCRYPT
    return c->crypt ? swm_crypt_encrypted_fields_map(c->crypt) : NULL;
#else
    return NULL;
#endif
}

/* Called from RSHUTDOWN: streams must be closed before the resource list is torn down. */
void swm_client_rinit(void)
{
    /* the registry lives in request memory: start every request with an empty one (FPM / Apache / php -S run
     * many requests per process) */
    g_clients = NULL;
    g_nclients = 0;
    g_clients_cap = 0;
    g_shutting_down = 0;
    ZVAL_UNDEF(&g_global_subs);
}

/* request shutdown: at most 2 s for each command still sent (a server that is gone must not hold the worker) */
void swm_client_bound_io(swm_client *c)
{
    if (c->timeout == 0 || c->timeout > 2000000) c->timeout = 2000000;
    if (c->sst > 2000000) c->sst = 2000000;
}

void swm_client_close_all(void)
{
    /* the kills of cursors freed while no command could be sent go out before the connections are parked */
    zend_try {
        for (int i = 0; i < g_nclients; i++) {
            swm_client *c = g_clients[i];
            if (c->closed || zend_hash_num_elements(Z_ARRVAL(c->kill_queue)) == 0) continue;
            swm_client_bound_io(c);
            flush_kill_queue(c);
        }
    } zend_end_try();
    g_shutting_down = 1;
    swm_dns_stub(NULL, 0);
    for (int i = 0; i < g_nclients; i++) persist_park(g_clients[i]);
    for (int i = 0; i < g_nclients; i++) swm_client_close(g_clients[i]);
    if (Z_TYPE(g_global_subs) == IS_ARRAY) zval_ptr_dtor(&g_global_subs);
    ZVAL_UNDEF(&g_global_subs);
}

zend_string *swm_client_select(swm_client *c, zval *read_pref, zend_bool write, swm_error *err)
{
    readpref rp = {0};
    swm_server *s;
    zend_string *r;
    if (parse_read_pref(read_pref ? read_pref : &c->read_pref, &rp, err) == FAILURE) return NULL;
    s = select_server(c, &rp, write, NULL, 0, err);
    if (!s) return NULL;
    r = zend_string_copy(s->address);
    server_release(s);
    return r;
}


static const zend_long ext_server_types[] = {0, 1, 2, 4, 5, 6, 7, 8, 9};

zend_string **swm_client_addresses(swm_client *c, int *n)
{
    zend_string **out;
    int k = 0;
    swm_error err;
    swm_error_init(&err);
    if (c->last_scan == 0 && !c->closed) topology_scan(c);
    out = emalloc(sizeof(zend_string *) * (c->nservers + 1));
    for (int i = 0; i < c->nservers; i++) {
        if (c->servers[i]->removed) continue;
        out[k++] = zend_string_copy(c->servers[i]->address);
    }
    *n = k;
    return out;
}

int swm_client_server_info(swm_client *c, zend_string *address, zval *out)
{
    swm_server *s = find_server(c, address);
    if (!s) return FAILURE;
    array_init(out);
    add_assoc_str(out, "address", zend_string_copy(s->address));
    add_assoc_str(out, "host", zend_string_copy(s->host));
    add_assoc_long(out, "port", s->port);
    add_assoc_long(out, "type", ext_server_types[s->type]);
    add_assoc_string(out, "typeName", srv_type_names[s->type]);
    add_assoc_long(out, "latency", s->type == SRV_UNKNOWN ? -1 : (zend_long) (s->rtt / 1000));
    if (Z_TYPE(s->hello) == IS_ARRAY) { Z_ADDREF(s->hello); add_assoc_zval(out, "hello", &s->hello); }
    else add_assoc_zval(out, "hello", &EG(uninitialized_zval));
    if (Z_TYPE(s->tags) == IS_ARRAY) { Z_ADDREF(s->tags); add_assoc_zval(out, "tags", &s->tags); }
    else { zval e; array_init(&e); add_assoc_zval(out, "tags", &e); }
    add_assoc_long(out, "lastUpdateMicros", (zend_long) s->last_update);
    if (s->error) add_assoc_str(out, "error", zend_string_copy(s->error));
    return SUCCESS;
}

zend_long swm_client_max_batch(swm_client *c)
{
    for (int i = 0; i < c->nservers; i++) if (c->servers[i]->type != SRV_UNKNOWN) return c->servers[i]->max_batch;
    return 100000;
}

zend_long swm_client_max_bson(swm_client *c)
{
    for (int i = 0; i < c->nservers; i++) if (c->servers[i]->type != SRV_UNKNOWN) return c->servers[i]->max_bson;
    return 16 * 1024 * 1024;
}

void swm_client_get_option(swm_client *c, const char *what, zval *out)
{
    if (!strcmp(what, "readPreference")) ZVAL_COPY(out, &c->read_pref);
    else if (!strcmp(what, "writeConcern")) { if (Z_TYPE(c->write_concern) == IS_ARRAY) ZVAL_COPY(out, &c->write_concern); else ZVAL_NULL(out); }
    else if (!strcmp(what, "readConcern")) { if (Z_TYPE(c->read_concern) == IS_ARRAY) ZVAL_COPY(out, &c->read_concern); else ZVAL_NULL(out); }
    else if (!strcmp(what, "defaultDatabase")) { if (c->default_db) ZVAL_STR_COPY(out, c->default_db); else ZVAL_NULL(out); }
    else if (!strcmp(what, "options")) {
        ZVAL_COPY(out, &c->options);
    } else if (!strcmp(what, "clusterTime")) {
        if (Z_TYPE(c->cluster_time) == IS_ARRAY) ZVAL_COPY(out, &c->cluster_time); else ZVAL_NULL(out);
    } else ZVAL_NULL(out);
}

/* c == NULL: global subscriber */
void swm_client_add_subscriber(swm_client *c, zval *sub)
{
    zval *v, *list;
    if (!c && Z_TYPE(g_global_subs) != IS_ARRAY) array_init(&g_global_subs);
    list = c ? &c->subscribers : &g_global_subs;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(list), v) {
        if (Z_OBJ_P(v) == Z_OBJ_P(sub)) return;
    } ZEND_HASH_FOREACH_END();
    Z_ADDREF_P(sub);
    add_next_index_zval(list, sub);
}

void swm_client_remove_subscriber(swm_client *c, zval *sub)
{
    zend_ulong idx;
    zval *v, *list = c ? &c->subscribers : &g_global_subs;
    if (Z_TYPE_P(list) != IS_ARRAY) return;
    ZEND_HASH_FOREACH_NUM_KEY_VAL(Z_ARRVAL_P(list), idx, v) {
        if (Z_OBJ_P(v) == Z_OBJ_P(sub)) {
            zend_hash_index_del(Z_ARRVAL_P(list), idx);
            return;
        }
    } ZEND_HASH_FOREACH_END();
}

void swm_client_queue_kill(swm_client *c, zend_string *server, zend_string *db, zend_string *coll, int64_t id)
{
    zval e;
    if (c->closed) return;
    array_init(&e);
    add_next_index_str(&e, zend_string_copy(server));
    add_next_index_str(&e, zend_string_copy(db));
    add_next_index_str(&e, zend_string_copy(coll));
    add_next_index_long(&e, (zend_long) id);
    add_next_index_zval(&c->kill_queue, &e);
}

static void flush_kill_queue(swm_client *c)
{
    zval q, *e;
    if (zend_hash_num_elements(Z_ARRVAL(c->kill_queue)) == 0) return;
    ZVAL_COPY_VALUE(&q, &c->kill_queue);
    array_init(&c->kill_queue);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(q), e) {
        zval cmd, ids, idz, reply;
        swm_exec_opts o = {0};
        swm_error err;
        swm_error_init(&err);
        array_init(&cmd);
        add_assoc_str(&cmd, "killCursors", zend_string_copy(Z_STR_P(zend_hash_index_find(Z_ARRVAL_P(e), 2))));
        array_init(&ids);
        swm_new_int64(&idz, Z_LVAL_P(zend_hash_index_find(Z_ARRVAL_P(e), 3)));
        add_next_index_zval(&ids, &idz);
        add_assoc_zval(&cmd, "cursors", &ids);
        o.server = Z_STR_P(zend_hash_index_find(Z_ARRVAL_P(e), 0));
        o.no_flush = 1;
        if (swm_execute(c, Z_STR_P(zend_hash_index_find(Z_ARRVAL_P(e), 1)), &cmd, &o, &reply, NULL, NULL, &err) == SUCCESS) {
            zval_ptr_dtor(&reply);
        } else if (err.flags & SWM_ERRF_NO_WAIT) {
            Z_ADDREF_P(e); /* no connection could be waited for here: with a later command */
            add_next_index_zval(&c->kill_queue, e);
        }
        swm_error_clear(&err);
        zval_ptr_dtor(&cmd);
    } ZEND_HASH_FOREACH_END();
    zval_ptr_dtor(&q);
}

/* ====================================================== command monitoring */
static void notify(swm_client *c, const char *method, zval *event)
{
    zval *sub;
    zval subs;
    collect_subscribers(c, &subs);
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL(subs), sub) {
        if (Z_TYPE_P(sub) != IS_OBJECT || !instanceof_function(Z_OBJCE_P(sub), swm_ce_CommandSubscriber)) continue;
        swm_call_subscriber(sub, method, event); /* subscribers must not break the operation */
    } ZEND_HASH_FOREACH_END();
    zval_ptr_dtor(&subs);
}

static zend_string *command_name(zval *cmd)
{
    zend_string *k = NULL;
    zend_ulong idx;
    zval *v;
    ZEND_HASH_FOREACH_KEY_VAL(Z_ARRVAL_P(cmd), idx, k, v) { (void) idx; (void) v; break; } ZEND_HASH_FOREACH_END();
    return k ? zend_string_copy(k) : ZSTR_EMPTY_ALLOC();
}

/* ============================================================== execute */
static const zend_long retryable_codes[] = {11600, 11602, 10107, 13435, 13436, 189, 91, 7, 6, 89, 9001, 262, 134, 0};


static void gossip_cluster_time(swm_client *c, swm_session_obj *sess, zval *reply)
{
    zval *ct = hfind(reply, "$clusterTime"), *ts, *cur;
    zval *op = hfind(reply, "operationTime");
    if (ct && Z_TYPE_P(ct) == IS_ARRAY && (ts = hfind(ct, "clusterTime")) && Z_TYPE_P(ts) == IS_OBJECT
        && Z_OBJCE_P(ts) == swm_ce_Timestamp) {
        cur = Z_TYPE(c->cluster_time) == IS_ARRAY ? hfind(&c->cluster_time, "clusterTime") : NULL;
        if (!cur || swm_timestamp_compare(ts, cur) > 0) {
            zval_ptr_dtor(&c->cluster_time);
            ZVAL_COPY(&c->cluster_time, ct);
        }
        if (sess) {
            cur = Z_TYPE(sess->cluster_time) == IS_ARRAY ? hfind(&sess->cluster_time, "clusterTime") : NULL;
            if (!cur || swm_timestamp_compare(ts, cur) > 0) {
                zval_ptr_dtor(&sess->cluster_time);
                ZVAL_COPY(&sess->cluster_time, ct);
            }
        }
    }
    if (sess && op && Z_TYPE_P(op) == IS_OBJECT && Z_OBJCE_P(op) == swm_ce_Timestamp) {
        if (Z_TYPE(sess->operation_time) == IS_UNDEF || swm_timestamp_compare(op, &sess->operation_time) > 0) {
            zval_ptr_dtor(&sess->operation_time);
            ZVAL_COPY(&sess->operation_time, op);
        }
    }
}

/* whether the outcome of a command carries an error label: in err when it failed, in the reply when the server
 * answered ok: 0 (that reply becomes the error later) */
static zend_bool outcome_has_label(int rc, zval *reply, swm_error *err, const char *label)
{
    zval *labels, *l;
    if (rc == FAILURE) return swm_error_has_label(err, label);
    if (!reply || Z_TYPE_P(reply) != IS_ARRAY || reply_ok(reply)) return 0;
    labels = hfind(reply, "errorLabels");
    if (!labels || Z_TYPE_P(labels) != IS_ARRAY) return 0;
    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(labels), l) {
        if (Z_TYPE_P(l) == IS_STRING && !strcmp(Z_STRVAL_P(l), label)) return 1;
    } ZEND_HASH_FOREACH_END();
    return 0;
}

/* sharded transactions: a mongos returns a recoveryToken; commitTransaction / abortTransaction send it back so that
 * another mongos can find the transaction (transactions specification) */
static void keep_recovery_token(swm_session_obj *sess, zval *reply)
{
    zval *t = reply && Z_TYPE_P(reply) == IS_ARRAY ? hfind(reply, "recoveryToken") : NULL;
    if (!t || (Z_TYPE_P(t) != IS_ARRAY && Z_TYPE_P(t) != IS_OBJECT)) return;
    zval_ptr_dtor(&sess->recovery_token);
    /* replies are decoded to arrays: send the token back as a document even when it is empty */
    if (Z_TYPE_P(t) == IS_ARRAY) swm_array_to_object_doc(t, &sess->recovery_token);
    else ZVAL_COPY(&sess->recovery_token, t);
}

static int copy_command(zval *cmd, zval *out, swm_error *err)
{
    if (Z_TYPE_P(cmd) == IS_ARRAY) {
        ZVAL_ARR(out, zend_array_dup(Z_ARRVAL_P(cmd)));
        return SUCCESS;
    }
    if (Z_TYPE_P(cmd) == IS_OBJECT) {
        if (Z_OBJCE_P(cmd) == swm_ce_Document) {
            smart_str s = {0};
            if (swm_bson_encode(&s, cmd, err) == FAILURE) { smart_str_free(&s); return FAILURE; }
            if (swm_bson_decode(ZSTR_VAL(s.s), ZSTR_LEN(s.s), out, err) == FAILURE) { smart_str_free(&s); return FAILURE; }
            smart_str_free(&s);
            return SUCCESS;
        } else {
            HashTable *props = zend_get_properties_for(cmd, ZEND_PROP_PURPOSE_JSON);
            zend_string *k;
            zval *v;
            array_init(out);
            if (props) {
                ZEND_HASH_FOREACH_STR_KEY_VAL_IND(props, k, v) {
                    if (!k || (ZSTR_LEN(k) && ZSTR_VAL(k)[0] == '\0')) continue;
                    Z_TRY_ADDREF_P(v);
                    zend_hash_update(Z_ARRVAL_P(out), k, v);
                } ZEND_HASH_FOREACH_END();
                zend_release_properties(props);
            }
            return SUCCESS;
        }
    }
    swm_error_set(err, SWM_ERR_ARG, 0, "Command must be an array or object");
    return FAILURE;
}

static void merge_read_concern(zval *final, zval *base, zval *after)
{
    zval rc;
    if (base && Z_TYPE_P(base) == IS_ARRAY) {
        ZVAL_ARR(&rc, zend_array_dup(Z_ARRVAL_P(base)));
    } else {
        array_init(&rc);
    }
    if (after) {
        Z_TRY_ADDREF_P(after);
        add_assoc_zval(&rc, "afterClusterTime", after);
    }
    if (zend_hash_num_elements(Z_ARRVAL(rc))) {
        zend_hash_str_update(Z_ARRVAL_P(final), ZEND_STRL("readConcern"), &rc);
    } else {
        zval_ptr_dtor(&rc);
    }
}

/* Command monitoring spec: security sensitive commands are published with empty command and reply documents */
static zend_bool sensitive_command(zend_string *name, zval *cmd)
{
    static const char *never[] = {"authenticate", "saslstart", "saslcontinue", "getnonce", "createuser", "updateuser",
                                  "copydbgetnonce", "copydbsaslstart", "copydb", NULL};
    if (!name) return 0;
    for (int i = 0; never[i]; i++) if (strcasecmp(ZSTR_VAL(name), never[i]) == 0) return 1;
    if ((strcasecmp(ZSTR_VAL(name), "hello") == 0 || strcasecmp(ZSTR_VAL(name), "ismaster") == 0)
        && Z_TYPE_P(cmd) == IS_ARRAY && hfind(cmd, "speculativeAuthenticate")) return 1;
    return 0;
}

static int execute_inner(swm_client *c, zend_string *db, zval *cmd, swm_exec_opts *o, zval *reply, zend_string **raw,
                zend_string **used_server, swm_error *err);

int swm_execute(swm_client *c, zend_string *db, zval *cmd, swm_exec_opts *o, zval *reply, zend_string **raw,
                zend_string **used_server, swm_error *err)
{
#ifdef SWM_HAVE_MONGOCRYPT
    if (c->crypt && !o->no_crypt && !c->closed) {
        zval enc, *seq = o->sequences, *saved = o->sequences;
        zend_string *own_raw = NULL;
        int rc;
        /* libmongocrypt works on a single document: fold document sequences back into the command */
        if (Z_TYPE_P(cmd) == IS_ARRAY) {
            ZVAL_ARR(&enc, zend_array_dup(Z_ARRVAL_P(cmd)));
        } else {
            smart_str b = {0};
            if (swm_bson_encode(&b, cmd, err) == FAILURE) { smart_str_free(&b); return FAILURE; }
            rc = swm_bson_decode(ZSTR_VAL(b.s), ZSTR_LEN(b.s), &enc, err);
            smart_str_free(&b);
            if (rc == FAILURE) return FAILURE;
        }
        if (seq && Z_TYPE_P(seq) == IS_ARRAY) fold_sequences(&enc, seq);
        if (swm_crypt_auto_encrypt(c->crypt, db, &enc, err) == FAILURE) { zval_ptr_dtor(&enc); return FAILURE; }
        o->sequences = NULL;
        rc = execute_inner(c, db, &enc, o, reply, raw ? raw : &own_raw, used_server, err);
        o->sequences = saved;
        zval_ptr_dtor(&enc);
        if (rc == SUCCESS) {
            rc = swm_crypt_auto_decrypt(c->crypt, reply, raw ? raw : &own_raw, err);
            if (rc == FAILURE) { zval_ptr_dtor(reply); ZVAL_UNDEF(reply); }
        }
        if (own_raw) zend_string_release(own_raw);
        return rc;
    }
#endif
    return execute_inner(c, db, cmd, o, reply, raw, used_server, err);
}

static int execute_inner(swm_client *c, zend_string *db, zval *cmd, swm_exec_opts *o, zval *reply, zend_string **raw,
                zend_string **used_server, swm_error *err)
{
    swm_session_obj *sess = o->session ? swm_session_from(Z_OBJ_P(o->session)) : NULL;
    swm_server_session implicit, *iss = o->implicit_in; /* implicit session: own (have_implicit) or the cursor's */
    zend_bool have_implicit = 0, use_txn = 0, retryable, in_txn, write = o->write, label_based = 0, sensitive = 0;
    swm_error first_err;
    /* the server whose state change error SDAM ignored as stale with the same topologyVersion: the next attempt checks
     * the topology before it uses that server again. Compared, never dereferenced */
    const swm_server *recheck_srv = NULL;
    zend_long ev_conn_id = 0;   /* connection the started event was published for */
    zval ev_service_id;
    zend_bool started_emitted = 0;
    int attempts = 0;
    int64_t txn_number = 0;
    readpref rp = {0};
    zend_string *cmd_name = NULL;
    /* timeoutMS: the operation's, else the session's defaultTimeoutMS, else the client's */
    int64_t op_timeout = o->timeout_us ? o->timeout_us : sess ? sess->default_timeout_us : 0;
    int64_t timeout = op_timeout > 0 ? op_timeout : op_timeout < 0 ? 0 : c->timeout, deadline = timeout ? swm_now_us() + timeout : 0;
    if (o->deadline_us) {
        /* one operation made of several commands (a bulk write's batches): they share its deadline */
        deadline = o->deadline_us;
        if (swm_now_us() >= deadline) {
            swm_error_set(err, SWM_ERR_SERVER, 50, "Operation exceeded the timeoutMS limit");
            return FAILURE;
        }
    }
    if (sess && sess->wt_deadline) {
        /* inside withTransaction() under timeoutMS: its deadline applies, an operation cannot set its own */
        if (o->timeout_us) {
            swm_error_set(err, SWM_ERR_ARG, 0, "Cannot override timeoutMS inside withTransaction()");
            return FAILURE;
        }
        deadline = sess->wt_deadline;
    }
    zend_bool unack = 0, cmd_w0 = 0;
    zend_bool overload_seen = 0;
    zend_bool non_overload_failed = 0;   /* a failed attempt was not an overload error: a retried commit uses w:majority */   /* client backpressure: an overload error caps every retry policy */
    zend_string *avoid = NULL;     /* deprioritized server for the next attempt */

    ZVAL_UNDEF(reply);
    swm_error_init(&first_err);
    ZVAL_UNDEF(&ev_service_id);
    /* forked since the last operation: drop the inherited connections before selecting a server (the rescan that
     * follows marks the pools ready again) */
    check_fork(c);
    if (c->closed) {
        swm_error_set(err, SWM_ERR_LOGIC, 0, "The client has been closed");
        return FAILURE;
    }
    if (sess && sess->ended) {
        swm_error_set(err, SWM_ERR_LOGIC, 0, "Cannot use a session that has ended");
        return FAILURE;
    }
    if (sess && sess->client != c) {
        swm_error_set(err, SWM_ERR_ARG, 0, "Session was created by a different Manager");
        return FAILURE;
    }
    if (sess && !o->txn_control && (sess->state == SWM_TXN_COMMITTED || sess->state == SWM_TXN_ABORTED)) {
        sess->state = SWM_TXN_NONE;
        if (sess->pinned) { zend_string_release(sess->pinned); sess->pinned = NULL; }
        /* a non-transaction operation on the session releases the connection the transaction kept */
        if (sess->pinned_conn) { swm_conn_unpin(c, (swm_conn *) sess->pinned_conn, 0); sess->pinned_conn = NULL; }
    }
    in_txn = sess && (sess->state == SWM_TXN_STARTING || sess->state == SWM_TXN_IN_PROGRESS);
    if (in_txn || o->txn_control) {
        /* an explicit read preference, else the transaction's (startTransaction / defaultTransactionOptions), else
         * the client's; reads in a transaction must be primary */
        zval *trp = in_txn ? hfind(&sess->txn_opts, "readPreference") : NULL;
        if (in_txn && !o->txn_control) {
            if (o->read_pref) trp = o->read_pref;
            else if (!trp) trp = &c->read_pref;
        }
        if (parse_read_pref(trp, &rp, err) == FAILURE) return FAILURE;
        if (in_txn && !write && rp.mode != RP_PRIMARY && !o->txn_control) {
            swm_error_set(err, SWM_ERR_ARG, 0, "read preference in a transaction must be primary");
            return FAILURE;
        }
        if (o->txn_control || in_txn) { rp.mode = RP_PRIMARY; rp.tags = NULL; rp.max_staleness = -1; }
    } else if (write) {
        rp.mode = RP_PRIMARY; rp.tags = NULL; rp.max_staleness = -1;
    } else if (parse_read_pref(o->read_pref ? o->read_pref : &c->read_pref, &rp, err) == FAILURE) {
        return FAILURE;
    }
    retryable = o->retryable && (write ? c->retry_writes : c->retry_reads);
    if (in_txn && !o->txn_control) retryable = 0;
    if (o->txn_control) retryable = 1; /* commit / abort are retried once whatever retryWrites says (transactions spec) */
    if (write && !in_txn && !o->txn_control && Z_TYPE_P(cmd) == IS_ARRAY) {
        zval *wcv = hfind(cmd, "writeConcern"), *wv, *jv;
        if (wcv && (wv = hfind(wcv, "w")) && Z_TYPE_P(wv) == IS_LONG && Z_LVAL_P(wv) == 0
            && !((jv = hfind(wcv, "j")) && zend_is_true(jv))) {
            if (sess) {
                swm_error_set(err, SWM_ERR_ARG, 0, "Cannot use an explicit session with an unacknowledged write concern");
                return FAILURE;
            }
            unack = 1;
            retryable = 0;
        }
    }
    if (Z_TYPE_P(cmd) == IS_ARRAY) {
        zval *wcv = hfind(cmd, "writeConcern"), *wv, *jv;
        cmd_w0 = wcv && (wv = hfind(wcv, "w")) && Z_TYPE_P(wv) == IS_LONG && Z_LVAL_P(wv) == 0
                 && !((jv = hfind(wcv, "j")) && zend_is_true(jv));
    }

    if (!o->no_flush) flush_kill_queue(c);

    for (;;) {
        started_emitted = 0;
        swm_server *s;
        swm_conn *conn;
        zval final;
        zend_string *pinned = o->server ? o->server : (sess && (in_txn || o->txn_control) ? sess->pinned : NULL);
        int64_t t0, op_id;
        int rc;
        zend_bool pinned_use = 0;
        zend_bool network = 0;
        zend_bool sdam_skip = 0;  /* the error must not change SDAM state (handled by the pool, or a stale generation) */
        swm_conn *checkin_later = NULL;   /* failed: checked in after the SDAM error handling (pool cleared first) */
        zval *labels_src = NULL;
        zend_bool txn_started_now = 0;

        rp.avoid = avoid;
        s = NULL;
        if (!pinned && o->prefer && attempts == 0) {
            s = find_server(c, o->prefer);
            if (s && s->type != SRV_UNKNOWN) server_addref(s); else s = NULL;
        }
        if (!s) s = select_server(c, &rp, write || in_txn, pinned, deadline, err);
        if (s && attempts > 0 && s == recheck_srv && !pinned && !c->load_balanced) {
            /* the previous attempt failed with a state change error ignored as stale (see sdam_app_error): a check of
             * the topology first (or the wait for the one in progress), so the retry goes to the new primary rather
             * than to the one stepping down */
            zval tv0;
            int64_t until = swm_now_us() + 500000;   /* minHeartbeatFrequencyMS */
            if (deadline && until > deadline) until = deadline;
            ZVAL_COPY(&tv0, &s->tv);
            recheck_srv = NULL;
            for (;;) {
                topology_scan(c);
                /* the server stepped down, or told a newer topologyVersion: the description is current */
                if (s->removed || s->type != SRV_RS_PRIMARY || tv_compare(&s->tv, &tv0) != 0 || c->closed) break;
                if (swm_now_us() + 25000 >= until) break;
                swm_sleep_us(25000);
            }
            zval_ptr_dtor(&tv0);
            server_release(s);
            s = select_server(c, &rp, write || in_txn, pinned, deadline, err);
        }
        recheck_srv = NULL;   /* for this attempt only: set again by its error, if any */
        if (!s) {
            if (in_txn && !o->txn_control) swm_error_add_label(err, "TransientTransactionError");
            if (o->txn_control && cmd_name && zend_string_equals_literal(cmd_name, "commitTransaction")) {
                swm_error_add_label(err, "UnknownTransactionCommitResult");
            }
            goto fail;
        }
        if (write && retryable && !o->txn_control && (s->type == SRV_STANDALONE || s->session_timeout < 0 || s->max_wire < 6)) {
            retryable = 0;
        }
        if (write && retryable && !o->txn_control && !use_txn) {
            swm_server_session *ss;
            if (!sess) {
                if (!iss) { swm_session_pool_acquire(c, &implicit); have_implicit = 1; iss = &implicit; }
                ss = iss;
            } else ss = &sess->ss;
            txn_number = ++ss->txn_number;
            use_txn = 1;
        }
        /* sessions spec: every acknowledged command gets an implicit session when the deployment supports them */
        if (!sess && !iss && !unack && !cmd_w0 && s->session_timeout >= 0) {
            swm_session_pool_acquire(c, &implicit);
            have_implicit = 1;
            iss = &implicit;
        }
        if (copy_command(cmd, &final, err) == FAILURE) { server_release(s); goto fail; }
        if (!cmd_name) cmd_name = command_name(&final);

        /* session / transaction fields */
        if ((sess || iss) && s->session_timeout >= 0) {
            zval lsid;
            lsid_doc(sess ? &sess->ss : iss, &lsid);
            add_assoc_zval(&final, "lsid", &lsid);
            (sess ? &sess->ss : iss)->last_use = swm_now_us();
        }
        if (sess && (in_txn || o->txn_control)) {
            zval tn;
            swm_new_int64(&tn, sess->ss.txn_number);
            add_assoc_zval(&final, "txnNumber", &tn);
            add_assoc_bool(&final, "autocommit", 0);
            if (sess->state == SWM_TXN_STARTING) {
                zval *after = sess->causal && Z_TYPE(sess->operation_time) != IS_UNDEF ? &sess->operation_time : NULL;
                zval *trc = hfind(&sess->txn_opts, "readConcern");
                zend_hash_str_del(Z_ARRVAL(final), ZEND_STRL("readConcern"));
                add_assoc_bool(&final, "startTransaction", 1);
                merge_read_concern(&final, trc, after);
            } else {
                zend_hash_str_del(Z_ARRVAL(final), ZEND_STRL("readConcern"));
            }
            if (!o->txn_control) zend_hash_str_del(Z_ARRVAL(final), ZEND_STRL("writeConcern"));
            if (o->txn_control && Z_TYPE(sess->recovery_token) != IS_UNDEF) {
                Z_TRY_ADDREF(sess->recovery_token);
                zend_hash_str_update(Z_ARRVAL(final), ZEND_STRL("recoveryToken"), &sess->recovery_token);
            }
            if (o->txn_control && attempts > 0 && non_overload_failed && zend_string_equals_literal(cmd_name, "commitTransaction")) {
                zval wc, *old = hfind(&final, "writeConcern");
                if (old && Z_TYPE_P(old) == IS_ARRAY) ZVAL_ARR(&wc, zend_array_dup(Z_ARRVAL_P(old))); else array_init(&wc);
                add_assoc_string(&wc, "w", "majority");
                if (!hfind(&wc, "wtimeout")) add_assoc_long(&wc, "wtimeout", 10000);
                zend_hash_str_update(Z_ARRVAL(final), ZEND_STRL("writeConcern"), &wc);
            }
        } else {
            if (use_txn) {
                zval tn;
                swm_new_int64(&tn, txn_number);
                add_assoc_zval(&final, "txnNumber", &tn);
            }
            if (sess && sess->snapshot && !zend_string_equals_literal(cmd_name, "getMore")
                && !zend_string_equals_literal(cmd_name, "killCursors")) {
                zval rcz;
                array_init(&rcz);
                add_assoc_string(&rcz, "level", "snapshot");
                if (Z_TYPE(sess->snapshot_time) != IS_UNDEF) { Z_TRY_ADDREF(sess->snapshot_time); add_assoc_zval(&rcz, "atClusterTime", &sess->snapshot_time); }
                zend_hash_str_update(Z_ARRVAL(final), ZEND_STRL("readConcern"), &rcz);
            } else if (sess && sess->causal && o->causal_read && Z_TYPE(sess->operation_time) != IS_UNDEF) {
                merge_read_concern(&final, hfind(&final, "readConcern"), &sess->operation_time);
            }
        }
        if (s->type != SRV_STANDALONE && s->max_wire >= 6) {
            zval *ct = &c->cluster_time;
            if (sess && Z_TYPE(sess->cluster_time) == IS_ARRAY) {
                zval *a = Z_TYPE(c->cluster_time) == IS_ARRAY ? hfind(&c->cluster_time, "clusterTime") : NULL;
                zval *b = hfind(&sess->cluster_time, "clusterTime");
                if (!a || (b && swm_timestamp_compare(b, a) > 0)) ct = &sess->cluster_time;
            }
            if (Z_TYPE_P(ct) == IS_ARRAY) {
                Z_ADDREF_P(ct);
                add_assoc_zval(&final, "$clusterTime", ct);
            }
        }
        if (!write && !in_txn && !o->txn_control) {
            if (c->topo == TOPO_SINGLE && s->type != SRV_MONGOS) {
                zval d;
                array_init(&d);
                add_assoc_string(&d, "mode", rp.mode == RP_PRIMARY ? "primaryPreferred" : (char *) rp_names[rp.mode]);
                add_assoc_zval(&final, "$readPreference", &d);
            } else if (rp.mode != RP_PRIMARY && s->type != SRV_STANDALONE) {
                zval d;
                read_pref_doc(&rp, &d);
                add_assoc_zval(&final, "$readPreference", &d);
            }
        }
        if (c->api_version) {
            add_assoc_str(&final, "apiVersion", zend_string_copy(c->api_version));
            if (c->api_strict >= 0) add_assoc_bool(&final, "apiStrict", c->api_strict);
            if (c->api_deprecation >= 0) add_assoc_bool(&final, "apiDeprecationErrors", c->api_deprecation);
        }
        if (deadline) {
            /* CSOT: timeoutMS replaces the deprecated wtimeout and maxTimeMS options */
            zval *wcz = hfind(&final, "writeConcern");
            if (wcz && Z_TYPE_P(wcz) == IS_ARRAY && hfind(wcz, "wtimeout")) {
                SEPARATE_ARRAY(wcz);
                zend_hash_str_del(Z_ARRVAL_P(wcz), ZEND_STRL("wtimeout"));
                if (!zend_hash_num_elements(Z_ARRVAL_P(wcz))) zend_hash_str_del(Z_ARRVAL(final), ZEND_STRL("writeConcern"));
            }
            if (!zend_string_equals_literal(cmd_name, "getMore") && !o->no_max_time) {
                int64_t rem = deadline - swm_now_us() - server_min_rtt(s);
                zend_hash_str_del(Z_ARRVAL(final), ZEND_STRL("maxTimeMS"));
                if (rem > 1000) add_assoc_long(&final, "maxTimeMS", (zend_long) (rem / 1000));
            }
        }
        if (sess && in_txn && !o->txn_control && sess->state == SWM_TXN_STARTING) {
            txn_started_now = 1;
            sess->state = SWM_TXN_IN_PROGRESS;
            if (s->type == SRV_MONGOS && !sess->pinned) sess->pinned = zend_string_copy(s->address);
        }

        t0 = swm_now_us();
        op_id = ++g_operation_id;
        add_assoc_str(&final, "$db", zend_string_copy(db));
        sensitive = sensitive_command(cmd_name, &final);
        {
            swm_conn *use = (swm_conn *) o->use_conn;
            if (use && use->broken && zend_string_equals_literal(cmd_name, "killCursors")) {
                /* the cursor's pinned connection broke (e.g. timeoutMS expired during a getMore, a reply may still be
                 * on its way): the server still has the cursor, kill it over a fresh connection */
                swm_conn_unpin(c, use, 1);
                o->use_conn = NULL;
                o->pinned_dead = 1;
                use = NULL;
            }
            if (!use && sess && sess->pinned_conn && (in_txn || o->txn_control)) use = (swm_conn *) sess->pinned_conn;
            pinned_use = use != NULL;
            /* the pinned connection is the server's connection: check it out like any other, unless it is gone */
            conn = use && use->broken ? NULL : pool_checkout(c, s, deadline, err);
            if (conn && use && conn != use) { pool_checkin(c, s, conn); conn = NULL; }
            if (!conn && use && err->kind == SWM_ERR_NONE) {
                swm_error_set(err, SWM_ERR_NETWORK, 0, "The connection to %s the %s is pinned to was closed",
                              ZSTR_VAL(s->address), use == (sess ? sess->pinned_conn : NULL) ? "transaction" : "cursor");
                err->flags |= SWM_ERRF_SOCKET;
                if (sess && sess->pinned_conn == use) {
                    /* the transaction's pinned connection is gone: the session must not use it again. A cursor keeps
                     * it until it is closed (load balancer spec). */
                    sess->pinned_conn = NULL;
                    swm_conn_unpin(c, use, 1);
                }
                o->pinned_dead = 1;
            }
        }
        if (conn && deadline && deadline - swm_now_us() < server_min_rtt(s)) {
            /* CSOT: the reply cannot arrive in time, the command is not sent */
            pool_checkin(c, s, conn);
            conn = NULL;
            swm_error_set(err, SWM_ERR_SERVER, 50, "Operation exceeded the timeoutMS limit: the remaining time (%lld ms) is below the server's round trip time (%lld ms)",
                          (long long) ((deadline - swm_now_us()) / 1000), (long long) (server_min_rtt(s) / 1000));
        } else if (conn && sess && sess->snapshot && s->max_wire < 13) {
            /* sessions spec: snapshot reads need MongoDB 5.0, a client error before anything is sent */
            pool_checkin(c, s, conn);
            conn = NULL;
            swm_error_set(err, SWM_ERR_PROTOCOL, 0, "Snapshot reads require MongoDB 5.0 or later");
        }
        if (!conn) {
            rc = FAILURE;
            /* pool cleared / closed and handshake network errors are retryable, a wait queue timeout is not */
            network = err->kind == SWM_ERR_NETWORK || (err->kind == SWM_ERR_TIMEOUT && !(err->flags & SWM_ERRF_POOL));
            sdam_skip = 1;
        } else {
            conn->more_to_come_next = unack;
            conn->deadline = deadline;
            /* command monitoring: started is published once a connection is checked out (it carries its id) */
            if (has_subscribers(c)) {
                started_emitted = 1;
                ev_conn_id = conn->server_conn_id;
                zval_ptr_dtor(&ev_service_id);
                ZVAL_COPY(&ev_service_id, &conn->service_id);
                zval ev;
                zval shown;
                /* like ext-mongodb, the event shows OP_MSG document sequences as arrays inside the command */
                if (o->sequences && Z_TYPE_P(o->sequences) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL_P(o->sequences))) {
                    ZVAL_ARR(&shown, zend_array_dup(Z_ARRVAL(final)));
                    fold_sequences(&shown, o->sequences);
                } else {
                    ZVAL_COPY(&shown, &final);
                }
                if (sensitive) { zval_ptr_dtor(&shown); array_init(&shown); }
                swm_new_command_event(&ev, 0, cmd_name, db, &shown, s->address, 0, op_id, op_id, NULL, conn->server_conn_id, &conn->service_id);
                zval_ptr_dtor(&shown);
                notify(c, "commandstarted", &ev);
                zval_ptr_dtor(&ev);
            }
            rc = conn_command(c, conn, ZSTR_VAL(db), &final, o->sequences, reply, raw, 1, err);
            if (rc == SUCCESS && !reply_ok(reply) && zv_long(hfind(reply, "code"), 0) == 391
                && c->auth_mechanism && zend_string_equals_literal_ci(c->auth_mechanism, "MONGODB-OIDC")) {
                /* ReauthenticationRequired: refresh the token, re-authenticate this connection, retry once */
                swm_error reauth;
                swm_error_init(&reauth);
                if (c->oidc_token) { zend_string_release(c->oidc_token); c->oidc_token = NULL; }
                zval_ptr_dtor(reply);
                ZVAL_UNDEF(reply);
                if (raw && *raw) { zend_string_release(*raw); *raw = NULL; }
                if (auth_oidc(c, conn, &reauth) == SUCCESS) {
                    rc = conn_command(c, conn, ZSTR_VAL(db), &final, o->sequences, reply, raw, 1, err);
                } else {
                    rc = FAILURE;
                    swm_error_clear(err);
                    *err = reauth;
                }
            }
            if (rc == FAILURE) {
                network = conn->broken;
                /* SDAM: errors from connections of an older generation are stale; an interrupted connection's error
                 * comes from a clear that already happened */
                if (conn->generation != s->generation || (err->flags & SWM_ERRF_POOL_CLEARED)) sdam_skip = 1;
                /* load balancer spec: a network error (not a timeout) or a state change error clears the pool of the
                 * connection's serviceId, unless the connection is from an older generation (a stale error) */
                if (c->load_balanced && !conn_stale(s, conn) && !(err->kind == SWM_ERR_TIMEOUT)
                    && (network || (err->kind == SWM_ERR_SERVER && code_in(err->code, state_change_codes)))) {
                    pool_clear_service(c, s, conn);
                }
            }
            if (pinned_use) {
                if (conn->broken && sess && sess->pinned_conn == conn) {
                    /* the transaction's pinned connection is gone: release it, the session must not use it again.
                     * A cursor keeps its broken connection pinned until it is closed (load balancer spec). */
                    sess->pinned_conn = NULL;
                    swm_conn_unpin(c, conn, 1);
                    o->pinned_dead = 1;
                } else if (conn->broken) {
                } else if (sess && sess->pinned_conn == conn
                           && (zend_string_equals_literal(cmd_name, "abortTransaction")
                               || outcome_has_label(rc, reply, err, "TransientTransactionError"))) {
                    /* load balancer spec: an abort (whatever its outcome) or a transient transaction error releases
                     * the connection; a commit keeps it, so that it can be committed again */
                    sess->pinned_conn = NULL;
                    swm_conn_unpin(c, conn, 0);
                }
            } else if (c->load_balanced && sess && in_txn && !o->txn_control && !sess->pinned_conn && !conn->broken
                       && !outcome_has_label(rc, reply, err, "TransientTransactionError")) {
                /* the transaction's first command pins the connection, even when it fails with a non-transient error
                 * (load balancer spec) */
                conn->pins++;
                sess->pinned_conn = conn;
            } else if (c->load_balanced && rc == SUCCESS && o->pin_out && reply_ok(reply)
                       && hfind(hfind(reply, "cursor"), "id") && zv_long(hfind(hfind(reply, "cursor"), "id"), 0) != 0) {
                conn->pins++;
                *o->pin_out = conn;
            }
            /* a pinned connection goes back too: the next command on it checks it out again */
            if (rc == SUCCESS && reply_ok(reply)) pool_checkin(c, s, conn);
            else checkin_later = conn;
        }
        zval_ptr_dtor(&final);

        if (rc == SUCCESS) {
            gossip_cluster_time(c, sess, reply);
            if (sess && (in_txn || o->txn_control)) keep_recovery_token(sess, reply);
            if (sess && sess->snapshot && Z_TYPE(sess->snapshot_time) == IS_UNDEF) {
                zval *at = hfind(hfind(reply, "cursor"), "atClusterTime");
                if (!at) at = hfind(reply, "atClusterTime");
                if (at && Z_TYPE_P(at) == IS_OBJECT && Z_OBJCE_P(at) == swm_ce_Timestamp) ZVAL_COPY(&sess->snapshot_time, at);
            }
            if (reply_ok(reply)) {
                zval *wce = hfind(reply, "writeConcernError");
                zval *lbl = hfind(reply, "errorLabels");
                zend_bool wce_retry = 0;
                if (wce && Z_TYPE_P(wce) == IS_ARRAY && !c->load_balanced && code_in(zv_long(hfind(wce, "code"), 0), state_change_codes)) {
                    /* SDAM: a write concern error can be a state change error as well */
                    swm_error we;
                    zval *m = hfind(wce, "errmsg");
                    swm_error_init(&we);
                    swm_error_set(&we, SWM_ERR_SERVER, zv_long(hfind(wce, "code"), 0), "%s", m && Z_TYPE_P(m) == IS_STRING ? Z_STRVAL_P(m) : "write concern error");
                    ZVAL_COPY(&we.reply, reply);
                    if (sdam_app_error(c, s, s->generation, &we, 0, s->max_wire)) recheck_srv = s;
                    swm_error_clear(&we);
                }
                if (wce && retryable && write && attempts == 0) {
                    zend_long code = zv_long(hfind(wce, "code"), 0);
                    zval *v;
                    /* MongoDB 4.4+ labels retryable write errors itself: retry on the label only */
                    if (s->max_wire < 9 && code_in(code, retryable_codes)) wce_retry = 1;
                    if (lbl && Z_TYPE_P(lbl) == IS_ARRAY) {
                        ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(lbl), v) {
                            if (Z_TYPE_P(v) == IS_STRING && !strcmp(Z_STRVAL_P(v), "RetryableWriteError")) wce_retry = 1;
                        } ZEND_HASH_FOREACH_END();
                    }
                }
                /* ok: 1 is a succeeded command, even with a writeConcernError that gets retried */
                if (has_subscribers(c) && started_emitted) {
                    zval ev;
                    zval empty;
                    array_init(&empty);
                    swm_new_command_event(&ev, 1, cmd_name, db, sensitive ? &empty : reply, s->address, swm_now_us() - t0, op_id, op_id, NULL, ev_conn_id, &ev_service_id);
                    zval_ptr_dtor(&empty);
                    notify(c, "commandsucceeded", &ev);
                    zval_ptr_dtor(&ev);
                }
                started_emitted = 0;
                if (!wce_retry) {
                    if (used_server) *used_server = zend_string_copy(s->address);
                    server_release(s);
                    if (have_implicit && o->keep_implicit) {
                        /* a cursor stays open: it keeps the session for getMore / killCursors */
                        zval *cid = hfind(hfind(reply, "cursor"), "id");
                        if (cid && zv_long(cid, 0) != 0) {
                            o->implicit_out = implicit;
                            o->implicit_kept = 1;
                            have_implicit = 0;
                        }
                    }
                    if (have_implicit) swm_session_pool_release(c, &implicit);
                    if (cmd_name) zend_string_release(cmd_name);
                    if (avoid) zend_string_release(avoid);
                    swm_error_clear(&first_err);
                    zval_ptr_dtor(&ev_service_id);
                    return SUCCESS;
                }
                swm_error_set(err, SWM_ERR_SERVER, zv_long(hfind(wce, "code"), 0), "Write concern error");
                ZVAL_COPY(&err->reply, reply);
                if (lbl && Z_TYPE_P(lbl) == IS_ARRAY) {
                    zval *l;
                    ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(lbl), l) { if (Z_TYPE_P(l) == IS_STRING) swm_error_add_label(err, Z_STRVAL_P(l)); } ZEND_HASH_FOREACH_END();
                }
                swm_error_add_label(err, "RetryableWriteError");
            } else {
                error_from_reply(err, reply);
            }
            zval_ptr_dtor(reply);
            ZVAL_UNDEF(reply);
            if (raw && *raw) { zend_string_release(*raw); *raw = NULL; }
        }

        if (has_subscribers(c) && started_emitted) {
            zval ev;
            swm_new_command_event(&ev, 2, cmd_name, db, Z_TYPE(err->reply) == IS_ARRAY && !sensitive ? &err->reply : NULL, s->address,
                                  swm_now_us() - t0, op_id, op_id, err, ev_conn_id, &ev_service_id);
            notify(c, "commandfailed", &ev);
            zval_ptr_dtor(&ev);
        }

        (void) labels_src;
        if (network) {
            /* SDAM: a network timeout while running an operation does not mark the server unknown */
            if (!sdam_skip) sdam_app_error(c, s, s->generation, err, 0, s->max_wire);
            if (sess) sess->ss.dirty = 1;
            if (iss) iss->dirty = 1;
            if (in_txn && !o->txn_control) swm_error_add_label(err, "TransientTransactionError");
            if (retryable && write) swm_error_add_label(err, "RetryableWriteError");
        } else if (!c->load_balanced && !sdam_skip && err->kind == SWM_ERR_SERVER) {
            /* state change errors (code, or legacy message) */
            if (sdam_app_error(c, s, s->generation, err, 0, s->max_wire)) recheck_srv = s;
        } else if (c->load_balanced && checkin_later && !conn_stale(s, checkin_later) && err->kind == SWM_ERR_SERVER
                   && code_in(err->code, state_change_codes)) {
            /* load balancer spec: a state change error (ok: 0 reply) clears its serviceId's pool, before the check in */
            pool_clear_service(c, s, checkin_later);
        }
        if (o->txn_control && zend_string_equals_literal(cmd_name, "commitTransaction")
            && (network || err->kind == SWM_ERR_SELECTION || (err->kind == SWM_ERR_SERVER
                && (code_in(err->code, retryable_codes) || err->code == 50 || swm_error_has_label(err, "RetryableWriteError"))))) {
            swm_error_add_label(err, "UnknownTransactionCommitResult");
        }
        if (checkin_later) { pool_checkin(c, s, checkin_later); checkin_later = NULL; }
        label_based = s->max_wire >= 9;
        {
            /* Retry policy: retryable reads / writes (once), plus the client backpressure spec: an error labelled
             * SystemOverloadedError + RetryableError is retryable for any command, up to maxAdaptiveRetries times,
             * after an exponential backoff with jitter; once an overload error is seen, every retry policy is
             * capped at maxAdaptiveRetries. */
            zend_bool normal = retryable, overload = swm_error_has_label(err, "SystemOverloadedError"), overload_retry;
            int allowed;
            if (normal && !network) {
                zend_bool lbl_retry = swm_error_has_label(err, "RetryableWriteError");
                if (err->kind != SWM_ERR_SERVER) normal = 0;
                /* writes on MongoDB 4.4+: the server decides with the RetryableWriteError label; reads: by error code */
                else if (write && label_based ? !lbl_retry : !(code_in(err->code, retryable_codes) || lbl_retry)) normal = 0;
                /* a retryable write against a server that adds labels itself must carry the label */
                else if (write && !code_in(err->code, retryable_codes) && !lbl_retry) normal = 0;
            }
            overload_retry = overload && swm_error_has_label(err, "RetryableError") && !unack
                /* a pinned connection (load balanced cursor or transaction) is retried on, unless it is gone */
                && !(pinned_use && (o->pinned_dead || network))
                && (write ? c->retry_writes : c->retry_reads)
                && (o->retryable || o->txn_control || (c->retry_reads && c->retry_writes));
            if (overload) overload_seen = 1; else non_overload_failed = 1;
            allowed = overload_seen ? (int) c->max_adaptive_retries : 1;
            /* CSOT: with timeoutMS set, retryable errors are retried until it expires (timeoutMS: 0, without end) */
            if (!overload_seen && normal && (deadline || op_timeout < 0)) allowed = INT_MAX;
            if (!(normal || overload_retry) || attempts + 1 > allowed) { server_release(s); goto fail; }
            if (deadline && swm_now_us() >= deadline) { server_release(s); goto fail; }
            /* CSOT: timeoutMS expired (our deadline, whose timer may fire a little early, or the server's maxTimeMS):
             * never retried */
            if (err->kind == SWM_ERR_SERVER && err->code == 50) { server_release(s); goto fail; }
            if (overload) {
                int64_t base = 100000, cap, backoff;   /* us */
                zval *bb = Z_TYPE(err->reply) == IS_ARRAY ? hfind(&err->reply, "baseBackoffMS") : NULL;
                if (bb && zv_long(bb, 0) > 0) base = zv_long(bb, 0) * 1000;
                cap = base << (attempts + 1 > 20 ? 20 : attempts + 1);
                if (cap > 10000000 || cap < 0) cap = 10000000;
                backoff = (cap * (int64_t) php_mt_rand_range(0, 999999)) / 1000000;
                if (deadline && swm_now_us() + backoff > deadline) { server_release(s); goto fail; }
                if (backoff > 0) swm_sleep_us(backoff);
            }
            /* retry elsewhere: another mongos (retryable reads / writes), or any other server after an overload
             * error with enableOverloadRetargeting */
            if (c->topo == TOPO_SHARDED || (overload && c->overload_retargeting)) {
                if (avoid) zend_string_release(avoid);
                avoid = zend_string_copy(s->address);
            }
            /* the transaction did not start on the server: the retry starts it again */
            if (txn_started_now && sess && sess->state == SWM_TXN_IN_PROGRESS) {
                sess->state = SWM_TXN_STARTING;
                if (sess->pinned && s->type == SRV_MONGOS) { zend_string_release(sess->pinned); sess->pinned = NULL; }
            }
            server_release(s);
        }
        attempts++;
        /* keep the previous error: if the retry cannot even select a server, that error is the one to report. An
         * error labelled NoWritesPerformed does not replace one without it (retryable writes specification: the most
         * recent error that is not NoWritesPerformed is reported, the first one if all of them are) */
        if (first_err.kind == SWM_ERR_NONE || !swm_error_has_label(err, "NoWritesPerformed")) {
            swm_error_clear(&first_err);
            first_err = *err;
        } else {
            swm_error_clear(err);
        }
        swm_error_init(err);
    }
fail:
    zval_ptr_dtor(&ev_service_id);
    if (avoid) zend_string_release(avoid);
    if (first_err.kind != SWM_ERR_NONE) {
        if (err->kind == SWM_ERR_SELECTION || (write && swm_error_has_label(err, "NoWritesPerformed"))) {
            swm_error_clear(err);
            *err = first_err;
        } else {
            swm_error_clear(&first_err);
        }
    }
    if (sess && (in_txn || o->txn_control)) {
        if (Z_TYPE(err->reply) == IS_ARRAY) keep_recovery_token(sess, &err->reply);
        /* unpin the mongos so the next attempt (a retried transaction, or a retried commit with the recoveryToken)
         * may run on another one (transactions specification) */
        if (sess->pinned && (swm_error_has_label(err, "TransientTransactionError")
                             || (o->txn_control && swm_error_has_label(err, "UnknownTransactionCommitResult")))) {
            zend_string_release(sess->pinned);
            sess->pinned = NULL;
        }
    }
    if (have_implicit) swm_session_pool_release(c, &implicit);
    if (cmd_name) zend_string_release(cmd_name);
    return FAILURE;
}
