<?php
/**
 * Soak test: concurrent tasks run a mix of operations for a while under one runtime, and the process must stay
 * healthy: no memory growth after the warm-up, no leaked sockets, the pool within maxPoolSize, no cursors left open
 * on the server, no unexpected error.
 *   php -d extension=modules/async_mongo.so testsuite/soak.php <runtime> [seconds]
 *   runtime: swoole | openswoole | swow | amp | react | blocking  (amp, react: SWM_VENDOR = composer autoload.php)
 * Env: SWM_RS_URI (replica set, default mongodb://127.0.0.1:27119/?replicaSet=rs0), SWM_SOAK_TASKS (default 32)
 *
 * The mix: inserts, finds whose cursors need getMores (some abandoned half way, which kills them), updates,
 * aggregations, counts, bulk writes, transactions with withTransaction, duplicate key errors, and operations that hit
 * timeoutMS on purpose ($where sleeping longer than the limit).
 */
declare(strict_types=1);

use AsyncMongo\Client;
use AsyncMongo\Driver\Exception\BulkWriteException;
use AsyncMongo\Driver\Exception\ConnectionTimeoutException;
use AsyncMongo\Driver\Exception\ExecutionTimeoutException;
use AsyncMongo\Driver\ReadPreference;

$name = $argv[1] ?? 'blocking';
$seconds = (float) ($argv[2] ?? 30);
require __DIR__ . '/rt.php'; // $rt: the runtime named $name

