<?php
/**
 * Connection Monitoring and Pooling (CMAP) spec tests: every cmap-format test (unit and integration) of the
 * specifications repository, run against a real server through Manager::__swmPool(), with Swoole coroutines as the
 * tests' "threads".
 *   php -d extension=modules/async_mongo.so testsuite/cmap.php [filter]
 * Env: SWM_CMAP_URI   (default mongodb://127.0.0.1:27400/?directConnection=true; the server needs enableTestCommands
 *                      for the failPoint tests)
 * The tests are testsuite/spec/cmap-format, copied from mongodb/specifications
 * (source/connection-monitoring-and-pooling/tests/cmap-format).
 */
declare(strict_types=1);

use AsyncMongo\Driver\{Command, Manager};
use AsyncMongo\Driver\Monitoring\ConnectionPoolSubscriber;
use Swoole\Coroutine;
use Swoole\Coroutine\Channel;

$URI = getenv('SWM_CMAP_URI') ?: 'mongodb://127.0.0.1:27400/?directConnection=true';
$DIR = __DIR__ . '/spec/cmap-format';
$filter = $argv[1] ?? '';

final class Recorder implements ConnectionPoolSubscriber
{
    /** @var list<array> */
    public array $events = [];

    private function add(object $e): void
    {
        $r = ['type' => substr((new ReflectionClass($e))->getShortName(), 0, -5), 'address' => $e->getHost() . ':' . $e->getPort()];
        if (method_exists($e, 'getConnectionId')) $r['connectionId'] = $e->getConnectionId();
        if (method_exists($e, 'getDurationMicros')) $r['duration'] = $e->getDurationMicros() / 1000;
        if (method_exists($e, 'getReason')) $r['reason'] = $e->getReason();
        if (method_exists($e, 'getOptions')) $r['options'] = $e->getOptions();
        if (method_exists($e, 'getInterruptInUseConnections')) $r['interruptInUseConnections'] = $e->getInterruptInUseConnections();
        $this->events[] = $r;
    }

    public function connectionPoolCreated($e): void { $this->add($e); }
    public function connectionPoolReady($e): void { $this->add($e); }
    public function connectionPoolCleared($e): void { $this->add($e); }
    public function connectionPoolClosed($e): void { $this->add($e); }
    public function connectionCreated($e): void { $this->add($e); }
    public function connectionReady($e): void { $this->add($e); }
    public function connectionClosed($e): void { $this->add($e); }
    public function connectionCheckOutStarted($e): void { $this->add($e); }
    public function connectionCheckOutFailed($e): void { $this->add($e); }
    public function connectionCheckedOut($e): void { $this->add($e); }
    public function connectionCheckedIn($e): void { $this->add($e); }

    public function count(string $type): int
    {
        return count(array_filter($this->events, fn ($e) => $e['type'] === $type));
    }
}

final class PoolError extends Exception
{
    public function __construct(public string $type, string $message) { parent::__construct($message); }
}

/** spec MATCH: expected is a subset of actual, 42 / "42" match any value */
function matches(mixed $expected, mixed $actual, string $path, array &$why): bool
{
    if ($expected === 42 || $expected === '42') {
        if ($actual === null) { $why[] = "$path: missing"; return false; }
        return true;
    }
    if (is_array($expected)) {
        if (!is_array($actual)) { $why[] = "$path: expected a document / array"; return false; }
        foreach ($expected as $k => $v) {
            if (!matches($v, $actual[$k] ?? null, "$path.$k", $why)) return false;
        }
        return true;
    }
    if (is_int($expected) && (is_int($actual) || is_float($actual)) ? $expected == $actual : $expected === $actual) return true;
    $why[] = "$path: expected " . json_encode($expected) . ', got ' . json_encode($actual);
    return false;
}

