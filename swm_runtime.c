/*
 * Async runtime abstraction.
 *
 * The driver does all network I/O through PHP streams. How a stream wait is turned into something that lets other
 * work run depends on the runtime the calling code runs under:
 *
 *   swoole / openswoole  coroutine hooks (Runtime::enableCoroutine) replace the stream transports, so plain blocking
 *                        stream calls yield to the scheduler. Background tasks are Coroutine::create()d.
 *   swow                 the extension hooks the stream transports on load and the main program is a coroutine too.
 *   revolt               Fiber event loop used by AMPHP v3 (and ReactPHP through the Revolt adapter). Sockets are
 *                        switched to non blocking mode and every wait suspends the current fiber (or runs the loop
 *                        from {main}) until EventLoop::onReadable / onWritable / delay fires.
 *   react                ReactPHP event loop + react/async (Fibers): same as revolt, waits go through
 *                        Loop::addReadStream / addWriteStream / addTimer and React\Async\await().
 *   blocking             no runtime: plain blocking I/O.
 *
 * The runtime is detected on every call (async_mongo.runtime=auto) so a connection opened by blocking code can later
 * be used from inside an event loop, or forced with async_mongo.runtime=<name>.
 *
 * The event loop glue for revolt / react is a small PHP class compiled on first use (AsyncMongo\Internal\Loop),
 * independent of async_mongo.enable_library.
 *
 * This file is compiled without -mgeneral-regs-only (see config.m4): it never keeps an FP value live across a call
 * that may switch coroutines.
 */
#include "php_async_mongo.h"
#include "ext/standard/file.h"
#include "main/php_network.h"
#include "Zend/zend_observer.h"
#include "Zend/zend_smart_str.h"
#include "Zend/zend_fibers.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>

static const char *rt_names[] = {"auto", "blocking", "swoole", "openswoole", "swow", "revolt", "react"};

const char *swm_rt_name(int kind)
{
    return kind >= 0 && kind < (int) (sizeof(rt_names) / sizeof(rt_names[0])) ? rt_names[kind] : "unknown";
}

int swm_rt_parse(const char *name, size_t len)
{
    for (int i = 0; i < (int) (sizeof(rt_names) / sizeof(rt_names[0])); i++) {
        if (strlen(rt_names[i]) == len && strncasecmp(rt_names[i], name, len) == 0) return i;
    }
    return -1;
}

/* Calls into PHP fail while an exception is pending (a destructor running during unwinding, e.g. a session that
 * aborts its transaction). Park the exception around runtime calls so waits and sleeps still work, then put it back
 * (chained under any exception the call threw). */
typedef swm_exc_park_t exc_park_t;
#define exc_park swm_exc_park
#define exc_unpark swm_exc_unpark
#define exc_is_unwind swm_exc_is_unwind

static zend_class_entry *find_class(const char *lc_name, size_t len)
{
    return zend_hash_str_find_ptr(EG(class_table), lc_name, len);
}

static zend_long call_static_long(zend_class_entry *ce, const char *method, size_t mlen)
{
    zval r;
    zend_long v = -1;
    exc_park_t st;
    exc_park(&st);
    zend_call_method(NULL, ce, NULL, method, mlen, &r, 0, NULL, NULL);
    if (EG(exception)) zend_clear_exception();
    exc_unpark(&st);
    if (Z_TYPE(r) == IS_LONG) v = Z_LVAL(r);
    zval_ptr_dtor(&r);
    return v;
}

/* the swoole / openswoole coroutine class (OpenSwoole 22 also keeps the Swoole\ names) */
static zend_class_entry *swoole_co_ce(int kind)
{
    if (kind == SWM_RT_OPENSWOOLE) {
        zend_class_entry *ce = find_class(ZEND_STRL("openswoole\\coroutine"));
        return ce ? ce : find_class(ZEND_STRL("swoole\\coroutine"));
    }
    return find_class(ZEND_STRL("swoole\\coroutine"));
}

zend_class_entry *swm_swoole_co_ce(void)
{
    zend_class_entry *ce = swoole_co_ce(SWM_RT_SWOOLE);
    return ce ? ce : find_class(ZEND_STRL("openswoole\\coroutine"));
}

static zend_bool module_loaded(const char *name, size_t len)
{
    return zend_hash_str_exists(&module_registry, name, len);
}

static zend_bool revolt_available(void)
{
    /* Revolt\\EventLoop is autoloaded on first use; amphp/amp v3 (functions loaded by composer) always runs on it */
    return find_class(ZEND_STRL("revolt\\eventloop")) != NULL || zend_hash_str_exists(EG(function_table), ZEND_STRL("amp\\async"));
}

static zend_bool react_available(void)
{
    /* react/async's functions are loaded by the composer autoloader; React\\EventLoop\\Loop is autoloaded on first use */
    return zend_hash_str_exists(EG(function_table), ZEND_STRL("react\\async\\await"));
}

static zend_bool path_has(const zend_string *path, const char *a, const char *b)
{
    return php_memnstr(ZSTR_VAL(path), a, strlen(a), ZSTR_VAL(path) + ZSTR_LEN(path))
        || php_memnstr(ZSTR_VAL(path), b, strlen(b), ZSTR_VAL(path) + ZSTR_LEN(path));
}

/* With both AMPHP and ReactPHP installed, the Fiber the code runs in tells which loop owns it: react/async starts
 * its fibers with a closure declared in react/async, Revolt (AMPHP) with one declared in revolt/event-loop or amphp. */
