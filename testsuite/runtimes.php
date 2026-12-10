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
if (in_array($name, ['amp', 'react'], true)) {
    $vendor = getenv('SWM_VENDOR') ?: '';
    if (!is_file($vendor)) { echo "$name: set SWM_VENDOR to a composer autoload.php with amphp/amp or react/async\n"; exit(1); }
    require $vendor;
} elseif ($name === 'blocking' && is_file((string) getenv('SWM_VENDOR'))) {
    require getenv('SWM_VENDOR'); // blocking code with an event loop library installed, loaded, not running
    class_exists('Revolt\\EventLoop');
}

interface Rt
{
    /** runs fns concurrently, returns their results in order */
    public function parallel(array $fns): array;
    public function sleep(float $s): void;
    public function main(callable $fn): void;
    public function expected(): string;
}

$rt = match ($name) {
    'swoole', 'openswoole' => new class ($name) implements Rt {
        private string $ns;
        public function __construct(private string $n) { $this->ns = $n === 'openswoole' ? 'OpenSwoole' : 'Swoole'; }
        public function parallel(array $fns): array
        {
            $co = "$this->ns\\Coroutine";
            $ch = new ("$this->ns\\Coroutine\\Channel")(count($fns));
            foreach ($fns as $i => $fn) {
                $co::create(function () use ($fn, $i, $ch) {
                    try { $ch->push([$i, $fn(), null]); } catch (Throwable $e) { $ch->push([$i, null, $e]); }
                });
            }
            $out = [];
            for ($k = count($fns); $k > 0; $k--) {
                [$i, $r, $e] = $ch->pop();
                if ($e) throw $e;
                $out[$i] = $r;
            }
            ksort($out);
            return $out;
        }
        public function sleep(float $s): void { $this->ns === "OpenSwoole" ? OpenSwoole\Coroutine::usleep((int) ($s * 1e6)) : ("$this->ns\\Coroutine")::sleep($s); }
        public function main(callable $fn): void
        {
            if ($this->n === 'openswoole') { OpenSwoole\Runtime::enableCoroutine(OpenSwoole\Runtime::HOOK_ALL); OpenSwoole\Coroutine::run($fn); }
            else { Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL); Swoole\Coroutine\run($fn); }
        }
        public function expected(): string { return $this->n; }
    },
    'swow' => new class implements Rt {
        public function parallel(array $fns): array
        {
            $out = [];
            $wg = new Swow\Sync\WaitGroup();
            foreach ($fns as $i => $fn) {
                $wg->add();
                Swow\Coroutine::run(function () use ($fn, $i, &$out, $wg) { try { $out[$i] = $fn(); } finally { $wg->done(); } });
            }
            $wg->wait();
            ksort($out);
            return $out;
        }
        public function sleep(float $s): void { usleep((int) ($s * 1e6)); }
        public function main(callable $fn): void { $fn(); }
        public function expected(): string { return 'swow'; }
    },
    'amp' => new class implements Rt {
        public function parallel(array $fns): array { $r = Amp\Future\await(array_map(fn ($f) => Amp\async($f), $fns)); ksort($r); return $r; }
        public function sleep(float $s): void { Amp\delay($s); }
        public function main(callable $fn): void { Amp\async($fn)->await(); }
        public function expected(): string { return 'revolt'; }
    },
    'react' => new class implements Rt {
        public function parallel(array $fns): array { return React\Async\await(React\Promise\all(array_map(fn ($f) => React\Async\async($f)(), $fns))); }
        public function sleep(float $s): void { React\Async\delay($s); }
        public function main(callable $fn): void { React\Async\await(React\Async\async($fn)()); }
        public function expected(): string { return 'react'; }
    },
    default => new class implements Rt {
        public function parallel(array $fns): array { return array_map(fn ($f) => $f(), $fns); }
        public function sleep(float $s): void { usleep((int) ($s * 1e6)); }
        public function main(callable $fn): void { $fn(); }
        public function expected(): string { return 'blocking'; }
    },
};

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
$concurrent = $name !== 'blocking';

echo "runtime: $name\n";
$rt->main(function () use ($rt, $uri, $sep, $concurrent) {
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

    t('background tasks run: minPoolSize is filled' . ($concurrent ? '' : ' (not in blocking mode)'), function () use ($rt, $uri, $sep, $concurrent) {
        $c = new Client($uri . $sep . 'minPoolSize=2');
        $m = $c->getManager();
        $m->selectServer(new AsyncMongo\Driver\ReadPreference('primary'));
        $server = $m->selectServer(new AsyncMongo\Driver\ReadPreference('primary'));
        for ($i = 0; $i < 100 && $server->getPoolStats()['total'] < 2; $i++) $rt->sleep(0.02);
        $total = $server->getPoolStats()['total'];
        ok($concurrent ? $total >= 2 : $total === 0, "pool total $total");
        $m->close();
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

    t('slow queries overlap and the scheduler keeps running' . ($concurrent ? '' : ' (sequential)'), function () use ($rt, $coll, $concurrent) {
        $coll->replaceOne(['_id' => 'slow'], ['_id' => 'slow'], ['upsert' => true]);
        $done = false;
        $ticks = 0;
        $fns = [];
        for ($i = 0; $i < 8; $i++) {
            $fns[] = fn () => $coll->findOne(['_id' => 'slow', '$where' => 'sleep(400) || true']);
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

    t('many tasks share the pool (200 tasks x 10 ops, maxPoolSize=10)', function () use ($rt, $uri, $sep) {
        $c = (new Client($uri . $sep . 'maxPoolSize=10'))->selectCollection('swm_rt', 'pool');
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
