<?php
/**
 * Process lifecycle. Connections kept across requests (PHP-FPM style): runs a php -S server (the cli-server SAPI serves every request
 * from one process, like an FPM worker) and checks that requests reuse the parked socket, that
 * disableClientPersistence opens fresh ones, and that a client closed explicitly does not park anything.
 *   php -d extension=modules/async_mongo.so testsuite/persistence.php
 * Env: SWM_RS_URI (default mongodb://127.0.0.1:27119/?replicaSet=rs0)
 */
declare(strict_types=1);

$uri = getenv('SWM_RS_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0';
$dir = sys_get_temp_dir() . '/async-mongo-persist-' . getmypid();
@mkdir($dir);
file_put_contents("$dir/index.php", <<<'PHP'
<?php
use AsyncMongo\Driver\{Command, Manager};
$opts = isset($_GET['off']) ? ['disableClientPersistence' => true] : [];
$uri = getenv('SWM_RS_URI') . (isset($_GET['hb']) ? '&heartbeatFrequencyMS=500' : '');
function run(string $uri, array $opts): string {
    $m = new Manager($uri, [], $opts);   // released at the end of the function, like most application code
    $me = $m->executeCommand('admin', new Command(['whatsmyuri' => 1]))->toArray()[0]->you;
    if (isset($_GET['close'])) $m->close();
    return $me;
}
echo json_encode(['you' => run($uri, $opts), 'pid' => getmypid()]);
PHP);

$port = 20000 + getmypid() % 20000;
$cmd = [PHP_BINARY];
foreach (explode(' ', getenv('SWM_PHP_ARGS') ?: '') as $a) if ($a !== '') $cmd[] = $a;
// the same extension as this process: add -d extension=... only when a plain child would not load it already
// (loading it twice aborts under ASan, and warns otherwise)
// (no shell in between: under ASan the preloaded runtime makes /bin/sh crash)
$probe = $cmd;
array_push($probe, '-r', 'echo extension_loaded("async_mongo") ? 1 : 0;');
$pp = proc_open($probe, [1 => ['pipe', 'w'], 2 => ['file', '/dev/null', 'w']], $ppipes);
$loaded = trim((string) stream_get_contents($ppipes[1])) === '1';
fclose($ppipes[1]);
proc_close($pp);
if (!$loaded) {
    foreach (glob(dirname(__DIR__) . '/modules/async_mongo.so') ?: [] as $so) { $cmd[] = '-d'; $cmd[] = "extension=$so"; }
}
array_push($cmd, '-S', "127.0.0.1:$port", '-t', $dir);
$proc = proc_open($cmd, [0 => ['pipe', 'r'], 1 => ['file', '/dev/null', 'w'], 2 => ['file', "$dir/server.log", 'w']], $pipes, null, ['SWM_RS_URI' => $uri] + getenv());
for ($i = 0; $i < 100 && !@fsockopen('127.0.0.1', $port); $i++) usleep(50000);

$pass = $fail = 0;
function get(int $port, string $q = ''): array
{
    $r = @file_get_contents("http://127.0.0.1:$port/?$q");
    if ($r === false) throw new RuntimeException('request failed (server crashed?)');
    return json_decode($r, true, 512, JSON_THROW_ON_ERROR);
}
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

echo "Persistence across requests (php -S)\n";
check('requests in one process reuse the parked connection', function () use ($port) {
    $a = get($port);
    $b = get($port);
    $c = get($port);
    same($a['pid'], $c['pid'], 'one server process');
    same($a['you'], $b['you'], 'second request, client address');
    same($b['you'], $c['you'], 'third request, client address');
});
check('disableClientPersistence opens a new connection per request', function () use ($port) {
    same(get($port, 'off=1')['you'] !== get($port, 'off=1')['you'], true, 'different client addresses');
});
check('an explicitly closed client parks nothing', function () use ($port) {
    $a = get($port, 'close=1&x=1');
    same($a['you'] !== get($port, 'close=1&x=1')['you'], true, 'different client addresses');
});
check('rescans after heartbeatFrequencyMS reuse the parked monitoring connection too', function () use ($port) {
    $a = get($port, 'hb=1');
    usleep(700000);
    $b = get($port, 'hb=1');
    usleep(700000);
    same($a['you'], get($port, 'hb=1')['you'], 'client address');
    same($a['you'], $b['you'], 'client address');
});
check('20 more requests, no crash', function () use ($port) {
    for ($i = 0; $i < 20; $i++) get($port, $i % 2 ? '' : 'off=1');
});

check('pcntl_fork(): the child opens its own connection, the parent keeps working', function () use ($uri) {
    if (!function_exists('pcntl_fork')) { echo "    (skipped: no pcntl)\n"; return; }
    $m = new AsyncMongo\Driver\Manager($uri);
    $you = fn () => $m->executeCommand('admin', new AsyncMongo\Driver\Command(['whatsmyuri' => 1]))->toArray()[0]->you;
    $before = $you();
    $pid = pcntl_fork();
    if ($pid === 0) {
        try { exit($you() !== $before ? 0 : 1); } catch (Throwable) { exit(2); }
    }
    pcntl_waitpid($pid, $st);
    same(pcntl_wexitstatus($st), 0, 'child exit status (1: reused the parent socket, 2: failed)');
    same($you(), $before, 'parent connection after the child exited');
});

check('Swoole: a client used before Coroutine\run() runs concurrently inside it', function () use ($uri) {
    if (!function_exists('Swoole\Coroutine\run')) { echo "    (skipped: no Swoole)\n"; return; }
    $client = new AsyncMongo\Client($uri);
    $col = $client->selectCollection('test', 'lifecycle');
    $col->findOne();                                   // connections opened outside any coroutine
    $elapsed = 0.0;
    Swoole\Coroutine\run(function () use ($col, &$elapsed) {
        $t = microtime(true);
        $wg = new Swoole\Coroutine\WaitGroup();
        for ($i = 0; $i < 10; $i++) {
            $wg->add();
            go(function () use ($col, $wg) { $col->findOne(['$where' => 'sleep(200) || true']); $wg->done(); });
        }
        $wg->wait();
        $elapsed = microtime(true) - $t;
    });
    if ($elapsed > 1.0) throw new RuntimeException(sprintf('10 x 200ms took %.2fs: the pre-run() connection blocked the worker', $elapsed));
    same($col->countDocuments() >= 0, true, 'client usable again after run()');
});

check('an exception propagating while a client or session is freed reaches its catch block', function () use ($uri, $cmd) {
    // Run in a child: before the fix, the exception was cleared by the subscriber calls made while the client closed,
    // and the script then stopped silently with exit code 0.
    $code = <<<'PHP'
use AsyncMongo\Driver\Monitoring as M;
class Sub implements M\CommandSubscriber, M\SDAMSubscriber, M\ConnectionPoolSubscriber {
    public function __call($n, $a) {}
    public function commandStarted(M\CommandStartedEvent $e): void {} public function commandSucceeded(M\CommandSucceededEvent $e): void {}
    public function commandFailed(M\CommandFailedEvent $e): void {}
    public function serverChanged($e): void {} public function serverClosed($e): void { throw new LogicException('subscriber'); }
    public function serverOpening($e): void {} public function serverHeartbeatFailed($e): void {} public function serverHeartbeatStarted($e): void {}
    public function serverHeartbeatSucceeded($e): void {} public function topologyChanged($e): void {} public function topologyClosed($e): void {}
    public function topologyOpening($e): void {}
    public function connectionPoolCreated($e): void {} public function connectionPoolReady($e): void {} public function connectionPoolCleared($e): void {}
    public function connectionPoolClosed($e): void {} public function connectionCreated($e): void {} public function connectionReady($e): void {}
    public function connectionClosed($e): void {} public function connectionCheckOutStarted($e): void {} public function connectionCheckOutFailed($e): void {}
    public function connectionCheckedOut($e): void {} public function connectionCheckedIn($e): void {}
}
M\addSubscriber(new Sub);
$uri = getenv('SWM_RS_URI');
function client_freed(string $uri) {
    $m = new AsyncMongo\Driver\Manager($uri);
    $m->executeCommand('admin', new AsyncMongo\Driver\Command(['ping' => 1]));
    throw new RuntimeException('client');
}
function session_freed(string $uri) {
    $m = new AsyncMongo\Driver\Manager($uri);
    $s = $m->startSession();
    $s->startTransaction();
    $bw = new AsyncMongo\Driver\BulkWrite(); $bw->insert(['x' => 1]);
    $m->executeBulkWrite('swm_lifecycle.unwind', $bw, ['session' => $s]);
    throw new RuntimeException('session');
}
foreach (['client_freed', 'session_freed'] as $f) {
    try { $f($uri); echo "$f: not thrown\n"; } catch (RuntimeException $e) { echo "$f: caught ", $e->getMessage(), "\n"; }
}
echo "end\n";
PHP;
    $child = $cmd;
    array_splice($child, array_search('-S', $child, true), 4, ['-r', $code]);
    $p = proc_open($child, [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pp, null, ['SWM_RS_URI' => $uri] + getenv());
    $out = stream_get_contents($pp[1]) . stream_get_contents($pp[2]);
    proc_close($p);
    same(trim($out), "client_freed: caught client\nsession_freed: caught session\nend", 'child output');
});

proc_terminate($proc);
proc_close($proc);
$log = (string) @file_get_contents("$dir/server.log");
if (preg_match('/(Fatal|Warning|Segmentation|Sanitizer)[^\n]*/', $log, $m)) { $fail++; echo "  ✗ server log: {$m[0]}\n"; }
if ($fail) echo "--- php -S log ---\n", substr($log, -6000), "\n";
array_map('unlink', glob("$dir/*"));
@rmdir($dir);
echo "\n$pass passed, $fail failed\n";
exit($fail ? 1 : 0);
