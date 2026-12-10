<?php
/**
 * mongodb+srv: the Initial DNS Seedlist Discovery and the SRV Polling for mongos Discovery specifications.
 * https://github.com/mongodb/specifications/tree/master/source/initial-dns-seedlist-discovery
 * https://github.com/mongodb/specifications/tree/master/source/polling-srv-records-for-mongos-discovery
 *
 * - the spec tests of testsuite/spec/initial-dns-seedlist-discovery: replica-set, sharded and load-balanced against
 *   the public records under test.build.10gen.cc (they point at 127.0.0.1), stub with stubbed DNS answers
 * - the SRV options tests of the URI options spec (testsuite/spec/uri-options/srv-options.json)
 * - the prose tests of both specifications, with stubbed DNS answers (Manager::__swmStubDns)
 *
 * Without SWM_SRV_LIVE only what needs no server runs: seeds, options and errors. SWM_SRV_LIVE=replica-set (a replica
 * set "repl0" on localhost:27017-27019), sharded (mongos on localhost:27017-27020) or load-balanced (a load balancer
 * on localhost:8000 in front of a mongos) also connects: the discovered hosts, a ping, and the polling tests against
 * real mongos. The servers use TLS with a certificate for localhost.test.build.10gen.cc signed by SWM_SRV_CA.
 *
 * Usage: php testsuite/srv.php [-v]
 */
declare(strict_types=1);

use AsyncMongo\Driver\Command;
use AsyncMongo\Driver\Exception\Exception as DriverException;
use AsyncMongo\Driver\Manager;
use AsyncMongo\Driver\Monitoring as M;

$verbose = in_array('-v', $argv, true);
$live = getenv('SWM_SRV_LIVE') ?: null;
$ca = getenv('SWM_SRV_CA') ?: null;
$dir = __DIR__ . '/spec/initial-dns-seedlist-discovery';
$pass = $fail = $skip = 0;
$failures = [];

function check(string $label, bool $ok, string $detail = ''): void
{
    global $pass, $fail, $failures, $verbose;
    if ($ok) { $pass++; if ($verbose) echo "  ok  $label\n"; return; }
    $fail++;
    $failures[] = $label . ($detail !== '' ? "\n      $detail" : '');
}

function skipped(string $label, string $why): void
{
    global $skip, $verbose;
    $skip++;
    if ($verbose) echo "  --  $label: $why\n";
}

/** URI option values are kept as given (strings from the URI and the TXT record) */
function same_value(mixed $want, mixed $got): bool
{
    if (is_bool($want)) return is_bool($got) ? $got === $want : in_array(strtolower((string) $got), $want ? ['true', '1'] : ['false', '0'], true);
    if (is_int($want)) return is_numeric($got) && (int) $got === $want;
    return (string) $want === (string) $got;
}

function seeds_of(array $info): array
{
    $s = array_map(fn ($h) => $h['host'] . ':' . $h['port'], $info['hosts']);
    sort($s);
    return $s;
}

/** SRV records for __swmStubDns */
function srv(array $targets, int $ttl = 86400): array
{
    return array_map(fn ($t) => ['host' => '', 'class' => 'IN', 'ttl' => $ttl, 'type' => 'SRV', 'pri' => 0, 'weight' => 0,
        'port' => $t[1], 'target' => $t[0]], $targets);
}

function parse(string $uri, array $uriOptions = [], array $driverOptions = []): array
{
    return Manager::__swmParseUri($uri, $uriOptions ?: null, $driverOptions ?: null);
}

/** "the URI could not be used": an exception, not a crash or a warning */
function fails(callable $f): ?Throwable
{
    try { $f(); } catch (DriverException $e) { return $e; }
    return null;
}

