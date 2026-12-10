<?php
/**
 * Server Discovery and Monitoring spec tests: every single-threaded test of the rs, single, sharded, errors,
 * load-balanced and monitoring directories. Each phase feeds hello replies and application errors to a Manager's
 * topology through Manager::__swmSdam() (no network) and compares the topology, or the SDAM events published, with
 * the expected outcome.
 *   php -d extension=modules/async_mongo.so testsuite/sdam.php [filter]
 * The tests are testsuite/spec/sdam, copied from mongodb/specifications
 * (source/server-discovery-and-monitoring/tests).
 */
declare(strict_types=1);

use AsyncMongo\BSON\Document;
use AsyncMongo\BSON\ObjectId;
use AsyncMongo\Driver\Manager;
use AsyncMongo\Driver\Monitoring\SDAMSubscriber;
use AsyncMongo\Driver\ServerDescription;
use AsyncMongo\Driver\TopologyDescription;

/** SDAM events as the tests write them */
final class Events implements SDAMSubscriber
{
    public array $events = [];

    public static function server(ServerDescription $d): array
    {
        $h = $d->getHelloResponse();
        $r = ['address' => $d->getHost() . ':' . $d->getPort(), 'type' => $d->getType()];
        foreach (['arbiters', 'hosts', 'passives'] as $k) $r[$k] = array_values((array) ($h[$k] ?? []));
        if (isset($h['setName'])) $r['setName'] = $h['setName'];
        if (isset($h['primary'])) $r['primary'] = $h['primary'];
        return $r;
    }

    public static function topology(TopologyDescription $d): array
    {
        return ['topologyType' => $d->getType(), 'servers' => array_map([self::class, 'server'], $d->getServers())];
    }

    public function topologyOpening($e): void { $this->events[] = ['topology_opening_event' => []]; }
    public function topologyClosed($e): void { $this->events[] = ['topology_closed_event' => []]; }
    public function topologyChanged($e): void
    {
        $this->events[] = ['topology_description_changed_event' => [
            'previousDescription' => self::topology($e->getPreviousDescription()),
            'newDescription' => self::topology($e->getNewDescription()),
        ]];
    }
    public function serverOpening($e): void { $this->events[] = ['server_opening_event' => ['address' => $e->getHost() . ':' . $e->getPort()]]; }
    public function serverClosed($e): void { $this->events[] = ['server_closed_event' => ['address' => $e->getHost() . ':' . $e->getPort()]]; }
    public function serverChanged($e): void
    {
        $this->events[] = ['server_description_changed_event' => [
            'address' => $e->getHost() . ':' . $e->getPort(),
            'previousDescription' => self::server($e->getPreviousDescription()),
            'newDescription' => self::server($e->getNewDescription()),
        ]];
    }
    public function serverHeartbeatStarted($e): void {}
    public function serverHeartbeatSucceeded($e): void {}
    public function serverHeartbeatFailed($e): void {}
}

/** expected (a subset of the keys, servers in any order) against actual */
function match_event(mixed $want, mixed $got, string $path, array &$errors): void
{
    if (is_array($want) && is_array($got)) {
        if (array_is_list($want)) {
            if (count($want) !== count($got)) { $errors[] = "$path: expected " . json_encode($want) . ', got ' . json_encode($got); return; }
            // servers and host lists in any order; events in order
            if ($want && is_array($want[0]) && isset($want[0]['address'])) {
                usort($want, fn ($a, $b) => strcmp($a['address'], $b['address']));
                usort($got, fn ($a, $b) => strcmp((string) ($a['address'] ?? ''), (string) ($b['address'] ?? '')));
            } elseif ($want && !is_array($want[0])) {
                sort($want);
                sort($got);
            }
        }
        foreach ($want as $k => $v) {
            // the TopologyDescription API (ext-mongodb's) has no setName
            if ($k === 'topologyId' || ($k === 'setName' && isset($want['topologyType']))) continue;
            // PossiblePrimary is not a server type of this driver: such a server is Unknown
            if ($k === 'type' && $v === 'PossiblePrimary') $v = 'Unknown';
            if (!array_key_exists($k, $got)) { $errors[] = "$path.$k: missing, expected " . json_encode($v); continue; }
            match_event($v, $got[$k], "$path.$k", $errors);
        }
        return;
    }
    if ($want !== $got) $errors[] = "$path: expected " . json_encode($want) . ', got ' . json_encode($got);
}

