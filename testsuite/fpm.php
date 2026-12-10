<?php
/**
 * php-fpm: starts a pool of php-fpm workers and talks FastCGI to it, as a web server would.
 *   - each worker keeps its connections across requests, and workers do not share them
 *   - pm.max_requests recycles workers: the server's connection count stays bounded
 *   - what a request leaves behind (an open cursor, a transaction never committed, a fatal error, exit(), an uncaught
 *     exception, a worker killed by request_terminate_timeout) does not break the next request, and leaves no cursor
 *     or transaction open on the server
 *   - memory of a worker stays flat over many requests
 * Everything runs twice: without opcache, then with opcache and the tracing JIT.
 * Needs the php:*-fpm image (docker compose --profile fpm run --rm fpm-tests). Env: SWM_RS_URI
 */
declare(strict_types=1);

use AsyncMongo\Driver\Command;
use AsyncMongo\Driver\Manager;

$uri = getenv('SWM_RS_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0';
$fpm = trim((string) shell_exec('command -v php-fpm'));
if ($fpm === '') { fwrite(STDERR, "php-fpm not found: run in the php:*-fpm image\n"); exit(1); }
$dir = sys_get_temp_dir() . '/swm-fpm-' . getmypid();
@mkdir($dir);

file_put_contents("$dir/app.php", <<<'PHP'
<?php
use AsyncMongo\Driver\{BulkWrite, Command, Manager, Query};
$uri = getenv('SWM_RS_URI');
$m = new Manager($uri);
$a = $_GET['a'] ?? 'you';
$out = ['pid' => getmypid()];
switch ($a) {
    case 'you':
        $out['you'] = $m->executeCommand('admin', new Command(['whatsmyuri' => 1]))->toArray()[0]->you;
        $out['mem'] = memory_get_usage();
        break;
    case 'library':
        $c = (new AsyncMongo\Client($uri))->selectCollection('swm_fpm', 'lib');
        $c->insertMany([['k' => getmypid(), 'v' => 1], ['k' => getmypid(), 'v' => 2]]);
        $sum = $c->aggregate([['$match' => ['k' => getmypid()]], ['$group' => ['_id' => null, 's' => ['$sum' => '$v']]]],
            ['typeMap' => ['root' => 'array']])->toArray()[0]['s'];
        $c->deleteMany(['k' => getmypid()]);
        $out['sum'] = $sum;
        break;
    case 'cursor':   // a cursor with more batches, abandoned when the request ends
        $cur = $m->executeQuery('swm_fpm.docs', new Query([], ['batchSize' => 2]));
        $n = 0;
        foreach ($cur as $d) if (++$n === 3) break;
        $GLOBALS['keep'] = $cur;   // still referenced at the end of the request
        $out['n'] = $n;
        break;
    case 'txn':      // a transaction never committed
        $s = $m->startSession();
        $s->startTransaction();
        $bw = new BulkWrite();
        $bw->update(['_id' => 'txn'], ['$inc' => ['n' => 1]], ['upsert' => true]);
        $m->executeBulkWrite('swm_fpm.txn', $bw, ['session' => $s]);
        $GLOBALS['keep'] = $s;
        break;
    case 'txn-check':  // a write to the same document must not wait for a lock the abandoned transaction holds
        $bw = new BulkWrite();
        $bw->update(['_id' => 'txn'], ['$set' => ['seen' => getmypid()]], ['upsert' => true]);
        $t = microtime(true);
        $m->executeBulkWrite('swm_fpm.txn', $bw, ['writeConcern' => new AsyncMongo\Driver\WriteConcern(1, 0, false)]);
        $out['ms'] = (int) ((microtime(true) - $t) * 1000);
        $out['n'] = $m->executeQuery('swm_fpm.txn', new Query(['_id' => 'txn']))->toArray()[0]->n ?? null;
        break;
    case 'fatal':
        $m->executeCommand('admin', new Command(['ping' => 1]));
        $f = 'no_such_function_' . mt_rand();
        $f();
        break;
    case 'exit':
        $cur = $m->executeQuery('swm_fpm.docs', new Query([], ['batchSize' => 2]));
        foreach ($cur as $d) exit('{"exited":true}');
        break;
    case 'throw':
        $m->executeCommand('admin', new Command(['ping' => 1]));
        throw new RuntimeException('uncaught');
    case 'slow':     // longer than request_terminate_timeout: the worker is killed in the middle of the query
        $m->executeCommand('swm_fpm', new Command(['find' => 'docs', 'filter' => ['$where' => 'sleep(4000) || true'], 'limit' => 1]));
        break;
}
echo json_encode($out);
PHP);

/* ---------------------------------------------------------------- a FastCGI client */
function fcgi_nv(string $n, string $v): string
{
    $len = fn (int $l) => $l < 128 ? chr($l) : pack('N', $l | 0x80000000);
    return $len(strlen($n)) . $len(strlen($v)) . $n . $v;
}

/** sends one request; read the answer with fcgi_read() */
function fcgi_send(int $port, string $script, string $query)
{
    $s = stream_socket_client("tcp://127.0.0.1:$port", $en, $es, 5);
    if (!$s) throw new RuntimeException("connect to php-fpm: $es");
    stream_set_timeout($s, 20);
    $rec = fn (int $type, string $c) => pack('CCnnCx', 1, $type, 1, strlen($c), 0) . $c;
    $p = '';
    foreach (['SCRIPT_FILENAME' => $script, 'SCRIPT_NAME' => '/' . basename($script), 'REQUEST_METHOD' => 'GET',
              'QUERY_STRING' => $query, 'REQUEST_URI' => '/' . basename($script) . "?$query", 'SERVER_PROTOCOL' => 'HTTP/1.1',
              'GATEWAY_INTERFACE' => 'CGI/1.1', 'REMOTE_ADDR' => '127.0.0.1', 'SERVER_NAME' => 'localhost', 'SERVER_PORT' => '80'] as $k => $v) {
        $p .= fcgi_nv($k, $v);
    }
    fwrite($s, $rec(1, pack('nCx5', 1, 0)) . $rec(4, $p) . $rec(4, '') . $rec(5, ''));
    return $s;
}

/** [status, body, stderr]; status 0: the worker died without an answer */
function fcgi_read($s): array
{
    $out = $err = '';
    $status = 0;
    while (!feof($s)) {
        $h = fread($s, 8);
        if ($h === '' || $h === false || strlen($h) < 8) break;
        $r = unpack('Cver/Ctype/nid/nlen/Cpad/Cres', $h);
        $c = '';
        while (strlen($c) < $r['len'] + $r['pad'] && !feof($s)) $c .= fread($s, $r['len'] + $r['pad'] - strlen($c));
        $c = substr($c, 0, $r['len']);
        if ($r['type'] === 6) $out .= $c;
        elseif ($r['type'] === 7) $err .= $c;
        elseif ($r['type'] === 3) { $status = 200; break; }
    }
    fclose($s);
    [$headers, $body] = array_pad(explode("\r\n\r\n", $out, 2), 2, '');
    if (preg_match('/^Status: (\d+)/mi', $headers, $m)) $status = (int) $m[1];
    return [$status, $body, $err];
}

function req(string $query): array
{
    global $port, $dir;
    return fcgi_read(fcgi_send($port, "$dir/app.php", $query));
}

function json(string $query): array
{
    [$st, $body, $err] = req($query);
    $j = json_decode($body, true);
    if ($st !== 200 || !is_array($j)) throw new RuntimeException("?$query: status $st, body " . substr($body, 0, 300) . ($err ? ", stderr $err" : ''));
    return $j;
}

/* ---------------------------------------------------------------- php-fpm */
$port = 21000 + getmypid() % 20000;
$proc = null;
function fpm_start(array $ini): void
{
    global $fpm, $dir, $port, $proc, $uri;
    file_put_contents("$dir/fpm.conf", <<<CONF
[global]
error_log = $dir/fpm.log
daemonize = no
log_level = notice
[app]
listen = 127.0.0.1:$port
listen.backlog = 128
pm = static
pm.max_children = 3
pm.max_requests = 40
request_terminate_timeout = 2s
clear_env = no
catch_workers_output = yes
php_admin_flag[log_errors] = on
php_admin_value[error_log] = $dir/php.log
CONF);
    @unlink("$dir/fpm.log");
    @unlink("$dir/php.log");
    $cmd = [$GLOBALS['fpm'], '-R', '-F', '-y', "$dir/fpm.conf"];
    foreach ($ini as $k => $v) array_push($cmd, '-d', "$k=$v");
    $proc = proc_open($cmd, [0 => ['file', '/dev/null', 'r'], 1 => ['file', "$dir/fpm.out", 'w'], 2 => ['file', "$dir/fpm.out", 'a']], $pipes, null, ['SWM_RS_URI' => $uri] + getenv());
    for ($i = 0; $i < 100 && !@fsockopen('127.0.0.1', $port); $i++) usleep(50000);
}

function fpm_stop(): void
{
    global $proc;
    proc_terminate($proc, SIGQUIT);
    for ($i = 0; $i < 100 && proc_get_status($proc)['running']; $i++) usleep(50000);
    proc_close($proc);
}

$pass = $fail = 0;
function check(string $name, callable $fn): void
{
    global $pass, $fail;
    try {
        $fn();
        $pass++;
        echo "  ✓ $name\n";
    } catch (Throwable $e) {
        $fail++;
        echo "  ✗ $name\n    " . $e->getMessage() . "\n";
    }
}
function same(mixed $a, mixed $b, string $what): void
{
    if ($a !== $b) throw new RuntimeException("$what: " . json_encode($a) . ' !== ' . json_encode($b));
}

$admin = new Manager($uri);
function server_status(): object
{
    global $admin;
    return $admin->executeCommand('admin', new Command(['serverStatus' => 1]))->toArray()[0];
}
/** cursors and transactions open on the server */
function open_cursors(): int { return (int) server_status()->metrics->cursor->open->total; }
function open_txns(): int { return (int) server_status()->transactions->currentOpen; }
function connections(): int { return (int) server_status()->connections->current; }

$bw = new AsyncMongo\Driver\BulkWrite();
for ($i = 0; $i < 100; $i++) $bw->insert(['i' => $i]);
$admin->executeCommand('swm_fpm', new Command(['dropDatabase' => 1]));
$admin->executeBulkWrite('swm_fpm.docs', $bw);
$admin->executeCommand('swm_fpm', new Command(['create' => 'txn']));

$opcacheSo = trim((string) shell_exec('php -r \'echo ini_get("extension_dir");\'')) . '/opcache.so';
$phases = ['no opcache' => []];
if (is_file($opcacheSo) || extension_loaded('Zend OPcache')) {
    $phases['opcache + tracing JIT'] = (extension_loaded('Zend OPcache') ? [] : ['zend_extension' => 'opcache'])
        + ['opcache.enable' => '1', 'opcache.jit' => 'tracing', 'opcache.jit_buffer_size' => '32M', 'opcache.validate_timestamps' => '0'];
}

foreach ($phases as $phase => $ini) {
    echo "php-fpm, $phase\n";
    fpm_start($ini);
    $cursors0 = open_cursors();
    $conns0 = connections();

    check('a worker reuses its connection; workers do not share one', function () {
        $byPid = [];
        for ($i = 0; $i < 30; $i++) { $j = json('a=you'); $byPid[$j['pid']][] = $j['you']; }
        foreach ($byPid as $pid => $yous) same(count(array_unique($yous)), 1, "worker $pid: client addresses");
        $all = array_map(fn ($y) => $y[0], $byPid);
        same(count(array_unique($all)), count($all), 'one connection per worker');
    });
    check('the embedded library (Client, insertMany, aggregate with a typeMap)', function () {
        for ($i = 0; $i < 6; $i++) same(json('a=library')['sum'], 3, 'sum');
    });
    check('cursors left open at the end of a request are killed', function () use ($cursors0) {
        for ($i = 0; $i < 12; $i++) same(json('a=cursor')['n'], 3, 'documents read');
        json('a=you');
        $n = open_cursors();
        if ($n > $cursors0) throw new RuntimeException('server cursors: ' . ($n - $cursors0) . ' left open');
    });
    check('a transaction never committed is aborted at the end of the request', function () {
        for ($i = 0; $i < 6; $i++) json('a=txn');
        same(open_txns(), 0, 'transactions open on the server');
        $j = json('a=txn-check');
        same($j['n'] ?? null, null, 'uncommitted increments');
        if ($j['ms'] > 1000) throw new RuntimeException("a write to the same document waited {$j['ms']} ms");
    });
    foreach (['fatal' => 'a fatal error', 'exit' => 'exit() in a cursor loop', 'throw' => 'an uncaught exception'] as $a => $what) {
        check("$what, then the worker serves the next requests", function () use ($a, $cursors0) {
            for ($i = 0; $i < 4; $i++) { req("a=$a"); json('a=you'); }
            json('a=you');
            $n = open_cursors();
            if ($n > $cursors0) throw new RuntimeException('server cursors: ' . ($n - $cursors0) . ' left open');
        });
    }
    check('a worker killed by request_terminate_timeout in the middle of a query', function () {
        [$st] = req('a=slow');
        if ($st === 200) throw new RuntimeException('the slow request was not terminated');
        for ($i = 0; $i < 6; $i++) json('a=you');
    });
    $burst = function (int $rounds, array &$mem) {
        for ($round = 0; $round < $rounds; $round++) {
            $socks = [];
            for ($k = 0; $k < 8; $k++) $socks[] = fcgi_send($GLOBALS['port'], $GLOBALS['dir'] . '/app.php', $k % 4 === 3 ? 'a=library' : 'a=you');
            foreach ($socks as $s) {
                [$st, $body] = fcgi_read($s);
                if ($st !== 200) throw new RuntimeException("status $st: " . substr($body, 0, 200));
                $j = json_decode($body, true);
                if (isset($j['mem'])) $mem[$j['pid']][] = $j['mem'];
            }
        }
        usleep(300000);
        return connections();
    };
    check('2 x 300 requests, 8 at a time, workers recycled every 40: connections stay bounded, memory flat', function () use ($conns0, $burst) {
        $mem = [];
        $first = $burst(38, $mem) - $conns0;
        /* per worker: the Manager's pool connection and monitoring connection, the same for the library's Client
         * (other driver options: another client) */
        if ($first > 3 * 4 + 2) throw new RuntimeException("server connections grew by $first");
        $second = $burst(38, $mem) - $conns0;
        if ($second > $first + 2) throw new RuntimeException("server connections grew from $first to $second over 300 more requests");
        foreach ($mem as $pid => $m) {
            if (count($m) < 10) continue;
            $d = end($m) - $m[2];
            if ($d > 256 * 1024) throw new RuntimeException("worker $pid: memory grew " . round($d / 1024) . ' KB over ' . count($m) . ' requests');
        }
        echo "    connections: +$first, then +$second\n";
    });

    fpm_stop();
    $log = (string) @file_get_contents("$dir/fpm.log") . (string) @file_get_contents("$dir/php.log") . (string) @file_get_contents("$dir/fpm.out");
    check('php-fpm log: no crash, no unexpected warning', function () use ($log) {
        if (preg_match('/signal (11|6|7|4)\b|SIGSEGV|SIGABRT|SIGBUS|Sanitizer|zend_mm_heap corrupted|Segmentation/', $log, $m)) throw new RuntimeException($m[0]);
        foreach (preg_split('/\R/', $log) as $line) {
            if (!preg_match('/PHP (Warning|Notice|Deprecated)/', $line)) continue;
            throw new RuntimeException(trim($line));
        }
    });
    if ($fail) echo "--- php-fpm log ---\n", substr($log, -4000), "\n";
}

array_map('unlink', glob("$dir/*"));
@rmdir($dir);
echo "\n$pass passed, $fail failed\n";
exit($fail ? 1 : 0);