/** hosts of the latest topology description, kept up to date by SDAM events */
final class TopologyWatch implements M\SDAMSubscriber
{
    public array $hosts = [];
    public int $heartbeatsSucceeded = 0;
    public function topologyChanged(M\TopologyChangedEvent $e): void
    {
        $h = array_map(fn ($s) => $s->getHost() . ':' . $s->getPort(), $e->getNewDescription()->getServers());
        sort($h);
        $this->hosts = $h;
    }
    public function serverChanged(M\ServerChangedEvent $e): void {}
    public function serverClosed(M\ServerClosedEvent $e): void {}
    public function serverOpening(M\ServerOpeningEvent $e): void {}
    public function serverHeartbeatFailed(M\ServerHeartbeatFailedEvent $e): void {}
    public function serverHeartbeatStarted(M\ServerHeartbeatStartedEvent $e): void {}
    public function serverHeartbeatSucceeded(M\ServerHeartbeatSucceededEvent $e): void { $this->heartbeatsSucceeded++; }
    public function topologyClosed(M\TopologyClosedEvent $e): void {}
    public function topologyOpening(M\TopologyOpeningEvent $e): void {}
}

function tls_options(): array
{
    global $ca;
    return $ca ? ['tlsCAFile' => $ca] : [];
}

/* ---------------------------------------------------------------- spec tests */
foreach (['replica-set', 'sharded', 'load-balanced', 'stub'] as $topology) {
    foreach (glob("$dir/$topology/*.json") as $file) {
        $t = json_decode(file_get_contents($file), true, 512, JSON_THROW_ON_ERROR);
        $label = "$topology/" . basename($file, '.json');
        if (str_contains($label, 'srvAllowedHostsSuffix-psl-public-suffix')) { skipped($label, 'optional Public Suffix List check'); continue; }
        Manager::__swmStubDns(isset($t['srvRecords']) ? ['SRV _mongodb._tcp.' . parse_url($t['uri'], PHP_URL_HOST) => srv(array_map(fn ($r) => [$r['target'], $r['port']], $t['srvRecords']))] : null);
        try {
            $info = null;
            $e = fails(function () use ($t, &$info) { $info = parse($t['uri']); });
            if (!empty($t['error'])) {
                if ($e) { check($label, true); continue; }
                /* errors only a server can tell (the TXT record's replicaSet does not match): when connecting */
                if (!$live || $live !== $topology) { check($label, false, 'parsed without an error: ' . json_encode(seeds_of($info))); continue; }
                $e = fails(fn () => (new Manager($t['uri'], ['serverSelectionTimeoutMS' => 2000] + tls_options()))->executeCommand('admin', new Command(['ping' => 1])));
                check($label, $e !== null, 'connected without an error');
                continue;
            }
            if ($e) { check($label, false, get_class($e) . ': ' . $e->getMessage()); continue; }
            $seeds = seeds_of($info);
            if (isset($t['numSeeds'])) {
                check("$label: numSeeds", count($seeds) === $t['numSeeds'], json_encode($seeds));
                /* a random choice among the records */
                if (isset($t['seeds'])) check("$label: seeds from the records", !array_diff($seeds, $t['seeds']), json_encode($seeds));
            } else {
                $want = $t['seeds'];
                sort($want);
                check("$label: seeds", $seeds === $want, json_encode($seeds) . ' expected ' . json_encode($want));
            }
            foreach ($t['options'] ?? [] as $k => $v) {
                $key = strtolower($k === 'ssl' ? 'tls' : $k);
                $got = $info['options'][$key] ?? ($k === 'ssl' ? ($info['options']['ssl'] ?? null) : null);
                check("$label: option $k", $got !== null && same_value($v, $got), 'got ' . json_encode($got) . ' expected ' . json_encode($v));
            }
            foreach ($t['parsed_options'] ?? [] as $k => $v) {
                $got = match ($k) { 'user' => $info['username'], 'password' => $info['password'], 'db', 'defaultDatabase' => $info['db'],
                    'auth_database' => $info['options']['authsource'] ?? $info['db'], default => null };
                check("$label: $k", $got === $v, 'got ' . json_encode($got));
            }
            if ($live === $topology && empty($t['srvRecords']) && (!empty($t['ping']) || isset($t['hosts']) || isset($t['numHosts']))) {
                $w = new TopologyWatch();
                $m = new Manager($t['uri'], ['serverSelectionTimeoutMS' => 10000] + tls_options());
                $m->addSubscriber($w);
                $ok = true;
                if (!empty($t['ping'])) {
                    $pe = fails(fn () => $m->executeCommand('admin', new Command(['ping' => 1])));
                    check("$label: ping", $pe === null, $pe ? get_class($pe) . ': ' . $pe->getMessage() : '');
                    $ok = $pe === null;
                } else {
                    try { $m->selectServer(); } catch (DriverException) { $ok = false; }
                }
                if ($ok && (isset($t['hosts']) || isset($t['numHosts']))) {
                    /* the replica set members show up after the first scans */
                    $want = $t['hosts'] ?? [];
                    sort($want);
                    $deadline = microtime(true) + 10;
                    do {
                        $got = array_map(fn ($s) => $s->getHost() . ':' . $s->getPort(), $m->getServers());
                        sort($got);
                        $done = isset($t['numHosts']) ? count($got) === $t['numHosts'] : $got === $want;
                        if (!$done) { usleep(100000); try { $m->executeCommand('admin', new Command(['ping' => 1])); } catch (DriverException) {} }
                    } while (!$done && microtime(true) < $deadline);
                    check("$label: hosts", $done, json_encode($got) . ' expected ' . json_encode($t['numHosts'] ?? $want));
                }
                $m->close();
            }
        } finally {
            Manager::__swmStubDns(null);
        }
    }
}