$DIR = __DIR__ . '/spec/sdam';
$filter = $argv[1] ?? '';
$verbose = (bool) getenv('SWM_VERBOSE');

/** ObjectIds and nested documents as plain comparable values */
function norm(mixed $v): mixed
{
    if ($v instanceof ObjectId) return 'oid:' . strtolower((string) $v);
    if (is_array($v)) return array_map('norm', $v);
    return $v;
}

function check(string $what, mixed $want, mixed $got, array &$errors): void
{
    if (norm($want) !== norm($got)) {
        $errors[] = sprintf('%s: expected %s, got %s', $what, json_encode(norm($want)), json_encode(norm($got)));
    }
}

/** @return list<string> */
function run_test(array $test): array
{
    $errors = [];
    $m = new Manager($test['uri'], [], ['disableClientPersistence' => true]);
    $events = new Events();
    $m->addSubscriber($events);
    $m->__swmSdam('open');
    foreach ($test['phases'] as $i => $phase) {
        foreach ($phase['responses'] ?? [] as [$address, $hello]) {
            $m->__swmSdam('response', [$address, $hello]);
        }
        foreach ($phase['applicationErrors'] ?? [] as $e) {
            $m->__swmSdam('appError', $e);
        }
        $out = $phase['outcome'] ?? null;
        if ($out === null) continue;
        $p = "phase $i";
        if (isset($out['events'])) {
            // the events of this phase, in order
            match_event($out['events'], $events->events, "$p events", $errors);
            $events->events = [];
            continue;
        }
        $st = $m->__swmSdam('state');
        check("$p topologyType", $out['topologyType'], $st['topologyType'], $errors);
        foreach (['setName', 'logicalSessionTimeoutMinutes', 'maxSetVersion', 'maxElectionId', 'compatible'] as $k) {
            if (array_key_exists($k, $out)) check("$p $k", $out[$k], $st[$k], $errors);
        }
        $want = array_keys($out['servers']);
        $got = array_keys($st['servers']);
        sort($want);
        sort($got);
        check("$p servers", $want, $got, $errors);
        foreach ($out['servers'] as $address => $sd) {
            $s = $st['servers'][$address] ?? null;
            if ($s === null) continue;
            // PossiblePrimary is not a server type of this driver: such a server is Unknown
            check("$p $address type", $sd['type'] === 'PossiblePrimary' ? 'Unknown' : $sd['type'], $s['type'], $errors);
            foreach (['setName', 'setVersion', 'electionId', 'topologyVersion', 'logicalSessionTimeoutMinutes'] as $k) {
                if (array_key_exists($k, $sd)) check("$p $address $k", $sd[$k], $s[$k] ?? null, $errors);
            }
            if (isset($sd['pool']['generation'])) {
                check("$p $address pool generation", $sd['pool']['generation'], $s['pool']['generation'], $errors);
            }
        }
    }
    return $errors;
}

$pass = $fail = 0;
foreach (['rs', 'single', 'sharded', 'errors', 'load-balanced', 'monitoring'] as $dir) {
    foreach (glob("$DIR/$dir/*.json") as $file) {
        $name = $dir . '/' . basename($file, '.json');
        if ($filter !== '' && !str_contains($name, $filter)) continue;
        $test = Document::fromJSON(file_get_contents($file))->toPHP(['root' => 'array', 'document' => 'array', 'array' => 'array']);
        try {
            $errors = run_test($test);
        } catch (Throwable $e) {
            $errors = [get_class($e) . ': ' . $e->getMessage() . ' @' . basename($e->getFile()) . ':' . $e->getLine()];
        }
        if ($errors) {
            $fail++;
            echo "  \033[31m✗ $name\033[0m: {$test['description']}\n";
            foreach (array_slice($errors, 0, $verbose ? 50 : 3) as $err) echo "      $err\n";
        } else {
            $pass++;
            if ($verbose) echo "  \033[32m✓\033[0m $name\n";
        }
    }
}
echo "SDAM spec tests: $pass passed, $fail failed\n";
exit($fail ? 1 : 0);
