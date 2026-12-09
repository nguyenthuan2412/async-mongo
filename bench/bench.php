<?php
/**
 * Same workload as bench/node/bench.mjs, using async-mongo. Prints a JSON array.
 *   BENCH_RUNTIME=swoole (default): Swoole coroutines
 *   BENCH_RUNTIME=amp:              PHP Fibers on the Revolt event loop (AMPHP v3, bench/amp/vendor)
 */
use AsyncMongo\Client;
use AsyncMongo\BSON\UTCDateTime;

$runtime = getenv('BENCH_RUNTIME') ?: 'swoole';
if ($runtime === 'amp') {
    require __DIR__ . '/amp/vendor/autoload.php';
    $main = fn (callable $f) => Amp\async($f)->await();
    // runs $workers tasks concurrently and waits for all of them
    $spawn = function (int $workers, callable $task): void {
        $futures = [];
        for ($w = 0; $w < $workers; $w++) $futures[] = Amp\async($task);
        Amp\Future\await($futures);
    };
} else {
    Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL);
    $main = fn (callable $f) => Swoole\Coroutine\run($f);
    $spawn = function (int $workers, callable $task): void {
        $wg = new Swoole\Coroutine\WaitGroup();
        for ($w = 0; $w < $workers; $w++) {
            $wg->add();
            go(function () use ($task, $wg) { $task(); $wg->done(); });
        }
        $wg->wait();
    };
}
$uri = getenv('BENCH_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0';
$N = (int) (getenv('BENCH_N') ?: 5000);
$CONC = (int) (getenv('BENCH_CONC') ?: 100);
$results = [];

$main(function () use ($uri, $N, $CONC, $spawn, &$results) {
    $doc = fn (int $i) => ['i' => $i, 'name' => 'user' . $i, 'email' => "user$i@example.com", 'age' => $i % 90, 'active' => $i % 2 === 0,
        'tags' => ['a', 'b', 'c'], 'address' => ['city' => 'Hanoi', 'zip' => '100000', 'geo' => [105.8, 21.0]], 'score' => $i * 1.5, 'created' => new UTCDateTime()];
    // fastest representation: plain PHP arrays (like plain JS objects / org.bson.Document)
    $client = new Client($uri . "&maxPoolSize=$CONC", [], ['typeMap' => ['root' => 'array', 'document' => 'array', 'array' => 'array']]);
    $col = $client->selectCollection('bench', 'php');
    $col->drop();
    $warm = $client->selectCollection('bench', 'warmup_php');
    $warm->drop();
    for ($i = 0, $W = (int) (getenv('BENCH_WARMUP') ?: 2000); $i < $W; $i++) { $warm->insertOne($doc($i)); $warm->findOne(['i' => $i]); }
    $warm->drop();
    $bench = function (string $name, int $ops, callable $fn) use (&$results) {
        $lat = [];
        $t0 = hrtime(true);
        $fn($lat);
        $ms = (hrtime(true) - $t0) / 1e6;
        sort($lat);
        $p = fn ($q) => $lat ? number_format($lat[min(count($lat) - 1, (int) floor(count($lat) * $q))], 3, '.', '') : '-';
        $results[] = ['name' => $name, 'ops' => $ops, 'ms' => $ms, 'opsSec' => $ops / $ms * 1000, 'p50' => $p(0.5), 'p99' => $p(0.99)];
    };
    $timed = function (array &$lat, callable $f) { $t = hrtime(true); $f(); $lat[] = (hrtime(true) - $t) / 1e6; };

    $bench('insertOne (sequential)', $N, function (&$lat) use ($N, $col, $doc, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->insertOne($doc($i))); });
    $bench('findOne by field (sequential)', $N, function (&$lat) use ($N, $col, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->findOne(['i' => $i])); });
    $col->createIndex(['i' => 1]);
    $bench('findOne indexed (sequential)', $N, function (&$lat) use ($N, $col, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->findOne(['i' => $i])); });
    $bench('updateOne indexed (sequential)', $N, function (&$lat) use ($N, $col, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->updateOne(['i' => $i], ['$inc' => ['age' => 1]])); });
    $bench('find 100 docs toArray', 500, function (&$lat) use ($col, $timed) { for ($k = 0; $k < 500; $k++) $timed($lat, fn () => $col->find(['i' => ['$gte' => $k]], ['limit' => 100])->toArray()); });
    $bench('find all 5000 docs (iterate)', 20, function (&$lat) use ($col, $timed) { for ($k = 0; $k < 20; $k++) $timed($lat, function () use ($col) { $n = 0; foreach ($col->find([]) as $d) $n++; }); });
    $bench('insertMany 1000 docs', 20, function (&$lat) use ($col, $doc, $timed) { for ($k = 0; $k < 20; $k++) $timed($lat, fn () => $col->insertMany(array_map(fn ($j) => $doc(100000 + $k * 1000 + $j), range(0, 999)))); });
    $bench('aggregate $group', 200, function (&$lat) use ($col, $timed) { for ($k = 0; $k < 200; $k++) $timed($lat, fn () => $col->aggregate([['$match' => ['age' => ['$lt' => 50]]], ['$group' => ['_id' => '$active', 'n' => ['$sum' => 1], 'avg' => ['$avg' => '$score']]]])->toArray()); });
    $CN = $N * 4;
    $concurrent = function (string $name, callable $op) use ($bench, $CN, $CONC, $timed, $spawn) {
        $bench("$name concurrent x$CONC", $CN, function (&$lat) use ($CN, $CONC, $op, $timed, $spawn) {
            $next = 0;
            $spawn($CONC, function () use (&$next, &$lat, $CN, $op, $timed) {
                while ($next < $CN) { $i = $next++; $timed($lat, fn () => $op($i)); }
            });
        });
    };
    $concurrent('findOne', fn ($i) => $col->findOne(['i' => $i % $N]));
    $concurrent('insertOne', fn ($i) => $col->insertOne($doc(200000 + $i)));
});
echo json_encode($results), "\n";