/* ---------------------------------------------------------------- URI options: SRV options */
foreach (json_decode(file_get_contents(__DIR__ . '/spec/uri-options/srv-options.json'), true)['tests'] as $t) {
    $label = 'uri-options: ' . $t['description'];
    $warnings = [];
    set_error_handler(function (int $no, string $msg) use (&$warnings) { $warnings[] = $msg; return true; });
    try {
        $info = null;
        $e = fails(function () use ($t, &$info) { $info = parse($t['uri']); });
    } finally {
        restore_error_handler();
    }
    if (!$t['valid']) { check($label, $e !== null, 'accepted'); continue; }
    if ($e) { check($label, false, get_class($e) . ': ' . $e->getMessage()); continue; }
    foreach ($t['options'] ?? [] as $k => $v) {
        $got = $info['options'][strtolower($k)] ?? null;
        check("$label: $k", $got !== null && same_value($v, $got), 'got ' . json_encode($got));
    }
    if (!$t['warning']) check("$label: no warning", !$warnings, implode('; ', $warnings));
}

/* ---------------------------------------------------------------- seedlist discovery prose tests */
function stub_srv(string $srvHost, array $targets, string $service = 'mongodb', int $ttl = 86400): void
{
    Manager::__swmStubDns(["SRV _$service._tcp.$srvHost" => srv($targets, $ttl)], 1000);
}

function seeds(string $uri, array $driverOptions = [], array $uriOptions = []): array
{
    return seeds_of(parse($uri, $uriOptions, $driverOptions));
}

function prose(string $label, callable $f): void
{
    global $live;
    /* polling tests: an Unknown topology (no server) or mongos; a replica set or a load balancer stops polling */
    if (str_starts_with($label, 'polling: ') && $live !== null && $live !== 'sharded' && !str_contains($label, 'replica set')) {
        skipped($label, "polling needs mongos, not $live");
        return;
    }
    try {
        $f();
    } catch (Throwable $e) {
        check($label, false, get_class($e) . ': ' . $e->getMessage());
    } finally {
        Manager::__swmStubDns(null);
    }
}