function run_test(string $file, string $uri, array $info): array
{
    $t = json_decode(file_get_contents($file), true, 512, JSON_THROW_ON_ERROR);
    foreach ($t['runOn'] ?? [] as $req) {
        if (isset($req['minServerVersion']) && version_compare($info['version'], $req['minServerVersion'], '<')) return ['skip', 'server < ' . $req['minServerVersion']];
        if (isset($req['maxServerVersion']) && version_compare($info['version'], $req['maxServerVersion'], '>')) return ['skip', 'server > ' . $req['maxServerVersion']];
    }
    $opts = $t['poolOptions'] ?? [];
    $bg = $opts['backgroundThreadIntervalMS'] ?? 0;
    unset($opts['backgroundThreadIntervalMS']);
    $admin = new Manager($uri);
    if (isset($t['failPoint'])) $admin->executeCommand('admin', new Command($t['failPoint']));
    $m = new Manager($uri, $opts);
    $rec = new Recorder();
    $m->addSubscriber($rec);
    $m->__swmPool('init', ['address' => $info['address'], 'backgroundThreadIntervalMS' => $bg]);

    $labels = [];
    $threads = [];   // name => ['ch' => Channel, 'done' => Channel, 'error' => ?Throwable]
    $mainError = null;
    $exec = function (array $op) use ($m, $rec, &$labels, &$threads, &$exec): void {
        switch ($op['name']) {
            case 'start':
                $th = ['ch' => new Channel(64), 'done' => new Channel(1), 'error' => null];
                $threads[$op['target']] = &$th;
                go(function () use (&$th, $exec) {
                    while (($next = $th['ch']->pop()) !== false && $next !== null) {
                        if ($th['error']) continue;
                        try { $exec($next); } catch (Throwable $e) { $th['error'] = $e; }
                    }
                    $th['done']->push(true);
                });
                unset($th);
                return;
            case 'wait':
                Coroutine::sleep($op['ms'] / 1000);
                return;
            case 'waitForThread':
                $th = &$threads[$op['target']];
                $th['ch']->push(null);
                $th['done']->pop(30);
                if ($th['error']) throw $th['error'];
                return;
            case 'waitForEvent':
                $deadline = microtime(true) + ($op['timeout'] ?? 10000) / 1000;
                while ($rec->count($op['event']) < $op['count']) {
                    if (microtime(true) > $deadline) throw new RuntimeException("timed out waiting for {$op['count']} {$op['event']}");
                    Coroutine::sleep(0.001);
                }
                return;
            case 'checkOut':
                $r = $m->__swmPool('checkOut');
                if (is_array($r)) throw new PoolError($r['type'], $r['message']);
                if (isset($op['label'])) $labels[$op['label']] = $r;
                return;
            case 'checkIn':
                $m->__swmPool('checkIn', $labels[$op['connection']]);
                return;
            case 'clear':
                $m->__swmPool('clear', (bool) ($op['interruptInUseConnections'] ?? false));
                return;
            case 'close':
                $m->__swmPool('close');
                return;
            case 'ready':
                $m->__swmPool('ready');
                return;
        }
        throw new LogicException("unknown operation {$op['name']}");
    };
    try {
        foreach ($t['operations'] as $op) {
            if (isset($op['thread'])) $threads[$op['thread']]['ch']->push($op);
            else $exec($op);
        }
    } catch (Throwable $e) {
        $mainError = $e;
    }
    // stop the threads that were not waited for; give whatever they are doing a moment
    foreach ($threads as &$th) $th['ch']->push(null);
    unset($th);
    $events = array_values(array_filter($rec->events, fn ($e) => !in_array($e['type'], $t['ignore'] ?? [], true)));

    $why = [];
    if (isset($t['error'])) {
        if (!$mainError instanceof PoolError) {
            $why[] = 'expected ' . $t['error']['type'] . ', got ' . ($mainError ? get_class($mainError) . ': ' . $mainError->getMessage() : 'no error');
        } else {
            matches($t['error'], ['type' => $mainError->type, 'message' => $mainError->getMessage(), 'address' => $info['address']], 'error', $why);
        }
    } elseif ($mainError) {
        $why[] = 'unexpected ' . get_class($mainError) . ': ' . $mainError->getMessage();
    }
    if (!$why) {
        foreach ($t['events'] as $i => $exp) {
            if (!isset($events[$i])) { $why[] = "event $i ({$exp['type']}) missing"; break; }
            if (!matches($exp, $events[$i], "events[$i]", $why)) break;
        }
    }
    if ($why) {
        $why[] = 'actual: ' . implode(', ', array_map(fn ($e) => $e['type'] . (isset($e['connectionId']) ? "#{$e['connectionId']}" : '') . (isset($e['reason']) ? "({$e['reason']})" : ''), $events));
    }
    foreach ($threads as $th) $th['done']->pop(5);
    $m->close();
    if (isset($t['failPoint'])) $admin->executeCommand('admin', new Command(['configureFailPoint' => $t['failPoint']['configureFailPoint'], 'mode' => 'off']));
    $admin->close();
    return $why ? ['fail', implode("\n      ", $why)] : ['pass', ''];
}

$status = 0;
Coroutine\run(function () use ($URI, $DIR, $filter, &$status) {
    $probe = new Manager($URI);
    $hello = $probe->executeCommand('admin', new Command(['hello' => 1]))->toArray()[0];
    $build = $probe->executeCommand('admin', new Command(['buildInfo' => 1]))->toArray()[0];
    $info = ['version' => $build->version, 'address' => $hello->me ?? $probe->getServers()[0]->getHost() . ':' . $probe->getServers()[0]->getPort()];
    $info['address'] = $probe->getServers()[0]->getHost() . ':' . $probe->getServers()[0]->getPort();
    $probe->close();
    $counts = ['pass' => 0, 'fail' => 0, 'skip' => 0];
    $files = glob("$DIR/*.json");
    sort($files);
    foreach ($files as $f) {
        $name = basename($f, '.json');
        if ($filter !== '' && !str_contains($name, $filter)) continue;
        [$res, $msg] = run_test($f, $URI, $info);
        $counts[$res]++;
        printf("%-4s %s%s\n", strtoupper($res), $name, $msg !== '' ? "\n      $msg" : '');
    }
    printf("\nCMAP spec tests: %d passed, %d failed, %d skipped\n", $counts['pass'], $counts['fail'], $counts['skip']);
    $status = $counts['fail'] ? 1 : 0;
});
exit($status);