static int fiber_owner(void)
{
    zend_fiber *fiber = EG(active_fiber);
    zend_function *fn = fiber ? fiber->fci_cache.function_handler : NULL;
    if (!fn || fn->type != ZEND_USER_FUNCTION || !fn->op_array.filename) return SWM_RT_AUTO;
    zend_string *file = fn->op_array.filename;
    if (path_has(file, "/react/async/", "\\react\\async\\")) return SWM_RT_REACT;
    if (path_has(file, "/revolt/event-loop/", "\\revolt\\event-loop\\")
        || path_has(file, "/amphp/amp/", "\\amphp\\amp\\")) return SWM_RT_REVOLT;
    return SWM_RT_AUTO;
}

/* The runtime the current call runs under. Cheap: module lookups and class table lookups, plus a getCid() call only
 * when Swoole / OpenSwoole is loaded. */
int swm_rt_current(void)
{
    int forced = (int) SWMG(runtime);
    if (forced > SWM_RT_AUTO) {
        /* forced, but fall back to blocking when the runtime is not usable right now */
        switch (forced) {
            case SWM_RT_SWOOLE:
            case SWM_RT_OPENSWOOLE: {
                zend_class_entry *ce = swoole_co_ce(forced);
                return ce && call_static_long(ce, ZEND_STRL("getcid")) > 0 ? forced : SWM_RT_BLOCKING;
            }
            case SWM_RT_SWOW: return module_loaded(ZEND_STRL("swow")) ? forced : SWM_RT_BLOCKING;
            case SWM_RT_REVOLT: return revolt_available() ? forced : SWM_RT_BLOCKING;
            case SWM_RT_REACT: return react_available() ? forced : SWM_RT_BLOCKING;
            default: return forced;
        }
    }
    if (module_loaded(ZEND_STRL("openswoole"))) {
        zend_class_entry *ce = swoole_co_ce(SWM_RT_OPENSWOOLE);
        if (ce && call_static_long(ce, ZEND_STRL("getcid")) > 0) return SWM_RT_OPENSWOOLE;
    } else if (module_loaded(ZEND_STRL("swoole"))) {
        zend_class_entry *ce = swoole_co_ce(SWM_RT_SWOOLE);
        if (ce && call_static_long(ce, ZEND_STRL("getcid")) > 0) return SWM_RT_SWOOLE;
    }
    if (module_loaded(ZEND_STRL("swow"))) {
        /* Swow coroutines are not PHP Fibers: when the Revolt / ReactPHP loop is in use, or the code runs inside a
         * Fiber with one of them installed, the code belongs to that event loop (Swow I/O there would stall it) */
        zend_bool loop_in_use = find_class(ZEND_STRL("revolt\\eventloop")) || find_class(ZEND_STRL("react\\eventloop\\loop"));
        if (!loop_in_use && !(EG(active_fiber) && (revolt_available() || react_available()))) return SWM_RT_SWOW;
    }
    zend_bool revolt = revolt_available(), react = react_available();
    if (revolt && react && EG(active_fiber)) {
        int owner = fiber_owner();
        if (owner != SWM_RT_AUTO) return owner;
    }
    /* a loop that is already in use wins; with both installed and neither used yet Revolt is chosen
     * (async_mongo.runtime=react overrides) */
    if (find_class(ZEND_STRL("revolt\\eventloop"))) return SWM_RT_REVOLT;
    if (find_class(ZEND_STRL("react\\eventloop\\loop")) && react) return SWM_RT_REACT;
    if (revolt) return SWM_RT_REVOLT;
    if (react) return SWM_RT_REACT;
    return SWM_RT_BLOCKING;
}

zend_bool swm_rt_polling(int kind)
{
    return kind == SWM_RT_REVOLT || kind == SWM_RT_REACT;
}

/* A task of the runtime may wait here. Not on a Fiber based runtime where PHP forbids switching Fibers, e.g. in a
 * destructor called by the cycle collector before PHP 8.4: a wait would fall back to a blocking poll that holds the
 * whole event loop, so whatever it waits for (a pooled connection another task holds) never comes. */
zend_bool swm_rt_can_suspend(void)
{
    return !(zend_fiber_switch_blocked() && swm_rt_polling(swm_rt_current()));
}

/* Connect (and TLS handshake) through the event loop with a non blocking socket. Not when Swow is loaded: Swow
 * implements the socket streams itself and cannot drive a non blocking handshake from a Fiber, so the connection
 * is made the usual (Swow hooked) way and only the reads and writes go through the loop. */
zend_bool swm_rt_polling_connect(int kind)
{
    return swm_rt_polling(kind) && !module_loaded(ZEND_STRL("swow"));
}

zend_bool swm_in_coroutine(void)
{
    return swm_rt_current() != SWM_RT_BLOCKING;
}