prose('prose 1: SRV host names with fewer than three labels are accepted before the lookup', function () {
    foreach (['localhost', 'mongo.local'] as $h) {
        stub_srv($h, [["db.$h", 27017]]);
        check("prose 1: mongodb+srv://$h", seeds("mongodb+srv://$h") === ["db.$h:27017"]);
    }
});
prose('prose 2-4: returned addresses outside the SRV domain', function () {
    foreach ([['localhost', 'localhost.mongodb'], ['mongo.local', 'test_1.evil.local'], ['blogs.mongodb.com', 'blogs.evil.com'],
              ['localhost', 'localhost'], ['mongo.local', 'mongo.local'],
              ['localhost', 'test_1.cluster_1localhost'], ['mongo.local', 'test_1.my_hostmongo.local'], ['blogs.mongodb.com', 'cluster.testmongodb.com']] as [$h, $r]) {
        stub_srv($h, [[$r, 27017]]);
        check("prose 2-4: $h resolving to $r is rejected", fails(fn () => parse("mongodb+srv://$h")) !== null);
    }
});
prose('prose 5: srvHostValidator replaces the default verification', function () {
    $yes = ['srvHostValidator' => fn (string $h) => true];
    stub_srv('blogs.mongodb.com', [['blogs.evil.com', 27017]]);
    check('prose 5: another domain', seeds('mongodb+srv://blogs.mongodb.com', $yes) === ['blogs.evil.com:27017']);
    stub_srv('mongo.local', [['mongo.local', 27017]]);
    check('prose 5: no extra label', seeds('mongodb+srv://mongo.local', $yes) === ['mongo.local:27017']);
});
prose('prose 6: a validator rejecting every host', function () {
    stub_srv('blogs.mongodb.com', [['cluster.mongodb.com', 27017]]);
    check('prose 6', fails(fn () => parse('mongodb+srv://blogs.mongodb.com', [], ['srvHostValidator' => fn (string $h) => false])) !== null);
});
prose('prose 7: the validator gets the normalized host name', function () {
    $seen = [];
    stub_srv('blogs.mongodb.com', [['CLUSTER.MONGODB.COM.', 27017]]);
    parse('mongodb+srv://blogs.mongodb.com', [], ['srvHostValidator' => function (string $h) use (&$seen) { $seen[] = $h; return true; }]);
    check('prose 7', $seen === ['cluster.mongodb.com'], json_encode($seen));
});
prose('prose 8: an exception of the validator is wrapped', function () {
    stub_srv('blogs.mongodb.com', [['cluster.mongodb.com', 27017]]);
    $boom = new RuntimeException('validator says no');
    $e = fails(fn () => parse('mongodb+srv://blogs.mongodb.com', [], ['srvHostValidator' => function (string $h) use ($boom) { throw $boom; }]));
    check('prose 8: a driver exception', $e !== null);
    check('prose 8: previous is the validator\'s', $e?->getPrevious() === $boom);
});
prose('prose 9: srvAllowedHostsSuffix and srvHostValidator together', function () {
    stub_srv('blogs.mongodb.com', [['cluster.mongodb.com', 27017]]);
    check('prose 9', fails(fn () => parse('mongodb+srv://blogs.mongodb.com/?srvAllowedHostsSuffix=.mongodb.com', [], ['srvHostValidator' => fn ($h) => true])) !== null);
});
prose('prose 10: srvAllowedHostsSuffix and a mixed case address', function () {
    stub_srv('blogs.mongodb.com', [['CLUSTER.MONGODB.COM.', 27017]]);
    check('prose 10', seeds('mongodb+srv://blogs.mongodb.com/?srvAllowedHostsSuffix=.mongodb.com') === ['cluster.mongodb.com:27017']);
});
prose('prose 11: a validator that is not callable', function () {
    check('prose 11', fails(fn () => parse('mongodb+srv://blogs.mongodb.com', [], ['srvHostValidator' => 'notacallable'])) !== null);
});
prose('prose 12: a reserved single label as srvAllowedHostsSuffix', function () {
    stub_srv('cluster.localhost', [['db.cluster.localhost', 27017]]);
    check('prose 12', seeds('mongodb+srv://cluster.localhost/?srvAllowedHostsSuffix=localhost') === ['db.cluster.localhost:27017']);
});
prose('prose 13: srvHostValidator with a mongodb:// URI', function () {
    check('prose 13', fails(fn () => new Manager('mongodb://localhost:27017', [], ['srvHostValidator' => fn ($h) => true])) !== null);
});
prose('prose 14: a validator returning something else than a bool', function () {
    stub_srv('blogs.mongodb.com', [['cluster.mongodb.com', 27017]]);
    check('prose 14', fails(fn () => parse('mongodb+srv://blogs.mongodb.com', [], ['srvHostValidator' => fn ($h) => 'true'])) !== null);
});
prose('prose 15: an underscore in srvAllowedHostsSuffix', function () {
    stub_srv('blogs.my_domain.net', [['cluster.my_domain.net', 27017]]);
    check('prose 15', seeds('mongodb+srv://blogs.my_domain.net/?srvAllowedHostsSuffix=.my_domain.net') === ['cluster.my_domain.net:27017']);
});
prose('prose 16: no connection to a host outside the SRV domain through a crafted address', function () use ($live) {
    $o = ['serverSelectionTimeoutMS' => 2000, 'tlsInsecure' => true];
    if ($live) {
        stub_srv('test1.test.build.10gen.cc', [['localhost.test.build.10gen.cc', 27017]]);
        $e = fails(fn () => (new Manager('mongodb+srv://test1.test.build.10gen.cc', $o))->executeCommand('admin', new Command(['ping' => 1])));
        check('prose 16: control case', $e === null, $e ? $e->getMessage() : '');
    }
    $t = 'localhost.test.build.10gen.cc';
    foreach (["[$t].mongodb.com", "$t/mongodb.com", "$t/.mongodb.com", "$t#.mongodb.com", "$t?.mongodb.com", "$t\\.mongodb.com",
              "$t:27017.mongodb.com", "$t,x.mongodb.com", "$t\0.mongodb.com"] as $addr) {
        foreach (['', '/?srvAllowedHostsSuffix=.mongodb.com'] as $q) {
            stub_srv('blogs.mongodb.com', [[$addr, 27017]]);
            $w = new TopologyWatch();
            $e = fails(function () use ($q, $o, $w) {
                $m = new Manager("mongodb+srv://blogs.mongodb.com$q", $o);
                $m->addSubscriber($w);
                $m->executeCommand('admin', new Command(['ping' => 1]));
            });
            check('prose 16: ' . json_encode($addr) . ($q ? ' with srvAllowedHostsSuffix' : ''), $e !== null && $w->heartbeatsSucceeded === 0);
        }
    }
});
prose('TXT record: more than one record, an option it may not set, a bad loadBalanced', function () {
    foreach ([[['authSource=a'], ['replicaSet=b']], [['w=1']], [['ssl=false']], [['loadBalanced=maybe']], [['replicaSet']]] as $txts) {
        Manager::__swmStubDns([
            'SRV _mongodb._tcp.c.example.com' => srv([['db.example.com', 27017]]),
            'TXT c.example.com' => array_map(fn ($s) => ['host' => 'c.example.com', 'type' => 'TXT', 'txt' => $s[0], 'entries' => $s], $txts),
        ]);
        check('TXT ' . json_encode($txts) . ' is rejected', fails(fn () => parse('mongodb+srv://c.example.com')) !== null);
    }
    Manager::__swmStubDns([
        'SRV _mongodb._tcp.c.example.com' => srv([['db.example.com', 27017]]),
        'TXT c.example.com' => [['host' => 'c.example.com', 'type' => 'TXT', 'txt' => 'replicaSet=rs&authSource=adm', 'entries' => ['replicaSet=rs&', 'authSource=adm']]],
    ]);
    $o = parse('mongodb+srv://c.example.com/?authSource=mine')['options'];
    check('TXT strings are concatenated, the URI wins', ($o['replicaset'] ?? null) === 'rs' && ($o['authsource'] ?? null) === 'mine', json_encode($o));
});
prose('a failed DNS lookup and no records are errors', function () {
    Manager::__swmStubDns(['SRV _mongodb._tcp.c.example.com' => false]);
    check('a failed lookup', fails(fn () => parse('mongodb+srv://c.example.com')) !== null);
    Manager::__swmStubDns(['SRV _mongodb._tcp.c.example.com' => []]);
    check('no records', fails(fn () => parse('mongodb+srv://c.example.com')) !== null);
});

