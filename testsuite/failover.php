<?php
/**
 * Failover under load against a three-node replica set (docker compose: rs3a/rs3b/rs3c).
 * 50 coroutines insert and read continuously while the primary is stepped down several times. With retryable
 * writes and reads every operation must succeed, nothing may be written twice, and the driver must find the new primary.
 *   SWM_RS3_URI  e.g. mongodb://rs3a:27017,rs3b:27017,rs3c:27017/?replicaSet=rs3
 *   SWM_FAILOVER_ROUNDS  number of step downs (default 3)
 */
declare(strict_types=1);

use AsyncMongo\Client;
use AsyncMongo\Driver\Exception\Exception as DriverException;
use AsyncMongo\Driver\WriteConcern;

Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL);
$uri = getenv('SWM_RS3_URI');
if (!$uri) { echo "failover tests skipped (set SWM_RS3_URI)\n"; exit(0); }
$rounds = (int) (getenv('SWM_FAILOVER_ROUNDS') ?: 3);
$failed = false;

function primary(Client $c): string
{
    return (string) $c->selectDatabase('admin')->command(['hello' => 1])->toArray()[0]['primary'];
}

Swoole\Coroutine\run(function () use ($uri, $rounds, &$failed) {
    /* heartbeat 500 ms so the driver notices the new primary quickly; majority so no acknowledged write can roll back */
    $client = new Client($uri . '&heartbeatFrequencyMS=500&serverSelectionTimeoutMS=30000&w=majority&retryWrites=true&retryReads=true');
    $coll = $client->selectCollection('swm_failover', 'c');
    $coll->drop();
    $coll->createIndex(['k' => 1], ['unique' => true]);

    $stop = false;
    $inserted = $reads = 0;
    $errors = [];
    $wg = new Swoole\Coroutine\WaitGroup();
    for ($w = 0; $w < 50; $w++) {
        $wg->add();
        go(function () use ($coll, $w, &$stop, &$inserted, &$reads, &$errors, $wg) {
            for ($i = 0; !$stop; $i++) {
                try {
                    $coll->insertOne(['k' => "$w-$i", 'w' => $w]);
                    $inserted++;
                    $coll->findOne(['k' => "$w-$i"]);
                    $reads++;
                } catch (DriverException $e) {
                    // the code, the labels and the write errors tell which retry rule did not apply
                    $info = 'code ' . $e->getCode();
                    if (method_exists($e, 'getErrorLabels') && $e->getErrorLabels()) $info .= ', labels ' . implode(',', $e->getErrorLabels());
                    if ($e instanceof AsyncMongo\Driver\Exception\BulkWriteException) {
                        foreach ($e->getWriteResult()->getWriteErrors() as $we) $info .= ', write error ' . $we->getCode();
                        if ($wce = $e->getWriteResult()->getWriteConcernError()) $info .= ', write concern error ' . $wce->getCode();
                    }
                    if ($p = $e->getPrevious()) $info .= ', previous ' . get_class($p) . ' (' . $p->getCode() . ': ' . $p->getMessage() . ')';
                    $errors[] = get_class($e) . ': ' . $e->getMessage() . " [$info]";
                }
            }
            $wg->done();
        });
    }

    $admin = new Client($uri . '&serverSelectionTimeoutMS=30000');
    for ($r = 1; $r <= $rounds; $r++) {
        /* a stepped-down node may not be re-elected for 10 s: give the set time to settle before the next round */
        Swoole\Coroutine::sleep($r === 1 ? 3 : 12);
        $before = primary($admin);
        for ($try = 1; $try <= 10; $try++) {
            try {
                $admin->getManager()->executeCommand('admin', new AsyncMongo\Driver\Command(['replSetStepDown' => 10, 'secondaryCatchUpPeriodSecs' => 10]));
                break;
            } catch (AsyncMongo\Driver\Exception\CommandException $e) {
                /* e.g. "No electable secondaries caught up": the server refused, try again */
                echo "  step down $r refused ({$e->getMessage()}), retrying\n";
                Swoole\Coroutine::sleep(2);
            } catch (DriverException) {
                break; /* the primary closes its connections while stepping down */
            }
        }
        $t = microtime(true);
        do {
            Swoole\Coroutine::sleep(0.5);
            try { $after = primary($admin); } catch (DriverException) { $after = ''; }
        } while (($after === '' || $after === $before) && microtime(true) - $t < 60);
        printf("  step down %d: %s -> %s (%.1fs), %d inserts so far\n", $r, $before, $after, microtime(true) - $t, $inserted);
        if ($after === $before || $after === '') { $errors[] = "no new primary after step down $r"; break; }
    }
    Swoole\Coroutine::sleep(2);
    $stop = true;
    $wg->wait();

    $count = $coll->countDocuments([], ['readConcern' => new AsyncMongo\Driver\ReadConcern('majority')]);
    $checks = [
        'no operation failed (retryable writes/reads hid every failover)' => !$errors,
        "every acknowledged insert is stored once ($inserted acknowledged, $count stored)" => $count === $inserted,
        'load kept running across the step downs' => $inserted > 500 && $reads > 500,
    ];
    foreach ($checks as $name => $ok) {
        echo $ok ? "  \033[32m✓\033[0m $name\n" : "  \033[31m✗ $name\033[0m\n";
        $failed = $failed || !$ok;
    }
    foreach (array_slice(array_count_values($errors), 0, 10, true) as $e => $n) echo "      {$n}× $e\n";
});

echo $failed ? "\nfailover: FAILED\n" : "\nfailover: OK\n";
exit($failed ? 1 : 0);