/* ------------------------------------------------------------------ PHP glue for the fiber event loops */
static const char loop_glue[] =
    "namespace AsyncMongo\\Internal;\n"
    "/** @internal event loop glue of the async-mongo extension */\n"
    "final class Loop {\n"
    "    public static function revoltWait($stream, bool $write, int $timeoutUs, bool $unref = false): bool {\n"
    "        $s = \\Revolt\\EventLoop::getSuspension();\n"
    "        $done = false;\n"
    "        $ready = function () use (&$done, $s) { if (!$done) { $done = true; $s->resume(true); } };\n"
    "        $id = $write ? \\Revolt\\EventLoop::onWritable($stream, $ready) : \\Revolt\\EventLoop::onReadable($stream, $ready);\n"
    "        $t = $timeoutUs > 0 ? \\Revolt\\EventLoop::delay($timeoutUs / 1e6, function () use (&$done, $s) { if (!$done) { $done = true; $s->resume(false); } }) : null;\n"
    "        /* a server monitor's wait does not keep the loop running */\n"
    "        if ($unref) { \\Revolt\\EventLoop::unreference($id); if ($t !== null) \\Revolt\\EventLoop::unreference($t); }\n"
    "        try { return $s->suspend(); }\n"
    "        finally { \\Revolt\\EventLoop::cancel($id); if ($t !== null) \\Revolt\\EventLoop::cancel($t); }\n"
    "    }\n"
    "    public static function revoltSleep(int $us, bool $unref = false): void {\n"
    "        $s = \\Revolt\\EventLoop::getSuspension();\n"
    "        $done = false;\n"
    "        /* if the suspension fails or ends another way, the timer must not resume it later */\n"
    "        $t = \\Revolt\\EventLoop::delay($us / 1e6, function () use (&$done, $s) { if (!$done) { $done = true; $s->resume(); } });\n"
    "        if ($unref) \\Revolt\\EventLoop::unreference($t);\n"
    "        try { $s->suspend(); }\n"
    "        finally { $done = true; \\Revolt\\EventLoop::cancel($t); }\n"
    "    }\n"
    "    public static function revoltSpawn(callable $fn, mixed ...$args): void {\n"
    "        /* its own Fiber, like Amp\\\\async(): the task suspends on its own, not on the loop's callback fiber */\n"
    "        \\Revolt\\EventLoop::queue(static fn () => (new \\Fiber(\\Closure::fromCallable($fn)))->start(...$args));\n"
    "    }\n"
    "    public static function reactWait($stream, bool $write, int $timeoutUs): bool {\n"
    "        $loop = \\React\\EventLoop\\Loop::get();\n"
    "        $d = new \\React\\Promise\\Deferred();\n"
    "        $cb = fn () => $d->resolve(true);\n"
    "        $write ? $loop->addWriteStream($stream, $cb) : $loop->addReadStream($stream, $cb);\n"
    "        $t = $timeoutUs > 0 ? $loop->addTimer($timeoutUs / 1e6, fn () => $d->resolve(false)) : null;\n"
    "        try { return \\React\\Async\\await($d->promise()); }\n"
    "        finally { $write ? $loop->removeWriteStream($stream) : $loop->removeReadStream($stream); if ($t !== null) $loop->cancelTimer($t); }\n"
    "    }\n"
    "    public static function reactSleep(int $us): void {\n"
    "        $d = new \\React\\Promise\\Deferred();\n"
    "        \\React\\EventLoop\\Loop::addTimer($us / 1e6, fn () => $d->resolve(null));\n"
    "        \\React\\Async\\await($d->promise());\n"
    "    }\n"
    "    /* a server monitor waits for an awaitable hello reply: true when the stream is readable */\n"
    "    public static function readable($stream, int $kind, int $timeoutUs): bool {\n"
    "        switch ($kind) {\n"
    "            case 2: case 3:\n"
    "                /* not System::waitEvent() with a timeout: when the socket gets readable in the loop pass where its\n"
    "                 * timer fires, it resumes the task twice, the second time on a freed waiter (Swoole 5.1, OpenSwoole) */\n"
    "                if (\\Swoole\\Runtime::getHookFlags() & \\SWOOLE_HOOK_STREAM_FUNCTION) {\n"
    "                    $r = [$stream]; $w = $e = null;\n"
    "                    return @\\stream_select($r, $w, $e, \\intdiv($timeoutUs, 1000000), $timeoutUs % 1000000) > 0;\n"
    "                }\n"
    "                /* stream functions not hooked: a poll without timeout every 20 ms */\n"
    "                $os = $kind === 3 && \\class_exists(\\OpenSwoole\\Coroutine::class);\n"
    "                $end = \\hrtime(true) + $timeoutUs * 1000;\n"
    "                for (;;) {\n"
    "                    if ($os ? \\OpenSwoole\\Coroutine\\System::waitEvent($stream, \\SWOOLE_EVENT_READ, 0) : \\Swoole\\Coroutine\\System::waitEvent($stream, \\SWOOLE_EVENT_READ, 0)) return true;\n"
    "                    $left = \\intdiv($end - \\hrtime(true), 1000);\n"
    "                    if ($left <= 0) return false;\n"
    "                    if ($os) \\OpenSwoole\\Coroutine::usleep(\\max(1000, \\min($left, 20000))); else \\Swoole\\Coroutine::sleep(\\max(0.001, \\min($left, 20000) / 1e6));\n"
    "                }\n"
    "            case 4: $r = [$stream]; $w = $e = null; return \\stream_select($r, $w, $e, \\intdiv($timeoutUs, 1000000), $timeoutUs % 1000000) > 0;\n"
    "            case 5: return self::revoltWait($stream, false, $timeoutUs, true);\n"
    "            case 6: return self::reactWait($stream, false, $timeoutUs);\n"
    "        }\n"
    "        return true;\n"
    "    }\n"
    "    /* Swoole / OpenSwoole: whether anything but the server monitors keeps the scheduler running */\n"
    "    public static function othersAlive(int $kind, int $monitors, int $waits): bool {\n"
    "        $st = ($kind === 3 && \\class_exists(\\OpenSwoole\\Coroutine::class) ? \\OpenSwoole\\Coroutine::stats() : \\Swoole\\Coroutine::stats());\n"
    "        /* the AIO threads' pipe (DNS lookups of the hooked sockets) is an event that does not keep the scheduler running */\n"
    "        return ($st['coroutine_num'] ?? 0) > $monitors || ($st['event_num'] ?? 0) > $waits + (($st['aio_worker_num'] ?? 0) > 0 ? 1 : 0);\n"
    "    }\n"
    "    public static function reactSpawn(callable $fn, mixed ...$args): void {\n"
    "        \\React\\EventLoop\\Loop::futureTick(fn () => \\React\\Async\\async($fn)(...$args));\n"
    "    }\n"
    "}\n"
    "final class Parker {\n"
    "    private bool $permit = false;\n"
    "    private bool $armed = false;\n"
    "    private $ch = null;\n"
    "    private $impl = null;\n"
    "    public function __construct(private int $kind) {\n"
    "        if ($kind === 2) $this->ch = new \\Swoole\\Coroutine\\Channel(1);\n"
    "        elseif ($kind === 3) $this->ch = \\class_exists(\\OpenSwoole\\Coroutine\\Channel::class) ? new \\OpenSwoole\\Coroutine\\Channel(1) : new \\Swoole\\Coroutine\\Channel(1);\n"
    "        elseif ($kind === 4) $this->ch = new \\Swow\\Channel(1);\n"
    "    }\n"
    "    public function park(int $timeoutUs): bool {\n"
    "        switch ($this->kind) {\n"
    "            case 2: case 3:\n"
    "                // at least 1 ms: OpenSwoole refuses a timer under 1 ms, and the pop would then wait forever\n"
    "                return $this->ch->pop($timeoutUs > 0 ? \\max($timeoutUs, 1000) / 1e6 : -1) === true;\n"
    "            case 4:\n"
    "                try { return $this->ch->pop($timeoutUs > 0 ? \\max(1, \\intdiv($timeoutUs + 999, 1000)) : -1) === true; }\n"
    "                catch (\\Swow\\ChannelException $e) { return false; }\n"
    "            case 5:\n"
    "                if ($this->permit) { $this->permit = false; return true; }\n"
    "                $s = \\Revolt\\EventLoop::getSuspension();\n"
    "                $this->impl = $s;\n"
    "                $this->armed = true;\n"
    "                $t = $timeoutUs > 0 ? \\Revolt\\EventLoop::delay($timeoutUs / 1e6, function () use ($s) { if ($this->armed) { $this->armed = false; $s->resume(false); } }) : null;\n"
    "                try { return $s->suspend() === true; }\n"
    "                finally { $this->armed = false; $this->impl = null; if ($t !== null) \\Revolt\\EventLoop::cancel($t); }\n"
    "            case 6:\n"
    "                if ($this->permit) { $this->permit = false; return true; }\n"
    "                $d = new \\React\\Promise\\Deferred();\n"
    "                $this->impl = $d;\n"
    "                $this->armed = true;\n"
    "                $t = $timeoutUs > 0 ? \\React\\EventLoop\\Loop::addTimer($timeoutUs / 1e6, function () use ($d) { if ($this->armed) { $this->armed = false; $d->resolve(false); } }) : null;\n"
    "                try { return \\React\\Async\\await($d->promise()) === true; }\n"
    "                finally { $this->armed = false; $this->impl = null; if ($t !== null) \\React\\EventLoop\\Loop::cancelTimer($t); }\n"
    "        }\n"
    "        return false;\n"
    "    }\n"
    "    public function unpark(): void {\n"
    "        switch ($this->kind) {\n"
    "            case 2: case 3:\n"
    "                // outside any coroutine (the scheduler has ended, e.g. objects freed at shutdown) the waiting\n"
    "                // coroutine cannot run again, and Channel::push() would be a fatal error\n"
    "                if (($this->kind === 3 && \\class_exists(\\OpenSwoole\\Coroutine::class) ? \\OpenSwoole\\Coroutine::getCid() : \\Swoole\\Coroutine::getCid()) < 0) return;\n"
    "                if ($this->ch->isEmpty()) $this->ch->push(true);\n"
    "                return;\n"
    "            case 4:\n"
    "                if ($this->ch->getLength() === 0) $this->ch->push(true);\n"
    "                return;\n"
    "        }\n"
    "        if (!$this->armed) { $this->permit = true; return; }\n"
    "        $this->armed = false;\n"
    "        if ($this->kind === 5) $this->impl->resume(true); else $this->impl->resolve(true);\n"
    "    }\n"
    "}\n";