/* ---------------------------------------------------------------- SRV polling prose tests */
const T1 = 'test1.test.build.10gen.cc';
const LH = 'localhost.test.build.10gen.cc';

/** a client on mongodb+srv://$host whose DNS answers change; rescans every second */
function polling(string $host, array $records, string $query = '', array $driverOptions = [], string $service = 'mongodb'): array
{
    global $live;
    stub_srv($host, array_map(fn ($p) => [LH, $p], $records), $service, 1);
    $w = new TopologyWatch();
    $m = new Manager("mongodb+srv://$host/$query", ['heartbeatFrequencyMS' => 500, 'serverSelectionTimeoutMS' => 300, 'connectTimeoutMS' => 300]
        + ($live === 'sharded' ? tls_options() : ['tls' => false]), $driverOptions);
    $m->addSubscriber($w);
    scan($m);
    return [$m, $w];
}

/** a few scans: each one that starts after rescanSRVIntervalMS rescans first */
function scan(Manager $m, float $seconds = 0.0): void
{
    $end = microtime(true) + $seconds;
    do {
        try { $m->selectServer(); } catch (DriverException) {}
        if ($seconds > 0) usleep(100000);
    } while (microtime(true) < $end);
}

function hosts_are(TopologyWatch $w, array $ports): bool
{
    $want = array_map(fn ($p) => LH . ":$p", $ports);
    sort($want);
    return $w->hosts === $want;
}

