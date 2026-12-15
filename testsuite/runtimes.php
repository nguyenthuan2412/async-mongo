<?php
/**
 * The same scenarios under every supported async runtime.
 *   php testsuite/runtimes.php <runtime>      runtime: swoole | openswoole | swow | amp | react | blocking
 *
 * For amp / react the composer autoloader is taken from SWM_VENDOR (path to vendor/autoload.php).
 *   SWM_RS_URI    replica set (default mongodb://127.0.0.1:27119/?replicaSet=rs0)
 *   SWM_TLS_HOST  optional, TLS server (see tls.php); SWM_TLS_CERTS directory with ca.pem
 *
 * Checks that I/O really is concurrent (slow $where queries overlap, a timer keeps ticking while queries wait),
 * that timeouts fire without blocking the scheduler, and that the driver works from the top level and from tasks.
 */
declare(strict_types=1);

use AsyncMongo\Client;
use AsyncMongo\Driver\Exception\ConnectionTimeoutException;

$name = $argv[1] ?? 'blocking';
require __DIR__ . '/rt.php'; // $rt: the runtime named $name

$pass = $fail = 0;
final class TimingFailure extends RuntimeException {}
function t(string $label, callable $fn): void
{
    global $pass, $fail;
    try {
        try { $fn(); }
        catch (TimingFailure $e) {
            // a busy CI machine can make the server itself slow (mongod logs it); a sequential driver fails twice
            echo "      (timing: {$e->getMessage()}, retrying once)\n";
            $fn();
        }
        $pass++; echo "  \033[32m✓\033[0m $label\n";
    }
    catch (Throwable $e) { $fail++; echo "  \033[31m✗ $label\033[0m: ", get_class($e), ': ', $e->getMessage(), ' @', basename($e->getFile()), ':', $e->getLine(), "\n"; }
}
function ok(bool $c, string $m = 'assertion failed'): void { if (!$c) throw new RuntimeException($m); }
function ok_timing(bool $c, string $m): void { if (!$c) throw new TimingFailure($m); }