static zend_class_entry *loop_ce(void)
{
    zend_class_entry *ce = find_class(ZEND_STRL("asyncmongo\\internal\\loop"));
    if (!ce) {
        if (zend_eval_stringl((char *) loop_glue, sizeof(loop_glue) - 1, NULL, "@async-mongo/loop-glue") != SUCCESS) return NULL;
        ce = find_class(ZEND_STRL("asyncmongo\\internal\\loop"));
    }
    return ce;
}

/* Calls AsyncMongo\Internal\Loop::<method>(args). Exceptions thrown by the loop (e.g. the fiber was cancelled)
 * are left in EG(exception) for the caller. */
static int loop_call(const char *method, uint32_t argc, zval *argv, zval *ret)
{
    zend_class_entry *ce;
    zend_function *fn = NULL;
    zend_string *lc;
    exc_park_t st;
    int rc;
    exc_park(&st);
    ce = loop_ce();
    if (ce) {
        lc = zend_string_init(method, strlen(method), 0);
        fn = zend_hash_find_ptr_lc(&ce->function_table, lc);
        zend_string_release(lc);
    }
    if (!fn) { ZVAL_UNDEF(ret); exc_unpark(&st); return FAILURE; }
    zend_call_known_function(fn, NULL, ce, ret, argc, argv, NULL);
    rc = SUCCESS;
    if (EG(exception)) {
        rc = FAILURE;
        if (exc_is_unwind()) {
            if (st.ex) OBJ_RELEASE(st.ex); /* unwinding wins over the parked exception */
            return FAILURE;
        }
        /* e.g. a re-entrant suspend from a destructor running in {main}: the caller falls back to blocking */
        zend_clear_exception();
    }
    exc_unpark(&st);
    return rc;
}

/* ------------------------------------------------------------------ sleep / spawn */
static int call_func(const char *name, uint32_t argc, zval *argv)
{
    zval r;
    int rc;
    exc_park_t st;
    exc_park(&st);
    rc = swm_call_function(name, &r, argc, argv);
    if (rc == SUCCESS) zval_ptr_dtor(&r);
    else if (EG(exception)) zend_clear_exception();
    exc_unpark(&st);
    return rc;
}