function poll_case(string $label, array $from, array $to, array|Closure $expect, string $query = '', string $host = T1, string $service = 'mongodb'): void
{
    prose("polling: $label", function () use ($label, $from, $to, $expect, $query, $host, $service) {
        [$m, $w] = polling($host, $from, $query, [], $service);
        check("polling: $label: initial hosts", hosts_are($w, $from) || $query !== '', json_encode($w->hosts));
        stub_srv($host, array_map(fn ($p) => [LH, $p], $to), $service, 1);
        scan($m, 2.5);
        check("polling: $label", is_callable($expect) ? $expect($w) : hosts_are($w, $expect), json_encode($w->hosts));
        $m->close();
    });
}

poll_case('1. a new record', [27017, 27018], [27017, 27018, 27019], [27017, 27018, 27019]);
poll_case('2. a record removed', [27017, 27018], [27017], [27017]);
poll_case('3. a record replaced', [27017, 27018], [27017, 27019], [27017, 27019]);
poll_case('4. both replaced by one', [27017, 27018], [27019], [27019]);
poll_case('5. both replaced by two', [27017, 27018], [27019, 27020], [27019, 27020]);
foreach (['6. a lookup timeout' => false, '7. a lookup failure' => false, '8. no records' => []] as $label => $answer) {
    prose("polling: $label", function () use ($label, $answer) {
        [$m, $w] = polling(T1, [27017, 27018]);
        Manager::__swmStubDns(['SRV _mongodb._tcp.' . T1 => $answer], 1000);
        scan($m, 2.5);
        check("polling: $label: the hosts do not change", hosts_are($w, [27017, 27018]), json_encode($w->hosts));
        $m->close();
    });
}
prose('polling: 9. not for a load balanced cluster', function () {
    [$m, $w] = polling('test3.test.build.10gen.cc', [27017], '?loadBalanced=true');
    stub_srv('test3.test.build.10gen.cc', [[LH, 27017], [LH, 27018]], 'mongodb', 1);
    scan($m, 2.5);
    check('polling: 9. load balanced: one host', hosts_are($w, [27017]), json_encode($w->hosts));
    $m->close();
});
poll_case('10. srvMaxHosts=0', [27017, 27018], [27017, 27019, 27020], [27017, 27019, 27020], '?srvMaxHosts=0');
poll_case('11. srvMaxHosts=2, records replaced', [27017, 27018], [27019, 27020], [27019, 27020], '?srvMaxHosts=2');
poll_case('12. srvMaxHosts=2, new ones picked at random', [27017, 27018], [27017, 27019, 27020],
    fn (TopologyWatch $w) => count($w->hosts) === 2 && in_array(LH . ':27017', $w->hosts, true), '?srvMaxHosts=2');