$uri = getenv('SWM_RS_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0';
$sep = str_contains($uri, '?') ? '&' : '?';
// the tasks of $rt->parallel() overlap (the blocking runtime runs them one after the other)
$concurrent = $name !== 'blocking';
// the driver's own background tasks run (server checks). Plain code under Swow runs in Swow's main
// coroutine: the driver uses Swow there unless an event loop library is loaded (then it is that loop's code)
$background = $concurrent
    || (extension_loaded('swow') && !class_exists('Revolt\\EventLoop', false) && !class_exists('React\\EventLoop\\Loop', false));

// server monitoring streams (awaitable hellos in background tasks): wherever background tasks run, so plain code
// under Swow too; ReactPHP polls unless serverMonitoringMode=stream
$streams = $background && $name !== 'react';

/** a child process under the same runtime; returns [exit code, output, seconds] */
function child(string $name, string $code): array
{
    $file = tempnam(sys_get_temp_dir(), 'swm-rt') . '.php';
    file_put_contents($file, "<?php\ndeclare(strict_types=1);\n\$name = '$name';\nrequire " . var_export(__DIR__ . '/rt.php', true) . ";\n" . $code);
    $t = microtime(true);
    $p = proc_open([PHP_BINARY, $file], [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes);
    $out = '';
    stream_set_blocking($pipes[1], false);
    stream_set_blocking($pipes[2], false);
    while (true) {
        $out .= stream_get_contents($pipes[1]) . stream_get_contents($pipes[2]);
        $st = proc_get_status($p);
        if (!$st['running']) break;
        if (microtime(true) - $t > 30) { proc_terminate($p, 9); $out .= ' [killed after 30 s]'; break; }
        usleep(20000);
    }
    $out .= stream_get_contents($pipes[1]) . stream_get_contents($pipes[2]);
    $code = $st['running'] ? -1 : $st['exitcode'];
    proc_close($p);
    unlink($file);
    return [$code, trim($out), microtime(true) - $t];
}

echo "runtime: $name\n";
$rt->main(function () use ($rt, $uri, $sep, $concurrent, $background, $streams, $name) {
    $client = new Client($uri);
    $coll = $client->selectCollection('swm_rt', 'c');

    t('CRUD', function () use ($coll) {
        $coll->drop();
        $coll->insertMany([['_id' => 1, 'v' => 'a'], ['_id' => 2, 'v' => 'b']]);
        ok($coll->findOne(['_id' => 2])['v'] === 'b');
        ok($coll->updateOne(['_id' => 1], ['$set' => ['v' => 'z']])->getModifiedCount() === 1);
        ok($coll->countDocuments() === 2);
    });

    t('handshake reports the runtime', function () use ($client, $rt) {
        $cursor = $client->selectDatabase('admin')->command(['currentOp' => 1, '$ownOps' => true, 'active' => true]);
        $cursor->setTypeMap(['root' => 'array', 'document' => 'array', 'array' => 'array']);
        $platforms = array_map(fn ($o) => $o['clientMetadata']['platform'] ?? '', $cursor->toArray()[0]['inprog']);
        $want = $rt->expected() === 'blocking' ? 'PHP ' : '/ ' . $rt->expected();
        ok((bool) array_filter($platforms, fn ($p) => str_contains($p, $want)), 'platform ' . json_encode($platforms) . " lacks $want");
    });

    t('one connection per server, shared by every task (50 tasks)', function () use ($rt, $uri, $sep) {
        $app = 'swm-one-' . bin2hex(random_bytes(4));
        $c = (new Client($uri . $sep . "appName=$app&maxPoolSize=50"))->selectCollection('swm_rt', 'one');
        $c->drop();
        $r = $rt->parallel(array_map(fn ($i) => function () use ($c, $i) {
            for ($j = 0; $j < 5; $j++) { $c->insertOne(['i' => $i, 'j' => $j]); $c->findOne(['i' => $i]); }
            return 1;
        }, range(1, 50)));
        ok(array_sum($r) === 50);
        ok($c->countDocuments() === 250);
        // on the primary: this client's connections, monitoring included (maxPoolSize is ignored, like ext-mongodb)
        $ops = (new Client($uri))->selectDatabase('admin')->aggregate([
            ['$currentOp' => ['allUsers' => true, 'idleConnections' => true]],
            ['$match' => ['appName' => $app]],
        ])->toArray();
        ok(count($ops) >= 1 && count($ops) <= 3, count($ops) . ' connections from this client');
        $c->getManager()->close();
    });

    t('server monitoring ' . ($streams ? 'streams: awaitable hellos' : 'polls'), function () use ($rt, $uri, $sep, $streams) {
        $sub = new class implements AsyncMongo\Driver\Monitoring\SDAMSubscriber {
            public int $awaited = 0;
            public int $polled = 0;
            public function serverHeartbeatStarted($e): void { $e->isAwaited() ? $this->awaited++ : $this->polled++; }
            public function serverChanged($e): void {} public function serverClosed($e): void {} public function serverOpening($e): void {}
            public function serverHeartbeatFailed($e): void {} public function serverHeartbeatSucceeded($e): void {}
            public function topologyChanged($e): void {} public function topologyClosed($e): void {} public function topologyOpening($e): void {}
        };
        $c = new Client($uri . $sep . 'heartbeatFrequencyMS=500');
        $c->getManager()->addSubscriber($sub);
        $c->selectCollection('swm_rt', 'c')->findOne();
        // the awaitable hellos come back after heartbeatFrequencyMS (500 ms) when nothing changes
        for ($i = 0; $i < 15; $i++) { $rt->sleep(0.1); $c->getManager()->selectServer(new AsyncMongo\Driver\ReadPreference('primary')); }
        ok($streams ? $sub->awaited >= 2 : $sub->awaited === 0, "awaited heartbeats {$sub->awaited}, polled {$sub->polled}");
        $c->getManager()->close();
    });

    t('a program ends while its servers are monitored', function () use ($uri, $sep, $name, $streams) {
        // under ReactPHP only with serverMonitoringMode=stream (auto polls there)
        $opts = $sep . 'heartbeatFrequencyMS=500' . ($name === 'react' ? '&serverMonitoringMode=stream' : '');
        $count = <<<'PHP'
            $sub = new class implements AsyncMongo\Driver\Monitoring\SDAMSubscriber {
                public int $awaited = 0;
                public function serverHeartbeatStarted($e): void { if ($e->isAwaited()) $this->awaited++; }
                public function serverChanged($e): void {} public function serverClosed($e): void {} public function serverOpening($e): void {}
                public function serverHeartbeatFailed($e): void {} public function serverHeartbeatSucceeded($e): void {}
                public function topologyChanged($e): void {} public function topologyClosed($e): void {} public function topologyOpening($e): void {}
            };
            PHP;
        $uriCode = var_export($uri . $opts, true);
        $variants = [
            // the client goes away with the main function
            'local' => $count . "\n\$rt->main(function () use (\$rt, \$sub) { \$c = new AsyncMongo\\Client($uriCode); \$c->getManager()->addSubscriber(\$sub);"
                . " \$c->selectCollection('swm_rt', 'c')->findOne(); \$rt->sleep(1.2); });\necho \"done {\$sub->awaited}\\n\";",
            // the client outlives the main function, until the end of the script
            'global' => $count . "\n\$client = new AsyncMongo\\Client($uriCode);\n\$client->getManager()->addSubscriber(\$sub);\n"
                . "\$rt->main(function () use (\$rt, \$client) { \$client->selectCollection('swm_rt', 'c')->findOne(); \$rt->sleep(1.2); });\necho \"done {\$sub->awaited}\\n\";",
        ];
        foreach ($variants as $v => $code) {
            [$exit, $out, $secs] = child($name, $code);
            ok($exit === 0 && preg_match('/done (\d+)/', $out, $m), "$v: exit $exit, output: $out");
            ok(!$streams && $name !== 'react' || (int) $m[1] >= 1, "$v: no awaited heartbeat, monitoring did not stream ($out)");
            ok_timing($secs < 5.0, sprintf('%s: the program took %.1fs to end', $v, $secs));
            printf("      %s: %.2fs, %d awaited heartbeats\n", $v, $secs, $m[1]);
        }
    });

    if ($name === 'swoole' || $name === 'openswoole') t('an idle server worker keeps streaming, and stops', function () use ($uri, $sep, $name) {
        // between requests only the monitors run in the worker, yet the server's sockets keep its loop alive: the
        // monitors go on, and stop as soon as the worker is told to exit (not after max_wait_time)
        $port = random_int(20000, 40000);
        $code = '$ns = ' . var_export($name === 'openswoole' ? 'OpenSwoole' : 'Swoole', true) . ";\n" . '$uri = ' . var_export($uri . $sep . 'heartbeatFrequencyMS=500', true) . ";\n" . <<<PHP
            \$srv = new ("\$ns\\\\Http\\\\Server")('127.0.0.1', $port);
            \$srv->set(['worker_num' => 1, 'log_level' => 5, 'max_wait_time' => 3, 'hook_flags' => \$ns === 'OpenSwoole' ? OpenSwoole\\Runtime::HOOK_ALL : SWOOLE_HOOK_ALL]);
            \$srv->on('workerStart', function (\$srv) use (\$uri, \$ns) {
                \$sub = new class implements AsyncMongo\\Driver\\Monitoring\\SDAMSubscriber {
                    public int \$awaited = 0;
                    public function serverHeartbeatStarted(\$e): void { if (\$e->isAwaited()) \$this->awaited++; }
                    public function serverChanged(\$e): void {} public function serverClosed(\$e): void {} public function serverOpening(\$e): void {}
                    public function serverHeartbeatFailed(\$e): void {} public function serverHeartbeatSucceeded(\$e): void {}
                    public function topologyChanged(\$e): void {} public function topologyClosed(\$e): void {} public function topologyOpening(\$e): void {}
                };
                \$GLOBALS['mongo'] = new AsyncMongo\\Client(\$uri);
                \$GLOBALS['mongo']->getManager()->addSubscriber(\$sub);
                \$GLOBALS['sub'] = \$sub;
                ("\$ns\\\\Coroutine")::create(fn () => \$GLOBALS['mongo']->selectCollection('swm_rt', 'c')->findOne());
                ("\$ns\\\\Timer")::after(500, function () { \$GLOBALS['a0'] = \$GLOBALS['sub']->awaited; });
                ("\$ns\\\\Timer")::after(3500, function () use (\$srv) { echo 'idle awaited ', \$GLOBALS['sub']->awaited - \$GLOBALS['a0'], "\\n"; \$srv->shutdown(); });
            });
            \$srv->on('request', function () {});
            \$srv->start();
            echo "done\\n";
            PHP;
        [$exit, $out, $secs] = child($name, $code);
        ok($exit === 0 && preg_match('/idle awaited (\d+)/', $out, $m) && str_contains($out, 'done'), "exit $exit, output: $out");
        ok((int) $m[1] >= 4, "only {$m[1]} awaited heartbeats in 3 idle seconds: the monitors stopped ($out)");
        ok(!str_contains($out, 'deadlock'), "the worker waited for its coroutines: $out");
        ok_timing($secs < 6.0, sprintf('the server took %.1fs to stop', $secs));
        printf("      %d awaited heartbeats in 3 idle seconds, stopped after %.1fs\n", $m[1], $secs);
    });

    t('servers are checked again every heartbeatFrequencyMS', function () use ($rt, $uri, $sep) {
        $sub = new class implements AsyncMongo\Driver\Monitoring\SDAMSubscriber {
            public int $checks = 0;
            public function serverHeartbeatStarted($e): void { $this->checks++; }
            public function serverChanged($e): void {} public function serverClosed($e): void {} public function serverOpening($e): void {}
            public function serverHeartbeatFailed($e): void {} public function serverHeartbeatSucceeded($e): void {}
            public function topologyChanged($e): void {} public function topologyClosed($e): void {} public function topologyOpening($e): void {}
        };
        $c = new Client($uri . $sep . 'heartbeatFrequencyMS=500');
        $c->getManager()->addSubscriber($sub);
        $coll = $c->selectCollection('swm_rt', 'c');
        $coll->findOne();
        $first = $sub->checks;
        // server selection only (no I/O of its own that could run the event loop as a side effect)
        $rp = new AsyncMongo\Driver\ReadPreference('primary');
        for ($i = 0; $i < 3; $i++) { $rt->sleep(0.6); $c->getManager()->selectServer($rp); }
        $rt->sleep(0.1);
        ok($sub->checks > $first, "no server check after the first ($first)");
        $c->getManager()->close();
    });

    t('slow queries of separate clients overlap and the scheduler keeps running' . ($concurrent ? '' : ' (sequential)'), function () use ($rt, $coll, $uri, $concurrent) {
        $coll->replaceOne(['_id' => 'slow'], ['_id' => 'slow'], ['upsert' => true]);
        $done = false;
        $ticks = 0;
        $fns = [];
        // one connection per client and server: queries overlap when they use different clients
        $colls = array_map(fn () => (new Client($uri))->selectCollection('swm_rt', 'c'), range(1, 8));
        foreach ($colls as $cc) $cc->findOne(['_id' => 'slow']); // connected before the clock starts
        for ($i = 0; $i < 8; $i++) {
            $cc = $colls[$i];
            $fns[] = fn () => $cc->findOne(['_id' => 'slow', '$where' => 'sleep(400) || true']);
        }
        if ($concurrent) {
            $fns[] = function () use ($rt, &$done, &$ticks) { while (!$done) { $rt->sleep(0.02); $ticks++; } return null; };
        }
        $t = microtime(true);
        $results = $rt->parallel(array_merge(
            [function () use ($rt, $fns, &$done) { try { return $rt->parallel(array_slice($fns, 0, 8)); } finally { $done = true; } }],
            $concurrent ? [end($fns)] : []
        ));
        $el = microtime(true) - $t;
        ok(count(array_filter($results[0], fn ($d) => $d && $d['_id'] === 'slow')) === 8, 'results');
        if ($concurrent) {
            ok_timing($el < 2.0, sprintf('8 x 400 ms queries took %.2fs: not concurrent', $el));
            ok_timing($ticks >= 10, "timer ticked only $ticks times while the queries waited");
        }
        printf("      %.2fs, timer ticks %d\n", $el, $ticks);
    });

    t('tasks of one client take turns on its connection, the scheduler keeps running', function () use ($rt, $coll, $concurrent) {
        $coll->replaceOne(['_id' => 'slow'], ['_id' => 'slow'], ['upsert' => true]);
        $done = false;
        $ticks = 0;
        $fns = [];
        for ($i = 0; $i < 4; $i++) $fns[] = fn () => $coll->findOne(['_id' => 'slow', '$where' => 'sleep(200) || true']);
        $t = microtime(true);
        $results = $rt->parallel(array_merge(
            [function () use ($rt, $fns, &$done) { try { return $rt->parallel($fns); } finally { $done = true; } }],
            $concurrent ? [function () use ($rt, &$done, &$ticks) { while (!$done) { $rt->sleep(0.02); $ticks++; } return null; }] : []
        ));
        $el = microtime(true) - $t;
        ok(count(array_filter($results[0], fn ($d) => $d && $d['_id'] === 'slow')) === 4, 'results');
        ok_timing($el >= 0.75, sprintf('4 x 200 ms queries on one connection took %.2fs', $el));
        if ($concurrent) ok_timing($ticks >= 10, "timer ticked only $ticks times while the queries waited");
        printf("      %.2fs, timer ticks %d\n", $el, $ticks);
    });

    t('many tasks share the connection (200 tasks x 10 ops)', function () use ($rt, $uri) {
        $c = (new Client($uri))->selectCollection('swm_rt', 'pool');
        $c->drop();
        $fns = [];
        for ($i = 0; $i < 200; $i++) {
            $fns[] = function () use ($c, $i) {
                for ($j = 0; $j < 10; $j++) { $c->insertOne(['i' => $i, 'j' => $j]); $c->findOne(['i' => $i]); }
                return 1;
            };
        }
        ok(array_sum($rt->parallel($fns)) === 200);
        ok($c->countDocuments() === 2000);
    });

    t('socketTimeoutMS fires without blocking other tasks', function () use ($rt, $uri, $sep, $coll, $concurrent) {
        $c = (new Client($uri . $sep . 'socketTimeoutMS=300&retryReads=false'))->selectCollection('swm_rt', 'c');
        $ticks = 0;
        $done = false;
        $fns = [function () use ($c, &$done) {
            try { $c->findOne(['_id' => 'slow', '$where' => 'sleep(1500) || true']); return 'no timeout'; }
            catch (ConnectionTimeoutException | AsyncMongo\Driver\Exception\ConnectionException $e) { return 'timeout'; }
            finally { $done = true; }
        }];
        if ($concurrent) $fns[] = function () use ($rt, &$done, &$ticks) { while (!$done) { $rt->sleep(0.02); $ticks++; } return null; };
        $t = microtime(true);
        $r = $rt->parallel($fns);
        $el = microtime(true) - $t;
        ok($r[0] === 'timeout', 'got ' . $r[0]);
        ok_timing($el < 1.4, sprintf('timeout took %.2fs', $el));
        if ($concurrent) ok_timing($ticks >= 5, "timer ticked only $ticks times");
    });

    t('replica set: secondaryPreferred read and server list', function () use ($client) {
        $d = $client->selectCollection('swm_rt', 'c', ['readPreference' => new AsyncMongo\Driver\ReadPreference('secondaryPreferred')])->findOne(['_id' => 1]);
        ok($d !== null);
        $servers = $client->getManager()->getServers();
        ok(count($servers) >= 1);
    });

    t('cursor iteration with getMore across tasks', function () use ($rt, $coll) {
        $coll->drop();
        $coll->insertMany(array_map(fn ($i) => ['i' => $i], range(1, 500)));
        $r = $rt->parallel([
            fn () => iterator_count($coll->find([], ['batchSize' => 7])),
            fn () => iterator_count($coll->find([], ['batchSize' => 13])),
            fn () => iterator_count($coll->find([], ['batchSize' => 101])),
        ]);
        ok($r === [500, 500, 500], json_encode($r));
    });

    t('cursors freed by the cycle collector while other tasks wait for the connection', function () use ($rt, $uri, $coll) {
        // before PHP 8.4 a destructor run by gc_collect_cycles() cannot switch Fibers: the cursor's killCursors
        // must not wait there for the connection (it would hold the event loop, the connection would never come back)
        $c = (new Client($uri))->selectCollection('swm_rt', 'gc');
        $c->drop();
        $c->insertMany(array_map(fn ($i) => ['i' => $i], range(1, 50)));
        $openCursors = fn () => (int) $c->getManager()->executeCommand('admin', new AsyncMongo\Driver\Command(['serverStatus' => 1]))->toArray()[0]->metrics->cursor->open->total;
        $before = $openCursors();
        $t = microtime(true);
        $r = $rt->parallel(array_map(fn ($w) => function () use ($c) {
            for ($n = 0; $n < 5; $n++) {
                $cycle = new stdClass();
                $cycle->self = $cycle;
                $cycle->cursor = $c->find([], ['batchSize' => 5]);
                foreach ($cycle->cursor as $i => $d) if ($i >= 8) break;
                unset($cycle);
                gc_collect_cycles();
                $c->countDocuments([]);
            }
            return true;
        }, range(1, 4)));
        $el = microtime(true) - $t;
        ok($r === array_fill(0, 4, true), json_encode($r));
        ok($el < 4.0, sprintf('took %.2fs: tasks waited for the connection', $el));
        // every cursor was killed, at once or with a later command. A task's gc_collect_cycles() does nothing while
        // another task's collection is suspended in a destructor's killCursors: collect what is left
        gc_collect_cycles();
        $c->countDocuments([]);
        $open = $openCursors() - $before;
        ok($open <= 0, "$open cursors left open on the server");
    });

    t('a session freed in a transaction aborts it', function () use ($rt, $uri) {
        // sessions spec: ending a session (here: freeing it) aborts its transaction in progress, so the documents it
        // wrote are not locked until transactionLifetimeLimitSeconds
        $c = (new Client($uri))->selectCollection('swm_rt', 'txn_free');
        $m = $c->getManager();
        $c->drop();
        $c->insertMany([['_id' => 1, 'n' => 0], ['_id' => 2, 'n' => 0], ['_id' => 3, 'n' => 0]]);
        $r = $rt->parallel(array_map(fn ($w) => function () use ($m, $c, $w) {
            $s = $m->startSession();
            $s->startTransaction();
            $c->updateOne(['_id' => $w], ['$inc' => ['n' => 1]], ['session' => $s]);
            unset($s);
            // a write to the same document right away: a write conflict if the transaction were still open
            $c->updateOne(['_id' => $w], ['$set' => ['w' => true]], ['maxTimeMS' => 2000]);
            return true;
        }, range(1, 3)));
        ok($r === array_fill(0, 3, true), json_encode($r));
        ok($c->countDocuments(['n' => 0, 'w' => true]) === 3, 'an uncommitted increment is visible');
        $open = (int) $m->executeCommand('admin', new AsyncMongo\Driver\Command(['serverStatus' => 1]))->toArray()[0]->transactions->currentOpen;
        ok($open === 0, "$open transactions still open on the server");
    });

    $tls = getenv('SWM_TLS_HOST');
    if ($tls) {
        $certs = getenv('SWM_TLS_CERTS') ?: '/certs';
        t('TLS: CRUD and concurrent queries', function () use ($rt, $tls, $certs) {
            $c = (new Client("mongodb://$tls:27017/?tls=true&tlsCAFile=$certs/ca.pem"))->selectCollection('swm_rt', 'tls');
            $c->drop();
            $blob = str_repeat('x', 2 * 1024 * 1024);
            $r = $rt->parallel(array_map(fn ($i) => function () use ($c, $i, $blob) { $c->insertOne(['i' => $i, 'b' => $blob]); return strlen($c->findOne(['i' => $i])['b']); }, range(1, 10)));
            ok($r === array_fill(0, 10, strlen($blob)), json_encode($r));
        });
        t('TLS: untrusted certificate is rejected', function () use ($tls, $certs) {
            try {
                (new Client("mongodb://$tls:27017/?tls=true&tlsCAFile=$certs/other-ca.pem&serverSelectionTimeoutMS=1500"))->selectDatabase('admin')->command(['ping' => 1]);
            } catch (ConnectionTimeoutException) { return; }
            throw new RuntimeException('connection was accepted');
        });
        t('TLS: host name not in the certificate is rejected', function () use ($tls, $certs) {
            try {
                (new Client("mongodb://$tls-alias:27017/?tls=true&tlsCAFile=$certs/ca.pem&serverSelectionTimeoutMS=1500"))->selectDatabase('admin')->command(['ping' => 1]);
            } catch (ConnectionTimeoutException) { return; }
            throw new RuntimeException('connection was accepted');
        });
    }
});

echo "\n$name: $pass passed, $fail failed\n";
exit($fail ? 1 : 0);