void swm_sleep_us(int64_t us)
{
    int kind = swm_rt_current();
    zval a, r;
    if (us < 1000) us = 1000;
    switch (kind) {
        case SWM_RT_SWOOLE:
        case SWM_RT_OPENSWOOLE: {
            exc_park_t st;
            zend_bool failed;
            exc_park(&st);
            if (kind == SWM_RT_OPENSWOOLE) {
                /* OpenSwoole 22+: sleep(int $seconds), usleep(int $microseconds) */
                ZVAL_LONG(&a, (zend_long) us);
                zend_call_method(NULL, swoole_co_ce(kind), NULL, ZEND_STRL("usleep"), &r, 1, &a, NULL);
            } else {
                ZVAL_DOUBLE(&a, (double) us / 1e6);
                zend_call_method(NULL, swoole_co_ce(kind), NULL, ZEND_STRL("sleep"), &r, 1, &a, NULL);
            }
            failed = EG(exception) != NULL;
            if (failed) zend_clear_exception();
            exc_unpark(&st);
            zval_ptr_dtor(&r);
            if (!failed) return;
            break;
        }
        case SWM_RT_SWOW:
            /* Swow hooks usleep() */
            ZVAL_LONG(&a, (zend_long) us);
            if (call_func("usleep", 1, &a) == SUCCESS) return;
            break;
        case SWM_RT_REVOLT:
        case SWM_RT_REACT: {
            ZVAL_LONG(&a, (zend_long) us);
            if (loop_call(kind == SWM_RT_REVOLT ? "revoltSleep" : "reactSleep", 1, &a, &r) == SUCCESS) { zval_ptr_dtor(&r); return; }
            zval_ptr_dtor(&r);
            if (exc_is_unwind()) return;
            break; /* the loop cannot suspend here: sleep blocking */
        }
        default:
            break;
    }
    usleep((useconds_t) us);
}

/* Runs fn(args...) concurrently. FAILURE when the current runtime cannot run tasks concurrently: the caller then
 * does the work inline. */
int swm_rt_spawn(const char *fn, uint32_t argc, zval *argv)
{
    int kind = swm_rt_current();
    zval all[8], callee, ret;
    int rc = FAILURE;
    exc_park_t st;
    if (kind == SWM_RT_BLOCKING || argc > 6) return FAILURE;
    exc_park(&st);
    ZVAL_STRING(&all[0], fn);
    for (uint32_t i = 0; i < argc; i++) ZVAL_COPY_VALUE(&all[i + 1], &argv[i]);
    switch (kind) {
        case SWM_RT_SWOOLE:
        case SWM_RT_OPENSWOOLE:
            ZVAL_STRING(&callee, kind == SWM_RT_OPENSWOOLE && find_class(ZEND_STRL("openswoole\\coroutine")) ? "OpenSwoole\\Coroutine::create" : "Swoole\\Coroutine::create");
            rc = call_user_function(NULL, NULL, &callee, &ret, argc + 1, all);
            zval_ptr_dtor(&callee);
            if (rc == SUCCESS && (EG(exception) || Z_TYPE(ret) == IS_FALSE)) rc = FAILURE;
            zval_ptr_dtor(&ret);
            break;
        case SWM_RT_SWOW:
            ZVAL_STRING(&callee, "Swow\\Coroutine::run");
            rc = call_user_function(NULL, NULL, &callee, &ret, argc + 1, all);
            zval_ptr_dtor(&callee);
            if (rc == SUCCESS && EG(exception)) rc = FAILURE;
            zval_ptr_dtor(&ret);
            break;
        case SWM_RT_REVOLT:
        case SWM_RT_REACT:
            /* outside a Fiber the event loop may never run (Revolt / ReactPHP installed, plain blocking code): a
             * queued task would wait for it forever, the caller does the work itself */
            if (!EG(active_fiber)) break;
            rc = loop_call(kind == SWM_RT_REVOLT ? "revoltSpawn" : "reactSpawn", argc + 1, all, &ret);
            zval_ptr_dtor(&ret);
            break;
    }
    if (EG(exception)) zend_clear_exception();
    exc_unpark(&st);
    zval_ptr_dtor(&all[0]);
    return rc;
}

/* ------------------------------------------------------------------ stream waits (revolt / react) */

/* Waits until the stream is readable (write=0) or writable. 1 ready, 0 timed out, -1 error (exception pending or
 * the loop glue is unavailable). timeout_us <= 0 waits forever. */
int swm_rt_wait(int kind, php_stream *stream, zend_bool write, int64_t timeout_us)
{
    zval args[3], ret;
    int rc;
    if (!stream->res) return -1;
    ZVAL_RES(&args[0], stream->res);
    Z_ADDREF(args[0]);
    ZVAL_BOOL(&args[1], write);
    ZVAL_LONG(&args[2], timeout_us > 0 ? (zend_long) timeout_us : 0);
    rc = loop_call(kind == SWM_RT_REACT ? "reactWait" : "revoltWait", 3, args, &ret);
    zval_ptr_dtor(&args[0]);
    if (rc == FAILURE) {
        php_socket_t fd;
        zval_ptr_dtor(&ret);
        if (exc_is_unwind()) return -1;
        /* the loop cannot suspend in this context (e.g. a destructor running in {main} while {main} waits on the
         * loop): wait blocking for this one operation */
        if (php_stream_cast(stream, PHP_STREAM_AS_SOCKETD | PHP_STREAM_CAST_INTERNAL, (void **) &fd, 0) == SUCCESS && fd >= 0) {
            struct timeval tv;
            int r;
            tv.tv_sec = (time_t) (timeout_us / 1000000);
            tv.tv_usec = (suseconds_t) (timeout_us % 1000000);
            r = php_pollfd_for(fd, write ? POLLOUT : (POLLIN | POLLPRI), timeout_us > 0 ? &tv : NULL);
            return r > 0 ? 1 : (r == 0 ? 0 : -1);
        }
        return -1;
    }
    rc = zend_is_true(&ret) ? 1 : 0;
    zval_ptr_dtor(&ret);
    return rc;
}

