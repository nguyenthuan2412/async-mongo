<?php
/**
 * TLS tests against a mongod running with --tlsMode requireTLS (docker compose: mongo-tls, certificates in /certs).
 *   SWM_TLS_HOST  host name in the server certificate (mongo-tls); the server is also reachable as "<host>-alias",
 *                 a name the certificate does not cover
 *   SWM_TLS_CERTS directory with ca.pem, other-ca.pem and client.pem (default /certs)
 */
declare(strict_types=1);

use SwooleMongo\Client;
use SwooleMongo\Driver\Exception\ConnectionTimeoutException;

Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL);
$pass = $fail = $skip = 0;
function t(string $name, callable $fn): void
{
    global $pass, $fail;
    try { $fn(); $pass++; echo "  \033[32m✓\033[0m $name\n"; }
    catch (Throwable $e) { $fail++; echo "  \033[31m✗ $name\033[0m: ", get_class($e), ': ', $e->getMessage(), ' @', $e->getLine(), "\n"; }
}
function ok(bool $c, string $m = 'assertion failed'): void { if (!$c) throw new RuntimeException($m); }
function refused(string $uri): void
{
    try {
        (new Client($uri . '&serverSelectionTimeoutMS=1500'))->selectDatabase('admin')->command(['ping' => 1]);
    } catch (ConnectionTimeoutException $e) {
        return;
    }
    throw new RuntimeException('connection was accepted');
}

$host = getenv('SWM_TLS_HOST');
if (!$host) { echo "TLS tests skipped (set SWM_TLS_HOST)\n"; exit(0); }
$certs = getenv('SWM_TLS_CERTS') ?: '/certs';
$base = "mongodb://$host:27017/?tls=true&tlsCAFile=$certs/ca.pem";

Swoole\Coroutine\run(function () use ($host, $certs, $base) {
    t('CRUD over TLS with a trusted CA', function () use ($base) {
        $c = (new Client($base))->selectCollection('swm_tls', 'c');
        $c->drop();
        $c->insertOne(['_id' => 1, 's' => 'tls']);
        ok($c->findOne(['_id' => 1])['s'] === 'tls');
    });
    t('large documents over TLS (16 MB batch, partial TLS reads and writes)', function () use ($base) {
        $c = (new Client($base))->selectCollection('swm_tls', 'big');
        $c->drop();
        $blob = str_repeat('x', 4 * 1024 * 1024);
        $c->insertMany([['b' => $blob], ['b' => $blob], ['b' => $blob]]);
        $n = 0;
        foreach ($c->find([], ['batchSize' => 3]) as $d) { ok(strlen($d['b']) === strlen($blob)); $n++; }
        ok($n === 3);
    });
    t('100 concurrent coroutines share a TLS pool', function () use ($base) {
        $c = (new Client($base . '&maxPoolSize=20'))->selectCollection('swm_tls', 'conc');
        $c->drop();
        $wg = new Swoole\Coroutine\WaitGroup();
        $errors = [];
        for ($i = 0; $i < 100; $i++) {
            $wg->add();
            go(function () use ($c, $i, $wg, &$errors) {
                try {
                    for ($j = 0; $j < 20; $j++) { $c->insertOne(['i' => $i, 'j' => $j]); $c->findOne(['i' => $i]); }
                } catch (Throwable $e) { $errors[] = $e->getMessage(); }
                $wg->done();
            });
        }
        $wg->wait();
        ok(!$errors, implode('; ', array_unique($errors)));
        ok($c->countDocuments() === 2000);
    });
    t('server certificate from an untrusted CA is rejected', fn () => refused("mongodb://$host:27017/?tls=true&tlsCAFile=$certs/other-ca.pem"));
    t('plain TCP to a requireTLS server fails', fn () => refused("mongodb://$host:27017/?tls=false"));
    t('host name not in the certificate is rejected', fn () => refused("mongodb://$host-alias:27017/?tls=true&tlsCAFile=$certs/ca.pem"));
    t('tlsAllowInvalidHostnames accepts a host name not in the certificate', function () use ($host, $certs) {
        $r = (new Client("mongodb://$host-alias:27017/?tls=true&tlsCAFile=$certs/ca.pem&tlsAllowInvalidHostnames=true"))
            ->selectDatabase('admin')->command(['ping' => 1])->toArray()[0];
        ok($r['ok'] == 1);
    });
    t('tlsAllowInvalidCertificates accepts an untrusted certificate', function () use ($host) {
        $r = (new Client("mongodb://$host:27017/?tls=true&tlsAllowInvalidCertificates=true"))->selectDatabase('admin')->command(['ping' => 1])->toArray()[0];
        ok($r['ok'] == 1);
    });
    t('MONGODB-X509 authentication with a client certificate', function () use ($base, $certs) {
        $c = new Client($base . "&tlsCertificateKeyFile=$certs/client.pem&authMechanism=MONGODB-X509");
        $st = $c->selectDatabase('admin')->command(['connectionStatus' => 1])->toArray()[0];
        $users = $st['authInfo']['authenticatedUsers'];
        ok(count($users) === 1 && $users[0]['user'] === 'CN=swmclient,OU=clients,O=swm', json_encode($users));
        $c->selectCollection('swm_tls', 'x509')->insertOne(['ok' => 1]);
    });
});

echo "\nTLS: $pass passed, $fail failed\n";
exit($fail ? 1 : 0);