$uri = getenv('SWM_RS_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0';
$tasks = $name === 'blocking' ? 1 : (int) (getenv('SWM_SOAK_TASKS') ?: 32);
$maxPool = 8;

/** open file descriptors of this process */
function fds(): int
{
    foreach (['/proc/self/fd', '/dev/fd'] as $d) {
        if (is_dir($d)) return count(scandir($d)) - 2;
    }
    return -1;
}

$rt->main(function () use ($rt, $uri, $seconds, $tasks, $maxPool, $name) {
    $sep = str_contains($uri, '?') ? '&' : '?';
    $client = new Client($uri . $sep . "maxPoolSize=$maxPool&appName=swm-soak");
    $admin = new Client($uri);
    $coll = $client->selectCollection('swm_soak', 'items');
    $coll->drop();
    $coll->createIndex(['k' => 1], ['unique' => true, 'sparse' => true]);
    // the queries select by task: the collection stays small and fast, so a long run measures the driver, not the
    // server scanning an ever larger collection
    $coll->createIndex(['w' => 1, 'n' => 1]);
    $server = $client->getManager()->selectServer(new ReadPreference('primary'));
    $openCursors = function () use ($admin): int {
        $s = $admin->selectDatabase('admin')->command(['serverStatus' => 1])->toArray()[0];
        return (int) $s->metrics->cursor->open->total;
    };
    $cursorsBefore = $openCursors();

    $ops = $errors = 0;
    $unexpected = [];
    $timeouts = 0;
    // the samples live in arrays allocated up front: a growing PHP array would itself show as memory growth
    $cap = (int) ($seconds / 0.5) + 64;
    $sT = new SplFixedArray($cap); $sMem = new SplFixedArray($cap); $sFds = new SplFixedArray($cap); $sPool = new SplFixedArray($cap);
    for ($i = 0; $i < $cap; $i++) { $sT[$i] = 0.0; $sMem[$i] = 0; $sFds[$i] = 0; $sPool[$i] = 0; }
    $ns = 0;
    $start = microtime(true);
    $end = $start + $seconds;
    $warm = $start + min(5.0, $seconds / 3);

    // every half second, whichever task gets there (the blocking runtime has only one)
    $lastSample = 0.0;
    $sample = function () use ($server, $maxPool, $sT, $sMem, $sFds, $sPool, $cap, &$ns, &$unexpected, &$lastSample) {
        $now = microtime(true);
        if ($now - $lastSample < 0.5) return;
        $lastSample = $now;
        gc_collect_cycles();
        $pool = $server->getPoolStats();
        if ($pool['total'] > $maxPool) $unexpected[] = "pool total {$pool['total']} > maxPoolSize $maxPool";
        if ($ns < $cap) {
            $sT[$ns] = $now; $sMem[$ns] = memory_get_usage(); $sFds[$ns] = fds(); $sPool[$ns] = $pool['total'];
            $ns++;
        }
    };

    $worker = function (int $id) use ($coll, $client, $end, $sample, &$ops, &$errors, &$unexpected, &$timeouts) {
        $n = 0;
        while (microtime(true) < $end) {
            $n++;
            $sample();
            try {
                switch ($n % 9) {
                    case 0: // a batch of documents
                        $docs = [];
                        for ($i = 0; $i < 20; $i++) $docs[] = ['w' => $id, 'n' => $n, 'i' => $i, 'pad' => str_repeat('x', 200)];
                        $coll->insertMany($docs);
                        break;
                    case 1: // a cursor that needs getMores
                        $c = 0;
                        foreach ($coll->find(['w' => $id], ['batchSize' => 7, 'limit' => 60]) as $d) $c++;
                        break;
                    case 2: // a cursor abandoned half way: killCursors
                        foreach ($coll->find([], ['batchSize' => 5]) as $i => $d) if ($i >= 8) break;
                        break;
                    case 3:
                        $coll->updateMany(['w' => $id, 'n' => ['$lt' => $n - 50]], ['$inc' => ['u' => 1]]);
                        break;
                    case 4:
                        $coll->aggregate([['$match' => ['w' => $id]], ['$group' => ['_id' => '$n', 'c' => ['$sum' => 1]]]], ['batchSize' => 3])->toArray();
                        break;
                    case 5: // a transaction
                        $s = $client->startSession();
                        try {
                            $s->withTransaction(function ($s) use ($coll, $id, $n) {
                                $coll->insertOne(['w' => $id, 'n' => $n, 'tx' => true], ['session' => $s]);
                                $coll->updateOne(['w' => $id, 'n' => $n, 'tx' => true], ['$set' => ['done' => true]], ['session' => $s]);
                            });
                        } finally { $s->endSession(); }
                        break;
                    case 6: // an expected duplicate key error
                        $k = 'k' . $id;
                        try { $coll->insertOne(['k' => $k]); $coll->insertOne(['k' => $k]); }
                        catch (BulkWriteException $e) { $errors++; }
                        $coll->deleteOne(['k' => $k]);
                        break;
                    case 7: // an operation that exceeds timeoutMS on purpose
                        try {
                            $coll->findOne(['$where' => 'sleep(50) || true'], ['timeoutMS' => 20]);
                            $unexpected[] = 'the $where query did not time out';
                        } catch (ExecutionTimeoutException | ConnectionTimeoutException $e) { $timeouts++; } // the deadline can pass while waiting for a pooled connection
                        break;
                    default:
                        $coll->countDocuments(['w' => $id]);
                        $coll->deleteMany(['w' => $id, 'n' => ['$lt' => $n - 200]]);
                }
                $ops++;
            } catch (Throwable $e) {
                $unexpected[] = "op " . ($n % 9) . ": " . get_class($e) . ": " . $e->getMessage();
                if (count($unexpected) > 20) return;
            }
        }
    };
    $fns = [];
    for ($i = 0; $i < $tasks; $i++) $fns[] = fn () => $worker($i);
    $rt->parallel($fns);

    // after the run: abandoned cursors are killed, the memory and the sockets back to the warm level
    gc_collect_cycles();
    // a cursor freed where the task could not wait (a destructor run by the cycle collector) is killed with the
    // client's next command
    $client->selectDatabase('admin')->command(['ping' => 1]);
    $rt->sleep(0.2);
    $cursorsAfter = $openCursors();
    $memEnd = memory_get_usage();
    $fdEnd = fds();
    $poolEnd = $server->getPoolStats()['total'];
    $samples = [];
    for ($i = 0; $i < $ns; $i++) $samples[] = [$sT[$i], $sMem[$i], $sFds[$i], $sPool[$i]];
    $warmSamples = array_values(array_filter($samples, fn ($s) => $s[0] >= $warm));
    $first = $warmSamples[0] ?? $samples[0] ?? [0, memory_get_usage(), fds(), 0];
    $memGrowth = $memEnd - $first[1];
    $fdGrowth = $fdEnd - $first[2];
    $elapsed = microtime(true) - $start;
    printf("%s: %d tasks, %.0f s, %d operations (%.0f/s), %d expected errors, %d timeouts, memory %+.1f KB after warm-up (peak %.1f MB), fds %+d, pool max %d, server cursors %+d\n",
        $name, count($fns), $elapsed, $ops, $ops / $elapsed, $errors, $timeouts, $memGrowth / 1024,
        memory_get_peak_usage() / 1048576, $fdGrowth, max(array_column($samples, 3) ?: [0]), $cursorsAfter - $cursorsBefore);

    $fail = $unexpected;
    if ($ops === 0) $fail[] = 'no operation completed';
    if ($timeouts === 0 && $seconds >= 10) $fail[] = 'no operation hit its timeoutMS';
    // a little slack for the allocator and PHP's own caches; a leak per operation grows far beyond it
    if ($memGrowth > 2 * 1048576) $fail[] = sprintf('memory grew by %.1f MB after the warm-up', $memGrowth / 1048576);
    // long runs: a slow leak shows as a trend, the median of the last tenth of the samples above that of the second
    $n = count($warmSamples);
    if ($seconds >= 600 && $n >= 20) {
        $median = function (array $s): int { $m = array_column($s, 1); sort($m); return $m[intdiv(count($m), 2)]; };
        $tenth = intdiv($n, 10);
        $trend = $median(array_slice($warmSamples, -$tenth)) - $median(array_slice($warmSamples, $tenth, $tenth));
        printf("  memory trend over the run: %+.1f KB\n", $trend / 1024);
        if ($trend > 1048576) $fail[] = sprintf('memory keeps growing: %+.1f MB between the start and the end of the run', $trend / 1048576);
    }
    // descriptors other than the pool's connections (monitors, the runtime's own): at the end, with nothing in flight,
    // against the warm-up level. A single sample can catch a connection the pool still counts while its socket is
    // being closed (an operation over its timeoutMS) or opened, so the warm-up level is the highest of three samples.
    // The pool itself may grow after the warm-up (up to maxPoolSize): its new connections are not a leak.
    $other = fn (array $smp) => $smp[2] - $smp[3];
    $base = $warmSamples ? max(array_map($other, array_slice($warmSamples, 0, 3))) : $other($first);
    $leaked = ($fdEnd - $poolEnd) - $base;
    if (getenv('SWM_SOAK_DEBUG')) printf("  pool at warm-up %d, at the end %d, fds at warm-up %d, at the end %d, other descriptors %d -> %d\n",
        $first[3], $poolEnd, $first[2], $fdEnd, $base, $fdEnd - $poolEnd);
    if ($leaked > 2) $fail[] = "$leaked more open descriptors (besides the pool's connections) than after the warm-up";
    if ($cursorsAfter > $cursorsBefore) $fail[] = ($cursorsAfter - $cursorsBefore) . ' cursors left open on the server';
    $coll->drop();
    $client->getManager()->close();
    if ($fail) {
        foreach (array_slice(array_unique($fail), 0, 10) as $f) echo "  \033[31m✗\033[0m $f\n";
        exit(1);
    }
    echo "  \033[32m✓\033[0m soak $name\n";
});