/* ------------------------------------------------------------------ server monitors (streaming protocol) */

/* Waits until the stream is readable, without reading: 1 readable, 0 timed out, -1 error / the task is being
 * destroyed, -2 no way to wait here (the caller reads, which waits). Under Revolt the wait does not keep the event
 * loop running. */
int swm_rt_readable(php_stream *stream, int64_t timeout_us)
{
    int kind = swm_rt_current();
    zval args[3], ret;
    int rc;
    if (kind == SWM_RT_BLOCKING || !stream->res) return -2;
    ZVAL_RES(&args[0], stream->res);
    Z_ADDREF(args[0]);
    ZVAL_LONG(&args[1], kind);
    ZVAL_LONG(&args[2], timeout_us > 0 ? (zend_long) timeout_us : 1);
    rc = loop_call("readable", 3, args, &ret);
    zval_ptr_dtor(&args[0]);
    if (rc == FAILURE) {
        zval_ptr_dtor(&ret);
        return exc_is_unwind() ? -1 : -2;
    }
    rc = zend_is_true(&ret) ? 1 : 0;
    zval_ptr_dtor(&ret);
    return rc;
}

/* A sleep of a server monitor: under Revolt it does not keep the event loop running */
void swm_rt_sleep_bg(int64_t us)
{
    int kind = swm_rt_current();
    if (kind == SWM_RT_REVOLT) {
        zval a[2], r;
        if (us < 1000) us = 1000;
        ZVAL_LONG(&a[0], (zend_long) us);
        ZVAL_TRUE(&a[1]);
        if (loop_call("revoltSleep", 2, a, &r) == SUCCESS) { zval_ptr_dtor(&r); return; }
        zval_ptr_dtor(&r);
        if (exc_is_unwind()) return;
    }
    swm_sleep_us(us);
}

/* the Swoole / OpenSwoole Server object of this process, if there is one: found by a walk over the object store (at
 * most every 5 s while there is none), then remembered by its handle */
static uint32_t g_server_handle = 0;
static int64_t g_server_search = 0;

static zend_bool is_server_object(zend_object *o, zend_class_entry *a, zend_class_entry *b)
{
    return IS_OBJ_VALID(o) && ((a && instanceof_function(o->ce, a)) || (b && instanceof_function(o->ce, b)));
}

static zend_object *server_object(void)
{
    zend_class_entry *a = find_class(ZEND_STRL("swoole\\server")), *b = find_class(ZEND_STRL("openswoole\\server"));
    int64_t now;
    if (!a && !b) return NULL;
    if (g_server_handle && g_server_handle < EG(objects_store).top
        && is_server_object(EG(objects_store).object_buckets[g_server_handle], a, b)) {
        return EG(objects_store).object_buckets[g_server_handle];
    }
    g_server_handle = 0;
    now = swm_now_us();
    if (g_server_search && now - g_server_search < 5000000) return NULL;
    g_server_search = now;
    for (uint32_t i = 1; i < EG(objects_store).top; i++) {
        if (is_server_object(EG(objects_store).object_buckets[i], a, b)) {
            g_server_handle = i;
            return EG(objects_store).object_buckets[i];
        }
    }
    return NULL;
}

/* a server worker that is stopping (getWorkerStatus() is SWOOLE_WORKER_EXIT): the monitors must not hold it up until
 * max_wait_time */
static zend_bool worker_exiting(void)
{
    zend_object *o = server_object();
    zval r;
    zend_bool exiting = 0;
    exc_park_t st;
    int er;
    if (!o) return 0;
    exc_park(&st);
    er = EG(error_reporting);
    EG(error_reporting) = 0; /* not a worker (a user process): no warning */
    zend_call_method(o, o->ce, NULL, ZEND_STRL("getworkerstatus"), &r, 0, NULL, NULL);
    EG(error_reporting) = er;
    if (EG(exception)) zend_clear_exception();
    exiting = Z_TYPE(r) == IS_LONG && Z_LVAL(r) == 3; /* SWOOLE_WORKER_EXIT */
    zval_ptr_dtor(&r);
    exc_unpark(&st);
    return exiting;
}

/* Whether the process has work besides the server monitors (monitors: their tasks, waits: those of them waiting for a
 * socket right now). Swoole / OpenSwoole: Coroutine\run() returns once nothing but them is left, and a server worker
 * stops, so they stop then. The other runtimes: always (Revolt's monitors do not keep the loop running, the others stop
 * at shutdown). */
zend_bool swm_rt_others_alive(int monitors, int waits)
{
    int kind = swm_rt_current();
    zval args[3], ret;
    zend_bool alive = 1;
    if (kind != SWM_RT_SWOOLE && kind != SWM_RT_OPENSWOOLE) return 1;
    ZVAL_LONG(&args[0], kind);
    ZVAL_LONG(&args[1], monitors);
    ZVAL_LONG(&args[2], waits);
    if (loop_call("othersAlive", 3, args, &ret) == SUCCESS) alive = zend_is_true(&ret);
    zval_ptr_dtor(&ret);
    return alive && !worker_exiting();
}

/* ------------------------------------------------------------------ park / unpark (connection pool wait queue) */
int swm_rt_parker_new(zval *out)
{
    int kind = swm_rt_current();
    zend_class_entry *ce;
    zval k;
    exc_park_t st;
    ZVAL_UNDEF(out);
    if (kind == SWM_RT_BLOCKING) return FAILURE;
    exc_park(&st);
    ce = loop_ce() ? find_class(ZEND_STRL("asyncmongo\\internal\\parker")) : NULL;
    if (ce && object_init_ex(out, ce) == SUCCESS) {
        ZVAL_LONG(&k, kind);
        zend_call_known_instance_method_with_1_params(ce->constructor, Z_OBJ_P(out), NULL, &k);
    }
    if (EG(exception)) {
        zend_clear_exception();
        zval_ptr_dtor(out);
        ZVAL_UNDEF(out);
    }
    exc_unpark(&st);
    return Z_TYPE_P(out) == IS_OBJECT ? SUCCESS : FAILURE;
}

