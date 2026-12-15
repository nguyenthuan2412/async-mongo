<?php
/**
 * Same workload as bench/node/bench.mjs, using async-mongo. Prints a JSON array.
 * BENCH_RUNTIME picks how the concurrent rows run (the sequential rows are the same code everywhere):
 *   swoole (default)  Swoole coroutines
 *   openswoole        OpenSwoole coroutines
 *   swow              Swow coroutines
 *   amp               PHP Fibers on the Revolt event loop (AMPHP v3)
 *   react             PHP Fibers on the ReactPHP loop (react/async 4)
 *   blocking          no runtime: plain blocking I/O, the "concurrent" rows run one operation at a time
 * amp / react load the composer autoloader from BENCH_VENDOR (default: amp/vendor/autoload.php).
 */
use AsyncMongo\Client;
use AsyncMongo\BSON\UTCDateTime;

$runtime = getenv('BENCH_RUNTIME') ?: 'swoole';
if ($runtime === 'amp' || $runtime === 'react') {
    require getenv('BENCH_VENDOR') ?: __DIR__ . '/amp/vendor/autoload.php';
}
// $main runs the benchmark inside the runtime; $spawn runs $workers copies of $task concurrently and waits for all
switch ($runtime) {
    case 'amp':
        $main = fn (callable $f) => Amp\async($f)->await();
        $spawn = function (int $workers, callable $task): void {
            $futures = [];
            for ($w = 0; $w < $workers; $w++) $futures[] = Amp\async($task);
            Amp\Future\await($futures);
        };
        break;
    case 'react':
        $main = fn (callable $f) => React\Async\await(React\Async\async($f)());
        $spawn = function (int $workers, callable $task): void {
            $promises = [];
            for ($w = 0; $w < $workers; $w++) $promises[] = React\Async\async($task)();
            React\Async\await(React\Promise\all($promises));
        };
        break;
    case 'swow':
        $main = fn (callable $f) => $f(); // the main program already runs in a Swow coroutine
        $spawn = function (int $workers, callable $task): void {
            $wg = new Swow\Sync\WaitGroup();
            for ($w = 0; $w < $workers; $w++) {
                $wg->add();
                Swow\Coroutine::run(function () use ($task, $wg) { $task(); $wg->done(); });
            }
            $wg->wait();
        };
        break;
    case 'openswoole':
        OpenSwoole\Runtime::enableCoroutine(OpenSwoole\Runtime::HOOK_ALL);
        $main = fn (callable $f) => OpenSwoole\Coroutine::run($f);
        $spawn = function (int $workers, callable $task): void {
            $done = new OpenSwoole\Coroutine\Channel($workers);
            for ($w = 0; $w < $workers; $w++) OpenSwoole\Coroutine::create(function () use ($task, $done) { $task(); $done->push(1); });
            for ($w = 0; $w < $workers; $w++) $done->pop();
        };
        break;
    case 'blocking':
        $main = fn (callable $f) => $f();
        $spawn = fn (int $workers, callable $task) => $task(); // one worker takes every operation
        break;
    default:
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
/**
 * async-mongo 2.x has no connection pool: a Client has one connection per server, like ext-mongodb. Applications that
 * run operations at the same moment keep a pool of Clients, as here: $size Clients, an operation takes one, runs
 * and gives it back. It plays the part of maxPoolSize in the Node.js and Java drivers. The benchmark runs exactly
 * $size tasks at once, so a free Client is always there; a pool for an application would make a task wait otherwise.
 */
final class ClientPool
{
    /** @var list<ClientSlot> */
    private array $free = [];

    public function __construct(callable $factory, int $size)
    {
        for ($i = 0; $i < $size; $i++) $this->free[] = new ClientSlot($factory());
    }

    public function get(): ClientSlot
    {
        return array_pop($this->free) ?? throw new LogicException('the pool is empty');
    }

    public function put(ClientSlot $slot): void
    {
        $this->free[] = $slot;
    }

    /** runs $fn with a Client of the pool */
    public function with(callable $fn): mixed
    {
        $slot = $this->get();
        try { return $fn($slot); } finally { $this->put($slot); }
    }
}

/** a pooled Client, with its collections kept (like the Collection objects a Node.js or Java program keeps) */
final class ClientSlot
{
    private array $cols = [];

    public function __construct(public readonly Client $client) {}

    public function col(string $name): AsyncMongo\Collection
    {
        return $this->cols[$name] ??= $this->client->selectCollection('bench', $name);
    }
}

$uri = getenv('BENCH_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0';
$N = (int) (getenv('BENCH_N') ?: 5000);
$CONC = (int) (getenv('BENCH_CONC') ?: 100);
$results = [];

$main(function () use ($uri, $N, $CONC, $spawn, &$results) {
    $doc = fn (int $i) => ['i' => $i, 'name' => 'user' . $i, 'email' => "user$i@example.com", 'age' => $i % 90, 'active' => $i % 2 === 0,
        'tags' => ['a', 'b', 'c'], 'address' => ['city' => 'Hanoi', 'zip' => '100000', 'geo' => [105.8, 21.0]], 'score' => $i * 1.5, 'created' => new UTCDateTime()];
    // fastest representation: plain PHP arrays (like plain JS objects / org.bson.Document)
    $pool = new ClientPool(fn () => new Client($uri, [], ['typeMap' => ['root' => 'array', 'document' => 'array', 'array' => 'array']]), $CONC);
    // the sequential rows hold one Client of the pool
    $seq = $pool->get();
    $client = $seq->client;
    $col = $client->selectCollection('bench', 'php');
    $col->drop();
    $warm = $client->selectCollection('bench', 'warmup_php');
    $warm->drop();
    $W = (int) (getenv('BENCH_WARMUP') ?: 2000);
    for ($i = 0; $i < $W; $i++) { $warm->insertOne($doc($i)); $warm->findOne(['i' => $i]); }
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

    $CN = $N * 4;
    $concurrent = function (string $name, callable $op) use ($bench, $CN, $CONC, $timed, $spawn) {
        $bench($name, $CN, function (&$lat) use ($CN, $CONC, $op, $timed, $spawn) {
            $next = 0;
            $spawn($CONC, function () use (&$next, &$lat, $CN, $op, $timed) {
                while ($next < $CN) { $i = $next++; $timed($lat, fn () => $op($i)); }
            });
        });
    };
    // warm-up, the same in every driver: sequential, then concurrent (which also fills the pool to $CONC connections)
    $warm->createIndex(['i' => 1]);
    $pool->put($seq); // every Client of the pool takes part in the concurrent rows
    $concurrent('warm', fn ($i) => $pool->with(fn ($c) => $c->col('warmup_php')->insertOne($doc($W + $i))));
    $concurrent('warm', fn ($i) => $pool->with(fn ($c) => $c->col('warmup_php')->findOne(['i' => $i])));
    $results = [];
    $warm->drop();

    // the concurrent rows first, right after the warm-up, on their own collection: every driver measures them in the
    // same state (a JVM that has just handled large messages runs virtual threads ~40% slower)
    $conc = $client->selectCollection('bench', 'php_conc');
    $conc->drop();
    $conc->insertMany(array_map($doc, range(0, $N - 1)));
    $conc->createIndex(['i' => 1]);
    $concurrent("findOne concurrent x$CONC", fn ($i) => $pool->with(fn ($c) => $c->col('php_conc')->findOne(['i' => $i % $N])));
    $concurrent("insertOne concurrent x$CONC", fn ($i) => $pool->with(fn ($c) => $c->col('php_conc')->insertOne($doc(200000 + $i))));

    $bench('insertOne (sequential)', $N, function (&$lat) use ($N, $col, $doc, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->insertOne($doc($i))); });
    $bench('findOne by field (sequential)', $N, function (&$lat) use ($N, $col, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->findOne(['i' => $i])); });
    $col->createIndex(['i' => 1]);
    $bench('findOne indexed (sequential)', $N, function (&$lat) use ($N, $col, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->findOne(['i' => $i])); });
    $bench('updateOne indexed (sequential)', $N, function (&$lat) use ($N, $col, $timed) { for ($i = 0; $i < $N; $i++) $timed($lat, fn () => $col->updateOne(['i' => $i], ['$inc' => ['age' => 1]])); });
    $bench('find 100 docs toArray', 500, function (&$lat) use ($col, $timed) { for ($k = 0; $k < 500; $k++) $timed($lat, fn () => $col->find(['i' => ['$gte' => $k]], ['limit' => 100])->toArray()); });
    $bench('find all 5000 docs (iterate)', 20, function (&$lat) use ($col, $timed) { for ($k = 0; $k < 20; $k++) $timed($lat, function () use ($col) { $n = 0; foreach ($col->find([]) as $d) $n++; }); });
    $bench('insertMany 1000 docs', 20, function (&$lat) use ($col, $doc, $timed) { for ($k = 0; $k < 20; $k++) $timed($lat, fn () => $col->insertMany(array_map(fn ($j) => $doc(100000 + $k * 1000 + $j), range(0, 999)))); });
    $bench('aggregate $group', 200, function (&$lat) use ($col, $timed) { for ($k = 0; $k < 200; $k++) $timed($lat, fn () => $col->aggregate([['$match' => ['age' => ['$lt' => 50]]], ['$group' => ['_id' => '$active', 'n' => ['$sum' => 1], 'avg' => ['$avg' => '$score']]]])->toArray()); });
});
echo json_encode($results), "\n";
