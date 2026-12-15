<?php
// Memory stability + abandoned cursor cleanup with the mongodb/mongodb style API.
use AsyncMongo\Client;
use AsyncMongo\Driver\Session;
Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL);
$failed = false;
Swoole\Coroutine\run(function () use (&$failed) {
    $client = new Client(getenv('SWM_RS_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0');
    $coll = $client->selectCollection('swm_leak', 'x');
    $coll->drop();
    $coll->insertMany(array_map(fn ($i) => ['i' => $i, 's' => str_repeat('x', 100)], range(1, 50)));
    $round = function () use ($client, $coll) {
        for ($i = 0; $i < 200; $i++) {
            $coll->insertOne(['k' => $i]);
            $coll->find([], ['batchSize' => 7])->toArray();
            $cur = $coll->find([], ['batchSize' => 5]);
            $cur->rewind();
            unset($cur); // abandoned cursor -> killCursors queue
            $coll->updateOne(['k' => $i], ['$set' => ['v' => 1]]);
            try { $coll->insertOne(['_id' => 1]); $coll->insertOne(['_id' => 1]); } catch (Throwable) {}
            $s = $client->startSession();
            $s->withTransaction(fn (Session $s) => $coll->deleteOne(['k' => $i], ['session' => $s]));
            $s->endSession();
        }
    };
    $round();
    gc_collect_cycles();
    $m1 = memory_get_usage();
    $round();
    $round();
    gc_collect_cycles();
    $m2 = memory_get_usage();
    printf("memory before=%d after=%d delta=%d bytes\n", $m1, $m2, $m2 - $m1);
    $client->selectDatabase('admin')->command(['ping' => 1]); // flushes queued killCursors
    // this test's cursors only: other suites may have left some (they live as long as their session, 30 minutes)
    $open = count($client->selectDatabase('admin')->aggregate([['$currentOp' => ['idleCursors' => true, 'allUsers' => true]],
        ['$match' => ['type' => 'idleCursor', 'ns' => 'swm_leak.x']]])->toArray());
    echo "open server cursors: $open\n";
    $coll->drop();
    $failed = ($m2 - $m1) > 64 * 1024 || $open > 0;

    // A task waits for the connection, the operation using it times out and closes it, the waiting task opens a new
    // one. 2.0.0 before its release kept the waiting task's wake-up handle (two objects) every time.
    $wait = function () use ($coll) {
        for ($i = 0; $i < 200; $i++) {
            $wg = new Swoole\Coroutine\WaitGroup(2);
            go(function () use ($coll, $wg) {
                try { $coll->findOne(['$where' => 'sleep(100) || true'], ['timeoutMS' => 30]); } catch (Throwable) {}
                $wg->done();
            });
            go(function () use ($coll, $wg) { $coll->findOne([]); $wg->done(); });
            $wg->wait();
        }
    };
    $coll->insertOne(['i' => 1]);
    $wait();
    gc_collect_cycles();
    $id1 = spl_object_id(new stdClass());
    $wait();
    gc_collect_cycles();
    $id2 = spl_object_id(new stdClass());
    echo "objects kept by 200 waits for a connection that closed: " . ($id2 - $id1) . "\n";
    $coll->drop();
    // the id of a new object is the last freed slot, which varies by a few dozen; the bug kept two per wait
    if ($id2 - $id1 > 100) $failed = true;
});

// A Manager whose subscriber references it back (a service registering itself) is a reference cycle: the cycle
// collector must free it, with its sockets. 1.0.0 kept every such client open until the end of the process.
final class LeakSelfSubscriber implements AsyncMongo\Driver\Monitoring\CommandSubscriber
{
    public ?AsyncMongo\Driver\Manager $manager = null;
    public function commandStarted(AsyncMongo\Driver\Monitoring\CommandStartedEvent $e): void {}
    public function commandSucceeded(AsyncMongo\Driver\Monitoring\CommandSucceededEvent $e): void {}
    public function commandFailed(AsyncMongo\Driver\Monitoring\CommandFailedEvent $e): void {}
}
$fds = fn () => count(scandir(is_dir('/proc/self/fd') ? '/proc/self/fd' : '/dev/fd'));
gc_collect_cycles();
$before = $fds();
for ($i = 0; $i < 20; $i++) {
    $m = new AsyncMongo\Driver\Manager(getenv('SWM_RS_URI') ?: 'mongodb://127.0.0.1:27119/?replicaSet=rs0', [], ['disableClientPersistence' => true]);
    $sub = new LeakSelfSubscriber();
    $sub->manager = $m;
    $m->addSubscriber($sub);
    $m->executeCommand('admin', new AsyncMongo\Driver\Command(['ping' => 1]));
    unset($m, $sub);
}
gc_collect_cycles();
$after = $fds();
echo "open descriptors after 20 clients in a cycle with their subscriber: before=$before after=$after\n";
if ($after > $before + 2) $failed = true;
exit($failed ? 1 : 0);