poll_case('13. srvServiceName', [27017, 27018], [27019, 27020], [27019, 27020], '?srvServiceName=customname', 'test22.test.build.10gen.cc', 'customname');
prose('polling: 14. the validator is consulted on rescans', function () {
    $seen = [];
    [$m, $w] = polling(T1, [27017, 27018], '', ['srvHostValidator' => function (string $h) use (&$seen) { $seen[] = $h; return true; }]);
    $seen = [];
    stub_srv(T1, [[LH, 27017], [LH, 27018], [LH, 27019]], 'mongodb', 1);
    scan($m, 2.5);
    check('polling: 14: the validator saw the host', in_array(LH, $seen, true), json_encode($seen));
    check('polling: 14: hosts', hosts_are($w, [27017, 27018, 27019]), json_encode($w->hosts));
    $m->close();
});
foreach (['false' => fn () => false, 'throws' => fn () => throw new RuntimeException('no')] as $kind => $reject) {
    prose("polling: 15. a validator that $kind", function () use ($kind, $reject) {
        $accept = true;
        $v = function (string $h) use (&$accept, $reject) { return $accept ? true : $reject(); };
        [$m, $w] = polling(T1, [27017, 27018], '', ['srvHostValidator' => $v]);
        $accept = false;
        stub_srv(T1, [[LH, 27017], [LH, 27018], [LH, 27019]], 'mongodb', 1);
        scan($m, 2.5);
        check("polling: 15 ($kind): the hosts do not change", hosts_are($w, [27017, 27018]), json_encode($w->hosts));
        $accept = true;
        scan($m, 1.5); /* rescanSRVIntervalMS is heartbeatFrequencyMS now */
        check("polling: 15 ($kind): rescanning goes on", hosts_are($w, [27017, 27018, 27019]), json_encode($w->hosts));
        $m->close();
    });
}
prose('polling: not for a replica set', function () use ($live) {
    if ($live !== 'replica-set') { skipped('polling: not for a replica set', 'needs SWM_SRV_LIVE=replica-set'); return; }
    stub_srv(T1, [[LH, 27017], [LH, 27018]], 'mongodb', 1);
    $m = new Manager('mongodb+srv://' . T1 . '/?replicaSet=repl0', ['heartbeatFrequencyMS' => 500] + tls_options());
    $m->executeCommand('admin', new Command(['ping' => 1]));
    stub_srv(T1, [[LH, 27017], [LH, 27018], [LH, 27020]], 'mongodb', 1);
    $end = microtime(true) + 2.5;
    while (microtime(true) < $end) { $m->executeCommand('admin', new Command(['ping' => 1])); usleep(100000); }
    $got = array_map(fn ($s) => $s->getPort(), $m->getServers());
    check('polling: not for a replica set', !in_array(27020, $got, true), json_encode($got));
    $m->close();
});

echo "srv: $pass passed, $fail failed, $skip skipped\n";
foreach ($failures as $f) echo "  FAIL $f\n";
exit($fail ? 1 : 0);