int swm_rt_park(zval *parker, int64_t timeout_us)
{
    zval a, r;
    int rc;
    exc_park_t st;
    exc_park(&st);
    ZVAL_LONG(&a, timeout_us > 0 ? (zend_long) timeout_us : 0);
    zend_call_method(Z_OBJ_P(parker), Z_OBJCE_P(parker), NULL, ZEND_STRL("park"), &r, 1, &a, NULL);
    if (EG(exception)) {
        if (exc_is_unwind()) {
            if (st.ex) OBJ_RELEASE(st.ex);
            zval_ptr_dtor(&r);
            return -1;
        }
        /* e.g. the loop cannot suspend in this context: the caller falls back to polling */
        zend_clear_exception();
        rc = -2;
    } else {
        rc = zend_is_true(&r) ? 1 : 0;
    }
    zval_ptr_dtor(&r);
    exc_unpark(&st);
    return rc;
}

void swm_rt_unpark(zval *parker)
{
    zval r;
    exc_park_t st;
    if (Z_TYPE_P(parker) != IS_OBJECT) return;
    exc_park(&st);
    zend_call_method(Z_OBJ_P(parker), Z_OBJCE_P(parker), NULL, ZEND_STRL("unpark"), &r, 0, NULL, NULL);
    zval_ptr_dtor(&r);
    if (EG(exception)) zend_clear_exception();
    exc_unpark(&st);
}

/* Switches the stream between blocking and non blocking mode to match the runtime. Returns the runtime. */
int swm_io_prepare(php_stream *stream, zend_bool *nonblock)
{
    int kind = swm_rt_current();
    zend_bool want = swm_rt_polling(kind);
    if (want != *nonblock) {
        php_stream_set_option(stream, PHP_STREAM_OPTION_BLOCKING, want ? 0 : 1, NULL);
        *nonblock = want;
    }
    return kind;
}

/* Reads up to len bytes. > 0 bytes read; 0 never; -1 closed / error; -2 timed out. */
ssize_t swm_io_read(php_stream *stream, zend_bool *nonblock, char *buf, size_t len, int64_t timeout_us)
{
    int kind = swm_io_prepare(stream, nonblock);
    for (;;) {
        ssize_t n = php_stream_read(stream, buf, len);
        int w;
        if (n > 0) return n;
        if (!*nonblock || n < 0 || stream->eof) return -1;
        w = swm_rt_wait(kind, stream, 0, timeout_us);
        if (w == 0) return -2;
        if (w < 0) return -1;
    }
}

/* Writes up to len bytes. > 0 bytes written; -1 closed / error; -2 timed out. */
ssize_t swm_io_write(php_stream *stream, zend_bool *nonblock, const char *buf, size_t len, int64_t timeout_us)
{
    int kind = swm_io_prepare(stream, nonblock);
    for (;;) {
        ssize_t n = php_stream_write(stream, buf, len);
        int w;
        if (n > 0) return n;
        if (!*nonblock || n < 0 || stream->eof) return -1;
        w = swm_rt_wait(kind, stream, 1, timeout_us);
        if (w == 0) return -2;
        if (w < 0) return -1;
    }
}

/* Non blocking connect for the fiber runtimes: resolves the host (getaddrinfo, blocking like PHP's own transports)
 * and tries each address with an asynchronous connect, waiting for writability through the event loop.
 * target is "tcp://host:port" or "unix://path". The stream is returned in non blocking mode. */
/* Like the @ operator: PHP warnings raised by stream / OpenSSL internals are not shown; the driver reports the failure
 * in its exception instead. An error observer (it sees suppressed errors too) collects every message, because the
 * useful one ("certificate verify failed") usually comes before the generic last one ("Failed to enable crypto"). */
ZEND_TLS smart_str g_quiet_buf;
ZEND_TLS int g_quiet_depth;

static void quiet_observer(int type, zend_string *file, uint32_t line, zend_string *message)
{
    const char *m, *p;
    size_t len;
    (void) file; (void) line;
    if (g_quiet_depth <= 0 || !(type & (E_WARNING | E_NOTICE | E_CORE_WARNING | E_COMPILE_WARNING | E_USER_WARNING))) return;
    m = ZSTR_VAL(message);
    len = ZSTR_LEN(message);
    /* drop the "Class::method(): " prefix added by php_error_docref */
    if ((p = strstr(m, "(): ")) && (size_t) (p - m) < 200) { len -= (size_t) (p + 4 - m); m = p + 4; }
    while (len && (m[len - 1] == '\n' || m[len - 1] == ' ')) len--;
    if (ZSTR_LEN(message) && g_quiet_buf.s && ZSTR_LEN(g_quiet_buf.s)) smart_str_appends(&g_quiet_buf, "; ");
    smart_str_appendl(&g_quiet_buf, m, len);
}

void swm_quiet_minit(void)
{
    zend_observer_error_register(quiet_observer);
}

void swm_quiet_begin(swm_quiet *q)
{
    q->error_reporting = EG(error_reporting);
    q->mark = g_quiet_buf.s ? ZSTR_LEN(g_quiet_buf.s) : 0;
    g_quiet_depth++;
    EG(error_reporting) = 0;
}

zend_string *swm_quiet_end(swm_quiet *q)
{
    zend_string *out = NULL;
    size_t len = g_quiet_buf.s ? ZSTR_LEN(g_quiet_buf.s) : 0;
    EG(error_reporting) = q->error_reporting;
    g_quiet_depth--;
    if (len > q->mark) {
        const char *from = ZSTR_VAL(g_quiet_buf.s) + q->mark;
        size_t n = len - q->mark;
        if (n >= 2 && from[0] == ';' && from[1] == ' ') { from += 2; n -= 2; }
        /* "OpenSSL Error messages:\nerror:..." reads better on one line */
        out = zend_string_init(from, n, 0);
        for (size_t i = 0; i < ZSTR_LEN(out); i++) if (ZSTR_VAL(out)[i] == '\n') ZSTR_VAL(out)[i] = ' ';
        ZSTR_LEN(g_quiet_buf.s) = q->mark;
    }
    if (g_quiet_depth == 0) smart_str_free(&g_quiet_buf);
    return out;
}

php_stream *swm_io_connect(int kind, const char *scheme, const char *host, int port, int64_t timeout_us,
                           php_stream_context *ctx, zend_string **errstr, int *errcode)
{
    int64_t deadline = swm_now_us() + (timeout_us > 0 ? timeout_us : 10000000);
    struct timeval tv = {0, 0};
    struct sockaddr **addrs = NULL;
    zend_string *err_text = NULL;
    php_stream *stream = NULL;
    int n;

    if (strcmp(scheme, "unix") == 0) {
        zend_string *t = zend_strpprintf(0, "unix://%s", host);
        stream = php_stream_xport_create(ZSTR_VAL(t), ZSTR_LEN(t), 0, STREAM_XPORT_CLIENT | STREAM_XPORT_CONNECT, NULL, &tv, ctx, errstr, errcode);
        zend_string_release(t);
        if (stream) php_stream_set_option(stream, PHP_STREAM_OPTION_BLOCKING, 0, NULL);
        return stream;
    }
    {
        swm_quiet q;
        zend_string *w;
        swm_quiet_begin(&q);
        n = php_network_getaddresses(host, SOCK_STREAM, &addrs, &err_text);
        w = swm_quiet_end(&q);
        if (w) zend_string_release(w);
    }
    if (n <= 0) {
        *errstr = err_text ? err_text : zend_strpprintf(0, "php_network_getaddresses: getaddrinfo for %s failed", host);
        return NULL;
    }
    for (int i = 0; i < n && !stream; i++) {
        char ip[INET6_ADDRSTRLEN];
        struct sockaddr *sa = addrs[i];
        zend_string *target;
        php_stream *s;
        php_socket_t fd;
        int w;
        if (sa->sa_family == AF_INET6) inet_ntop(AF_INET6, &((struct sockaddr_in6 *) sa)->sin6_addr, ip, sizeof(ip));
        else if (sa->sa_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *) sa)->sin_addr, ip, sizeof(ip));
        else continue;
        target = sa->sa_family == AF_INET6 ? zend_strpprintf(0, "%s://[%s]:%d", scheme, ip, port) : zend_strpprintf(0, "%s://%s:%d", scheme, ip, port);
        if (*errstr) { zend_string_release(*errstr); *errstr = NULL; }
        s = php_stream_xport_create(ZSTR_VAL(target), ZSTR_LEN(target), 0, STREAM_XPORT_CLIENT | STREAM_XPORT_CONNECT_ASYNC,
                                    NULL, &tv, ctx, errstr, errcode);
        zend_string_release(target);
        if (!s) continue;
        php_stream_set_option(s, PHP_STREAM_OPTION_BLOCKING, 0, NULL);
        w = swm_rt_wait(kind, s, 1, deadline - swm_now_us());
        if (w == 1 && php_stream_cast(s, PHP_STREAM_AS_SOCKETD, (void **) &fd, 0) == SUCCESS && fd >= 0) {
            int soerr = 0;
            socklen_t sl = sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *) &soerr, &sl) == 0 && soerr == 0) { stream = s; break; }
            *errcode = soerr;
            if (*errstr) zend_string_release(*errstr);
            *errstr = zend_string_init(strerror(soerr), strlen(strerror(soerr)), 0);
        } else if (w == 0) {
            if (*errstr) zend_string_release(*errstr);
            *errstr = zend_string_init(ZEND_STRL("connection timed out"), 0);
            *errcode = ETIMEDOUT;
        }
        php_stream_close(s);
        if (EG(exception) || swm_now_us() >= deadline) break;
    }
    php_network_freeaddresses(addrs);
    if (err_text && err_text != *errstr) zend_string_release(err_text);
    return stream;
}

/* TLS client handshake on a non blocking stream, waiting through the event loop. */
int swm_io_tls_handshake(int kind, php_stream *stream, int64_t timeout_us, zend_string **errstr)
{
    int64_t deadline = swm_now_us() + (timeout_us > 0 ? timeout_us : 10000000);
    const char *why = "TLS handshake failed";
    swm_quiet q;
    zend_string *msg;
    int rc = FAILURE;
    swm_quiet_begin(&q);
    if (php_stream_xport_crypto_setup(stream, STREAM_CRYPTO_METHOD_TLS_CLIENT, NULL) >= 0) {
        for (;;) {
            int r = php_stream_xport_crypto_enable(stream, 1);
            int64_t rem;
            if (r > 0) { rc = SUCCESS; break; }
            if (r < 0 || EG(exception)) break;
            rem = deadline - swm_now_us();
            if (rem <= 0 || swm_rt_wait(kind, stream, 0, rem) != 1) { why = "TLS handshake timed out"; break; }
        }
    }
    msg = swm_quiet_end(&q);
    if (rc == FAILURE && errstr) {
        if (*errstr) zend_string_release(*errstr);
        *errstr = msg ? zend_strpprintf(0, "%s: %s", why, ZSTR_VAL(msg)) : zend_string_init(why, strlen(why), 0);
    }
    if (msg) zend_string_release(msg);
    return rc;
}
