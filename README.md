<div align="center">

# async-mongo

**A non-blocking MongoDB driver for PHP, written in C. Works with Swoole, OpenSwoole, Swow, AMPHP and ReactPHP.**

[![CI](https://github.com/nguyenthuan2412/async-mongo/actions/workflows/ci.yml/badge.svg)](https://github.com/nguyenthuan2412/async-mongo/actions/workflows/ci.yml)
![PHP](https://img.shields.io/badge/PHP-8.1%2B-777bb4)
![MongoDB](https://img.shields.io/badge/MongoDB-7.x%20%7C%208.x-47a248)
![License](https://img.shields.io/badge/license-MIT-blue)

**English** · [Tiếng Việt](README.vi.md) · [User guide](docs/guide.md)

</div>

---

async-mongo gives PHP applications the full MongoDB feature set without blocking the event loop. Every socket read
and write yields to the other coroutines or fibers of your runtime, so a single worker can run thousands of queries
at the same time. The runtime is detected automatically:

| Runtime | How waits are handled |
|---|---|
| **Swoole** 5.1 / 6.x, **OpenSwoole** 22+ | coroutine hooks (`Runtime::enableCoroutine`, `hook_flags`) |
| **Swow** 1.x / 2.x | Swow's stream hooks (always on) |
| **AMPHP v3** (Revolt event loop) | non-blocking sockets + `EventLoop::onReadable/onWritable`, fiber suspension |
| **ReactPHP** with `react/async` 4 | non-blocking sockets + `Loop::addReadStream/addWriteStream`, `React\Async\await()` |
| none (php-fpm, CLI) | plain blocking I/O, like ext-mongodb; under php-fpm connections are kept across requests |

The API mirrors the official PHP stack class for class. If you know `ext-mongodb` and `mongodb/mongodb`, you already know async-mongo.

| Official PHP stack | async-mongo |
|---|---|
| `MongoDB\Driver\*`, `MongoDB\BSON\*` (ext-mongodb) | `AsyncMongo\Driver\*`, `AsyncMongo\BSON\*` (C) |
| `MongoDB\Client`, `Database`, `Collection`, `GridFS\Bucket`, `Operation\*`, `Model\*` (mongodb/mongodb) | `AsyncMongo\Client`, … (PHP, **embedded in the extension**) |

One `async_mongo.so` is all you need. It needs no ext-mongodb, no libmongoc/libbson and no Composer packages.

## Contents

- [Why async-mongo](#why-async-mongo)
- [Requirements](#requirements)
- [Installation](#installation) — [PIE](#with-pie-recommended) · [PECL](#with-pecl) · [from source](#from-source) · [Docker](#docker)
- [Quick start](#quick-start)
- [Async runtimes](#async-runtimes) — [Swoole / OpenSwoole](#swoole-and-openswoole) · [Swow](#swow) · [AMPHP](#amphp-v3-revolt) · [ReactPHP](#reactphp)
- [Features](#features)
- [Connection pool](#connection-pool) — [setup](#setting-it-up) · [options](#options) · [pool size](#choosing-the-pool-size) · [failures](#when-the-pool-is-full-or-a-server-fails) · [monitoring](#monitoring-the-pool)
- [PHP-FPM and other web servers](#php-fpm-and-other-web-servers)
- [Authentication](#authentication)
- [Client-side field level encryption](#client-side-field-level-encryption)
- [Configuration](#configuration)
- [Performance](#performance)
- [Testing](#testing)
- [Limitations](#limitations)
- [User guide](docs/guide.md)
- [License](#license)

## Why async-mongo

The official driver is built on libmongoc. libmongoc waits on raw file descriptors with `poll()`, so inside a coroutine or
fiber it blocks the whole worker, and it cannot survive a context switch in the middle of an operation.

async-mongo implements the whole driver itself in C: BSON, the OP_MSG wire protocol, authentication, server discovery and monitoring,
connection handling and cursors. Sockets are PHP streams: coroutine runtimes hook them, and under the fiber event loops
(AMPHP, ReactPHP) the driver switches them to non-blocking mode and waits through the loop.

- **Inside a coroutine or fiber**, I/O is non-blocking and background work (server monitoring) runs as separate tasks.
- **Without a runtime** (php-fpm, CLI scripts), it behaves like a normal synchronous driver, and under php-fpm it keeps
  its connections from one request to the next.

## Requirements

| | |
|---|---|
| PHP | 8.1 or newer, NTS (ZTS is not supported). CI runs PHP 8.1 to 8.6. On PHP 8.6 Swoole, OpenSwoole and Swow have no release yet, so blocking mode, AMPHP and ReactPHP are what is tested there. The official `php:8.6` Docker images are ZTS only: build PHP NTS, or use a distribution package |
| OS | Linux, macOS (x86_64 and arm64) |
| MongoDB | 4.4 or newer: replica sets, sharded clusters, standalone servers, load balancers (5.0+). CI runs the unified spec tests against MongoDB 4.4, 5.0, 6.0, 7.0, 8.0 and 9.0 |
| Async runtime (optional) | Swoole 5.1 / 6.x, OpenSwoole 22+, Swow 1.x / 2.x, AMPHP v3 (`amphp/amp`) or ReactPHP (`react/async` 4). For TLS under Swoole / OpenSwoole the extension must be built with OpenSSL: `pecl install -D 'enable-openssl="yes"' swoole` |
| zlib | required |
| Optional | `ext-intl` (SASLprep for non-ASCII passwords), `ext-zstd` (zstd compression), MIT Kerberos (GSSAPI), libmongocrypt ≥ 1.8 (CSFLE / Queryable Encryption; 1.13+ for KMS retries, `keyExpirationMS`, `$lookup` and encrypted client `bulkWrite`) |

## Installation

### With PIE (recommended)

[PIE](https://github.com/php/pie) is the official PHP extension installer. It builds the extension and enables it in `php.ini` for you.

```sh
pie install nguyenthuan2412/async-mongo
```

To enable the optional features, pass the matching flags. They need the libraries listed in [Requirements](#requirements).

```sh
pie install nguyenthuan2412/async-mongo --with-async-mongo-gssapi --with-async-mongo-mongocrypt
```

<details>
<summary>Installing straight from GitHub (before the package is on Packagist, or for a development version)</summary>

```sh
pie repository:add vcs https://github.com/nguyenthuan2412/async-mongo
pie install nguyenthuan2412/async-mongo:dev-main
```
</details>

### With PECL

```sh
# from a release archive
pecl install https://github.com/nguyenthuan2412/async-mongo/releases/download/v1.0.0/async_mongo-1.0.0.tgz

# from a downloaded archive
pecl install async_mongo-1.0.0.tgz
```

PECL asks whether to enable Kerberos and libmongocrypt. Press Enter to keep `auto`, which enables each one if it is installed.
Then add the extension to `php.ini`:

```ini
extension=async_mongo
```

### From source

```sh
git clone https://github.com/nguyenthuan2412/async-mongo.git && cd async-mongo
./build.sh                                   # phpize + configure + make
sudo make install
echo "extension=async_mongo" | sudo tee "$(php -r 'echo PHP_CONFIG_FILE_SCAN_DIR;')/50-async_mongo.ini"
```

Build options (all optional; `auto` enables a feature when its library is found):

| Option | Needs | Enables |
|---|---|---|
| `--with-async-mongo-gssapi[=DIR]` | MIT Kerberos (`libkrb5-dev`, `brew install krb5`) | `authMechanism=GSSAPI` |
| `--with-async-mongo-mongocrypt[=DIR]` | libmongocrypt ≥ 1.8, 1.13+ recommended (pkg-config or prefix) | `ClientEncryption`, `autoEncryption` |

```sh
./build.sh --with-async-mongo-gssapi --with-async-mongo-mongocrypt=/opt/libmongocrypt
```

Check the installation:

```sh
php --ri async_mongo
```

### Docker

The bundled `Dockerfile` builds PHP 8.3 with Swoole, async-mongo, zstd, intl, Kerberos, libmongocrypt and crypt_shared:

```sh
docker build -t async-mongo .
```

## Quick start

The example uses Swoole; the [Async runtimes](#async-runtimes) section shows the same with OpenSwoole, Swow, AMPHP and ReactPHP.
Without a runtime the code inside `Co\run()` works as plain synchronous PHP.

```php
<?php
use AsyncMongo\Client;
use AsyncMongo\Operation\FindOneAndUpdate;

Co\run(function () {
    $client = new Client('mongodb://localhost:27017/?replicaSet=rs0');
    $users  = $client->selectCollection('app', 'users');

    // Create
    $id = $users->insertOne(['name' => 'Ann', 'age' => 30])->getInsertedId();

    // Read
    $ann = $users->findOne(['_id' => $id]);          // BSONDocument: $ann->name or $ann['name']
    foreach ($users->find(['age' => ['$gte' => 18]], ['sort' => ['age' => -1], 'limit' => 10]) as $user) {
        echo $user->name, PHP_EOL;
    }

    // Update
    $users->updateOne(['_id' => $id], ['$inc' => ['age' => 1]]);
    $after = $users->findOneAndUpdate(
        ['_id' => $id],
        ['$set' => ['vip' => true]],
        ['returnDocument' => FindOneAndUpdate::RETURN_DOCUMENT_AFTER],
    );

    // Transactions
    $session = $client->startSession();
    $session->withTransaction(function ($session) use ($users) {
        $users->updateOne(['name' => 'Ann'], ['$set' => ['level' => 2]], ['session' => $session]);
    });

    // Queries run concurrently: the 10 coroutines below share one worker
    for ($i = 0; $i < 10; $i++) {
        go(fn () => $users->countDocuments(['age' => ['$gt' => $i]]));
    }
});
```

Code written for `mongodb/mongodb` usually only needs its namespace changed from `MongoDB\` to `AsyncMongo\`.

📖 **The [user guide](docs/guide.md) covers every topic in detail.** It goes from connecting and querying to transactions, change streams, GridFS, error handling, concurrency patterns and troubleshooting.

## Async runtimes

The same code runs everywhere; only the way you start concurrent work differs. A `Client` is safe to share between
coroutines and fibers. Concurrent operations use separate connections (up to `maxPoolSize`, default 100), so create
one `Client` per process or worker and reuse it. If you manage connections with an external pool library, give every
pooled `Client` `maxPoolSize=1`.

### Swoole and OpenSwoole

Enable the runtime hooks (`SWOOLE_HOOK_ALL`, or at least TCP / SSL / UNIX) and create the client in `workerStart`:

```php
$server = new Swoole\Http\Server('0.0.0.0', 9501);
$server->set(['worker_num' => 4, 'hook_flags' => SWOOLE_HOOK_ALL]);

$server->on('workerStart', function () use (&$client) {
    $client = new AsyncMongo\Client('mongodb://localhost:27017');
});

$server->on('request', function ($request, $response) use (&$client) {
    $doc = $client->selectCollection('app', 'users')->findOne(['_id' => (int) ($request->get['id'] ?? 0)]);
    $response->header('Content-Type', 'application/json');
    $response->end(json_encode($doc));
});

$server->start();
```

With OpenSwoole use `OpenSwoole\Runtime::enableCoroutine(OpenSwoole\Runtime::HOOK_ALL)` or the same `hook_flags`.
A warning is raised once if an operation runs in a coroutine while the hook for its transport is off
(`async_mongo.warn_blocking`). See [examples/http_server.php](examples/http_server.php).

### Swow

Swow hooks PHP streams as soon as it is loaded, and the main script is a coroutine too:

```php
$client = new AsyncMongo\Client('mongodb://localhost:27017');
$users = $client->selectCollection('app', 'users');
$wg = new Swow\Sync\WaitGroup();
foreach ([1, 2, 3] as $id) {
    $wg->add();
    Swow\Coroutine::run(function () use ($users, $id, $wg) {
        var_dump($users->findOne(['_id' => $id]));
        $wg->done();
    });
}
$wg->wait();
```

### AMPHP v3 (Revolt)

```php
use function Amp\async;
use function Amp\Future\await;

$client = new AsyncMongo\Client('mongodb://localhost:27017');
$users = $client->selectCollection('app', 'users');

[$ann, $bob, $count] = await([
    async(fn () => $users->findOne(['name' => 'Ann'])),
    async(fn () => $users->findOne(['name' => 'Bob'])),
    async(fn () => $users->countDocuments()),
]);
```

Works with `amphp/http-server` and every library on the Revolt event loop. Calls made from `{main}` run the loop
while they wait, so other fibers keep running.

### ReactPHP

Use [`react/async`](https://github.com/reactphp/async) 4 (fibers):

```php
use function React\Async\async;
use function React\Async\await;

$client = new AsyncMongo\Client('mongodb://localhost:27017');
$users = $client->selectCollection('app', 'users');

$http = new React\Http\HttpServer(async(function (Psr\Http\Message\ServerRequestInterface $request) use ($users) {
    $doc = $users->findOne(['_id' => (int) ($request->getQueryParams()['id'] ?? 0)]);
    return React\Http\Message\Response::json($doc);
}));
$http->listen(new React\Socket\SocketServer('0.0.0.0:8080'));
```

Driver calls must run inside `async()` (or from `{main}`, which runs the loop while waiting).

### Choosing the runtime explicitly

`async_mongo.runtime` (`auto` by default) can force `swoole`, `openswoole`, `swow`, `revolt`, `react` or `blocking`.
Auto detection runs on every call and picks, in order:
1. a Swoole / OpenSwoole coroutine;
2. Swow, unless the code runs inside a PHP Fiber with AMPHP / ReactPHP present (that code belongs to the event loop);
3. with both AMPHP and ReactPHP installed, the loop that started the current Fiber (`Amp\async()` or `React\Async\async()`);
4. an event loop already in use (Revolt, then React);
5. an installed one (`amphp/amp`, then `react/async`).

Set it when both AMPHP and ReactPHP are installed and you use ReactPHP: `ini_set('async_mongo.runtime', 'react')`.

## Features

**Driver layer (C)**
- `Manager` and `Server`: `executeCommand`, `executeRead/Write/ReadWriteCommand`, `executeQuery`, `executeBulkWrite`, `executeBulkWriteCommand` (MongoDB 8).
- `Cursor` with `setTypeMap`, and `Session` with transactions and `withTransaction`.
- `ReadPreference`, `ReadConcern`, `WriteConcern`, `ServerApi`, `ServerDescription`, `TopologyDescription`.
- Monitoring with `CommandSubscriber`, `SDAMSubscriber`, `ConnectionPoolSubscriber` and every event, plus the exception hierarchy under `AsyncMongo\Driver\Exception\*`.

**BSON (C)**
- All BSON types (`ObjectId`, `UTCDateTime`, `Binary`, `Decimal128`, `Int64`, `Timestamp`, `Regex`, `Javascript`, `MinKey`, `MaxKey`) and `Document` / `PackedArray`.
- Extended JSON (canonical and relaxed), `Serializable` / `Unserializable` / `Persistable`, and typeMaps (root, document, array, fieldPaths).

**Library (embedded PHP, mongodb/mongodb API)**
- `Client`, `Database` and `Collection`: CRUD, bulkWrite, aggregate, countDocuments, distinct, findOneAndX, indexes and search indexes, explain, watch.
- `ChangeStream` with automatic resume, `GridFS\Bucket` with the `gridfs://` stream wrapper, and `ClientBulkWrite`.
- Beyond mongodb/mongodb's API: `Database::runCursorCommand()` (any cursor-returning command, iterated with `getMore`; `batchSize`, `maxTimeMS`, `comment` and `cursorType` for the getMores), `Collection::listIndexNames()`, `Database::listCollectionObjects()`, `Client::listDatabaseObjects()`, and `Session::getSnapshotTime()` with the `snapshotTime` session option (snapshot reads at a given cluster time).
- `Operation\*` and `Model\*`.

**Connectivity**
- `mongodb://` and `mongodb+srv://` URIs. `mongodb+srv://` follows the Initial DNS Seedlist Discovery spec: returned host names are normalized (A-label form of international names, lowercase) and checked label by label, the TXT record may only set `authSource`, `replicaSet` and `loadBalanced`, and `srvServiceName`, `srvMaxHosts` and `srvAllowedHostsSuffix` are supported, as is the `srvHostValidator` driver option (a callable that gets each host name and returns `true` or `false`). With mongos, the SRV records are looked up again as their TTL runs out (at least 60 s apart) and the topology follows them. **WARNING: `srvAllowedHostsSuffix` and `srvHostValidator` change how SRV host names are validated; doing so can create vulnerabilities.** The lookups use PHP's `dns_get_record()`, which blocks the worker while it runs.
- Standalone, replica set, sharded and load-balanced deployments.
- Read preferences with tags, `maxStalenessSeconds` and the latency window.
- Retryable reads and writes, retries with backoff when the server is overloaded (Client Backpressure: `maxAdaptiveRetries`, `enableOverloadRetargeting`), causal consistency, snapshot sessions, `timeoutMS` (CSOT), Stable API and unacknowledged writes with `moreToCome`.
- zlib, zstd and snappy compression, TLS, and SOCKS5 proxies.
- Topology monitoring in background coroutines, so requests never wait for a heartbeat. Discovery follows the SDAM specification (stale primaries by `setVersion` / `electionId`, `topologyVersion`, wire version checks).
- A [connection pool](#connection-pool) per server following the CMAP spec: `maxPoolSize`, `minPoolSize`, `maxConnecting`, `maxIdleTimeMS`, `waitQueueTimeoutMS`, a fair wait queue and pool events.
- [Connections kept across requests](#php-fpm-and-other-web-servers) under php-fpm, Apache and `php -S`.

## Connection pool

async-mongo keeps a pool of open connections to each MongoDB server and reuses them from one operation to the next.
You do not create or manage the pool yourself: it is part of the client. This section explains how to set it up for your
environment, how to choose its size, what happens when it runs out of connections, and how to monitor it.

The pool follows the MongoDB [Connection Monitoring and Pooling specification](https://github.com/mongodb/specifications/blob/master/source/connection-monitoring-and-pooling/connection-monitoring-and-pooling.md),
which the official drivers follow too. It passes all 33 of the specification's tests.

### Setting it up

The rule is the same everywhere: **create one client per process and share it**. A client is safe to use from any
number of coroutines or fibers at the same time. Each operation borrows a connection from the pool and gives it back
when it is done, even when it fails: there is no `release()` to call, and a cursor or a transaction holds no connection
between its round trips (details and recipes: [guide, section 18](docs/guide.md#18-connection-pools-in-practice)).

**Swoole, OpenSwoole, Swow.** Create the client when the worker starts and keep it for the worker's lifetime:

```php
$server = new Swoole\Http\Server('0.0.0.0', 9501);
$server->set(['worker_num' => 8, 'hook_flags' => SWOOLE_HOOK_ALL]);

$server->on('workerStart', function () {
    $GLOBALS['mongo'] = new AsyncMongo\Client(getenv('MONGODB_URI'), [
        'maxPoolSize' => 50,   // at most 50 connections per MongoDB server in this worker
        'minPoolSize' => 5,    // keep 5 open so the first requests do not wait for a handshake
    ]);
});

$server->on('request', function ($request, $response) {
    $user = $GLOBALS['mongo']->app->users->findOne(['_id' => (int) $request->get['id']]);
    $response->end(json_encode($user));
});

$server->start();
```

**AMPHP and ReactPHP.** Create the client once, before the event loop starts serving requests, and pass it to the code
that needs it. Every fiber shares the same pool.

**PHP-FPM, Apache `mod_php`.** Create the client wherever it suits you, even in every request. The connections are kept
in the worker process between requests, see [PHP-FPM and other web servers](#php-fpm-and-other-web-servers).

**Avoid:**

- *A client per coroutine or per request in a long-running server.* Each new client opens its own connections and
  discovers the topology again, which is slow and leaves connections behind.
- *A connection pool library around the client* (such as `Swoole\ConnectionPool`). The client already is a pool. If
  your framework requires one, give each pooled client `maxPoolSize=1`.
- *Creating the client before `$server->start()`.* It still works (each worker drops what it inherited and opens its
  own connections), but nothing is gained. Create it in `workerStart`.

### Options

Set them in the connection string (`?maxPoolSize=50`) or in the `$uriOptions` array:

| Option | Default | What it does | When to change it |
|---|---|---|---|
| `maxPoolSize` | `100` | Maximum connections per server, counting those in use, idle and being opened. `0` means no limit. | See [Choosing the pool size](#choosing-the-pool-size). |
| `minPoolSize` | `0` | Connections per server opened in advance and kept open. | Set a few (5–10) for latency-sensitive services, so a new worker does not pay for handshakes on its first requests. Only for coroutine and fiber runtimes. |
| `maxIdleTimeMS` | `0` (never) | Closes connections that have been idle for longer than this. | Set it below the idle timeout of any firewall, NAT gateway or proxy between you and MongoDB (for example `60000`), so the pool never hands out a connection that was silently cut. |
| `waitQueueTimeoutMS` | `serverSelectionTimeoutMS` (30 s) | How long an operation may wait for a free connection when the pool is full. | Lower it in web services (for example `2000`) to fail fast instead of piling up requests. |
| `maxConnecting` | `2` | Maximum connections per server being opened at the same time. | Rarely. It protects the server from a flood of handshakes when many requests arrive at once. |

`timeoutMS`, if you use it, limits the whole operation, including the time spent waiting for a connection. When it is
set, it takes the place of `waitQueueTimeoutMS`.

`timeoutMS` (client-side operations timeout) can be set in the URI, as a `Database`, `Collection` or `GridFS\Bucket`
option, as a session's `defaultTimeoutMS` and on each operation; the closest one applies, and `0` means no limit.
Retryable reads and writes are retried until it expires, and the deprecated `maxTimeMS`, `wTimeoutMS` and
`socketTimeoutMS` are ignored while it is set. For cursors, `timeoutMode` picks what it covers: `cursorLifetime` (the
default: the cursor and all of its `getMore`s) or `iteration` (each batch, the default of tailable cursors and change
streams). `withTransaction()` runs within one `timeoutMS`. GridFS operations take no per-call `timeoutMS`: each of their
commands gets the bucket's.

```php
$users = $client->selectCollection('app', 'users', ['timeoutMS' => 2000]);
$users->findOne(['_id' => $id]);                                  // within 2 s, retries included
$cursor = $users->find([], ['timeoutMS' => 500, 'timeoutMode' => 'iteration']);   // 500 ms per batch
```

```php
$client = new AsyncMongo\Client(
    'mongodb://db1,db2,db3/?replicaSet=rs0&maxPoolSize=50&minPoolSize=5&maxIdleTimeMS=60000&waitQueueTimeoutMS=2000'
);
```

### Choosing the pool size

A connection runs one operation at a time. `maxPoolSize` is therefore the number of operations a process can run on
one server **at the same moment**. When more operations than that are in flight, the extra ones wait in line until a
connection is free, and they are served in the order they arrived.

1. **Estimate the concurrency.** How many MongoDB operations does one worker have in flight at its busiest? A Swoole
   worker serving 200 concurrent requests that each make one query at a time needs up to 200; most real workloads need
   far fewer, because queries take a millisecond while requests spend most of their time elsewhere.
2. **Check the total.** The server sees about `processes × maxPoolSize` connections (per replica set member that
   receives traffic), plus one monitoring connection per process and server. 16 workers with `maxPoolSize=50` can open
   up to 800 connections to the primary. Keep that well within what your server allows; MongoDB Atlas sets a connection
   limit for each cluster tier, and every connection uses memory on the server.
3. **Watch it in production.** If operations often wait (`waitQueue` above zero in [the pool statistics](#monitoring-the-pool))
   while the server is not busy, raise `maxPoolSize`. If the server is overloaded, a larger pool will not help: lower
   the concurrency instead.

The default of 100 is a reasonable start for a single coroutine server. With many workers, start lower (20–50) and
adjust from what you measure.

### When the pool is full or a server fails

| Situation | What you get | Retried automatically? |
|---|---|---|
| Every connection stayed busy for `waitQueueTimeoutMS` | `ConnectionTimeoutException`: *Timed out while checking out a connection from connection pool* | No |
| The server became unreachable while the operation waited for a connection | `ConnectionException` | Yes, once, when retryable reads / writes apply (the default) |
| The server failed during the operation | `ConnectionException` | Yes, once, likewise |
| The client was closed with `close()` | `ConnectionException`: *Attempted to check out a connection from closed connection pool* | No |

When a server fails, its pool is emptied right away: operations waiting for a connection are released at once rather
than left to time out, and are retried against a healthy server (after a replica set failover, the new primary). The
pool opens no new connections to the failed server until it answers again.

```php
use AsyncMongo\Driver\Exception\ConnectionTimeoutException;

try {
    $orders->insertOne($order);
} catch (ConnectionTimeoutException $e) {
    // the pool stayed full (or no suitable server was found): shed load rather than retry at once
    http_response_code(503);
}
```

### Monitoring the pool

`getPoolStats()` returns the current state of a server's pool:

```php
foreach ($client->getManager()->getServers() as $server) {
    printf("%s:%d %s\n", $server->getHost(), $server->getPort(), json_encode($server->getPoolStats()));
}
// db1:27017 {"state":"ready","generation":0,"total":12,"available":9,"pending":0,"inUse":3,"waitQueue":0,
//            "maxPoolSize":50,"minPoolSize":5,"maxConnecting":2}
```

| Field | Meaning |
|---|---|
| `inUse`, `available`, `pending` | Connections running an operation, idle in the pool, and being opened. `total` is their sum. |
| `waitQueue` | Operations waiting for a connection right now. Often above zero: the pool is too small, or the server too slow. |
| `state` | `ready`; `paused` while the server has not been reached yet or after it failed; `closed` after `close()`. |
| `generation` | How many times the pool was emptied because the server failed. |

For metrics and logs, implement `AsyncMongo\Driver\Monitoring\ConnectionPoolSubscriber` and register it with
`$client->addSubscriber()`. The interface has a method for each of the 11 pool events; implement the ones you need and
leave the others empty:

```php
use AsyncMongo\Driver\Monitoring\{ConnectionPoolSubscriber, ConnectionCheckedOutEvent, ConnectionCheckOutFailedEvent};

final class PoolMetrics implements ConnectionPoolSubscriber
{
    // an operation got a connection: how long did it wait?
    public function connectionCheckedOut(ConnectionCheckedOutEvent $e): void
    {
        if ($e->getDurationMicros() > 50_000) {
            error_log(sprintf('waited %d ms for a connection to %s:%d', $e->getDurationMicros() / 1000, $e->getHost(), $e->getPort()));
        }
    }

    // an operation got no connection: "timeout", "connectionError" or "poolClosed"
    public function connectionCheckOutFailed(ConnectionCheckOutFailedEvent $e): void
    {
        error_log("no connection to {$e->getHost()}:{$e->getPort()}: {$e->getReason()}");
    }

    public function connectionPoolCreated($e): void {}
    public function connectionPoolReady($e): void {}
    public function connectionPoolCleared($e): void {}
    public function connectionPoolClosed($e): void {}
    public function connectionCreated($e): void {}
    public function connectionReady($e): void {}
    public function connectionClosed($e): void {}
    public function connectionCheckOutStarted($e): void {}
    public function connectionCheckedIn($e): void {}
}

$client->addSubscriber(new PoolMetrics());
```

<details>
<summary>All pool events</summary>

Every event has `getHost()` and `getPort()`. The classes are in `AsyncMongo\Driver\Monitoring`.

| Subscriber method | Event class | Emitted when | Other getters |
|---|---|---|---|
| `connectionPoolCreated` | `ConnectionPoolCreatedEvent` | the pool for a server is created | `getOptions()` |
| `connectionPoolReady` | `ConnectionPoolReadyEvent` | the server answered and the pool accepts operations | |
| `connectionPoolCleared` | `ConnectionPoolClearedEvent` | the server failed and the pool was emptied | `getServiceId()`, `getInterruptInUseConnections()` |
| `connectionPoolClosed` | `ConnectionPoolClosedEvent` | the client was closed or the server left the topology | |
| `connectionCreated` | `ConnectionCreatedEvent` | a connection starts to be opened | `getConnectionId()` |
| `connectionReady` | `ConnectionReadyEvent` | it is connected, handshaken and authenticated | `getConnectionId()`, `getDurationMicros()` |
| `connectionClosed` | `ConnectionClosedEvent` | a connection is closed | `getConnectionId()`, `getReason()`: `stale`, `idle`, `error` or `poolClosed` |
| `connectionCheckOutStarted` | `ConnectionCheckOutStartedEvent` | an operation asks for a connection | |
| `connectionCheckOutFailed` | `ConnectionCheckOutFailedEvent` | it did not get one | `getReason()`: `timeout`, `connectionError` or `poolClosed`; `getDurationMicros()` |
| `connectionCheckedOut` | `ConnectionCheckedOutEvent` | it got one | `getConnectionId()`, `getDurationMicros()` (time spent waiting) |
| `connectionCheckedIn` | `ConnectionCheckedInEvent` | it gave the connection back | `getConnectionId()` |

</details>

### How it works

For those who want the details:

- **One pool per server.** In a replica set, the primary and each secondary have their own pool and their own `maxPoolSize`.
- **Fair queue.** When the pool is full, operations wait in a first-come, first-served queue. Waiting suspends only the
  coroutine or fiber concerned; the rest of the process keeps running.
- **Opening connections.** At most `maxConnecting` connections per server are opened at a time. An operation that
  would open one takes a connection that another operation returns in the meantime, if one comes back first.
- **Health checks.** A connection is not handed out if it has been idle longer than `maxIdleTimeMS`, if it failed
  earlier, or if the server closed it while it sat idle in the pool.
- **Failures.** The pool is "paused" until the server answers its first check, and again after the server fails. A
  failure empties the pool: idle connections are closed, connections in use are closed when they are returned, and
  waiting operations fail at once with a retryable error. If the server stops answering its monitor altogether,
  operations still running on it are interrupted too. Errors from connections opened before the failure no longer
  affect the server's state.
- **Overload.** A connection that fails while it is being opened, as an overloaded server may cause, is labelled
  `SystemOverloadedError` / `RetryableError`, and the pool is not emptied for it.
- **`fork()`.** A child process does not use the connections it inherited from its parent, which still belong to the
  parent. It closes its copies without touching the sockets and opens its own.
- **Blocking mode** (no async runtime). A process runs one operation at a time, so each pool normally holds a single
  connection. `minPoolSize` has no effect there, because nothing runs in the background.

## PHP-FPM and other web servers

PHP-FPM, Apache `mod_php` and `php -S` serve many requests, one after another, in each worker process. Without help,
every request would start from nothing: a TCP connection, a TLS handshake, the MongoDB handshake, authentication and a
topology scan, all before the first query. That is several round trips per request.

async-mongo keeps this work in the worker process, as ext-mongodb does. **No code changes are needed.**

```php
// index.php, served by php-fpm
$client = new AsyncMongo\Client(getenv('MONGODB_URI'));   // picks up this worker's open connections
$user = $client->app->users->findOne(['_id' => $id]);
```

What happens:

1. When a client is no longer used (its last reference goes away, or the request ends), its idle connections are set
   aside in the worker process instead of being closed. So is what the client learned about the topology: the servers
   and their roles.
2. The next client created in the same worker **with the same connection string, URI options and driver options**
   takes them over. Its first query goes out at once over an authenticated connection.
3. Before reuse, each connection is checked: still open, and not idle longer than `maxIdleTimeMS`. Connections the
   server closed in the meantime (for example after a restart) are dropped and replaced, without errors.
4. Topology information is reused for up to `heartbeatFrequencyMS` (10 s by default). After that, the servers are
   checked again, over the monitoring connection kept from earlier requests.

To check that it works, run this in a few requests: the address stays the same while the worker serves them.

```php
$you = $client->getManager()->executeCommand('admin', new AsyncMongo\Driver\Command(['whatsmyuri' => 1]))->toArray()[0]->you;
error_log("pid " . getmypid() . " uses $you");
```

Good to know:

- Connections belong to one worker process. In a steady state each worker holds one monitoring connection per server
  in the topology, plus one connection per server its requests use. With a three-member replica set and reads on the
  primary, that is 4 per worker: 80 for 20 FPM workers.
- `close()` (`$client->getManager()->close()`) really closes the connections; nothing is kept.
- Clients with different credentials or options never share connections.
- To turn it off for a client, pass the driver option `disableClientPersistence`:

  ```php
  $client = new AsyncMongo\Client($uri, [], ['disableClientPersistence' => true]);
  ```

| Environment | Connections kept between requests |
|---|---|
| PHP-FPM, Apache `mod_php`, `php -S`, other web SAPIs | yes |
| CLI scripts (`php script.php`) | no: one script per process, nothing to reuse |
| Swoole, OpenSwoole, Swow, AMPHP, ReactPHP | not needed: the process lives on, keep the client yourself |
| `loadBalanced=true`, ZTS builds | no |

## Authentication

| Mechanism | Notes |
|---|---|
| SCRAM-SHA-256, SCRAM-SHA-1 | Default. SASLprep with `ext-intl` |
| MONGODB-X509 | TLS client certificate |
| PLAIN | LDAP (Enterprise) |
| MONGODB-AWS | Credentials from the URI, environment, web identity, ECS or EC2 |
| MONGODB-OIDC | `oidcCallback` driver option or `ENVIRONMENT` (test, azure, gcp, k8s); re-authenticates on error 391 |
| GSSAPI (Kerberos) | Build with `--with-async-mongo-gssapi`. Uses the ticket cache (`kinit`) or a password in the URI. Supports `SERVICE_NAME`, `SERVICE_HOST`, `SERVICE_REALM` and `CANONICALIZE_HOST_NAME` |

```php
new Client('mongodb://app%40EXAMPLE.COM@db.example.com/?authMechanism=GSSAPI');
```

## Client-side field level encryption

Build with `--with-async-mongo-mongocrypt` to get CSFLE and Queryable Encryption.

```php
use AsyncMongo\BSON\Binary;
use AsyncMongo\Client;

$kms = ['local' => ['key' => new Binary($masterKey96Bytes)]];

// 1. Create a data key
$keyVault   = new Client($uri);
$encryption = $keyVault->createClientEncryption(['keyVaultNamespace' => 'encryption.__keyVault', 'kmsProviders' => $kms]);
$keyId      = $encryption->createDataKey('local');

// 2. Fields are encrypted and decrypted automatically
$client = new Client($uri, [], ['autoEncryption' => [
    'keyVaultNamespace'  => 'encryption.__keyVault',
    'kmsProviders'       => $kms,
    'encryptedFieldsMap' => ['app.patients' => ['fields' => [
        ['path' => 'ssn', 'bsonType' => 'string', 'keyId' => $keyId, 'queries' => ['queryType' => 'equality']],
    ]]],
    'extraOptions' => ['cryptSharedLibPath' => '/opt/mongo_crypt_v1.so'],
]]);

$patients = $client->selectCollection('app', 'patients');
$patients->insertOne(['name' => 'Ann', 'ssn' => '123-45-6789']);   // ssn is stored encrypted
$patients->findOne(['ssn' => '123-45-6789']);                       // and can still be queried
```

**Explicit encryption** with `ClientEncryption`:
- Data keys: `createDataKey`, `rewrapManyDataKey`, `deleteKey`.
- Encryption: `encrypt`, `encryptExpression`, `decrypt`.
- Key lookup: `getKey`, `getKeys`, `getKeyByAltName`, `addKeyAltName`, `removeKeyAltName`.
- Algorithms: Deterministic, Random, Indexed, Unindexed and Range.

**Automatic encryption** with the `autoEncryption` driver option:
- `schemaMap` for CSFLE, `encryptedFieldsMap` for Queryable Encryption.
- `keyVaultClient`, `bypassAutoEncryption`, `bypassQueryAnalysis` and `tlsOptions`.
- KMS providers: local, aws, azure, gcp and kmip.
- Query analysis with crypt_shared (`cryptSharedLibPath`) or mongocryptd (`mongocryptdURI`, `mongocryptdBypassSpawn`, `mongocryptdSpawnPath/Args`).

`Database::createEncryptedCollection()` creates the data keys and the Queryable Encryption state collections.
`dropCollection()` removes those state collections again.

## Configuration

`php.ini` settings:

| Setting | Default | Meaning |
|---|---|---|
| `async_mongo.enable_library` | `1` | Load the embedded `AsyncMongo\Client` library layer |
| `async_mongo.warn_blocking` | `1` | Warn when an operation runs in a Swoole / OpenSwoole coroutine while the runtime hooks are off, which would block |
| `async_mongo.runtime` | `auto` | `auto`, `swoole`, `openswoole`, `swow`, `revolt`, `react` or `blocking` (see [Async runtimes](#async-runtimes)) |

Connection string options follow the [MongoDB URI specification](https://www.mongodb.com/docs/manual/reference/connection-string/).

## Performance

The heavy work runs in C: BSON, sockets, OP_MSG, compression, authentication, bulk splitting, cursors and topology. The embedded PHP layer adds about 1–1.5 µs per operation.

Benchmark of async-mongo 1.1.0 under every supported runtime against the official drivers for Node.js and Java, every driver on a connection pool of 100. **Every client gets one CPU core**: PHP's async runtimes and Node.js run on one thread (one process per core in production), so this compares the drivers on the same CPU budget. Each driver runs in its own Linux container, against the same MongoDB 8.3 container. The table shows the median of 5 rounds in ops/s; the ranges are in the details.

| Workload (ops/s, higher is better) | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | Node.js 24 | Java 25 (virtual threads) | Java 25 (platform threads) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 concurrent | 62,813 | 62,770 | 67,904 | 58,078 | 53,853 | 18,022 | 23,094 | 37,738 |
| insertOne, 100 concurrent | 44,838 | 44,079 | 45,754 | 43,658 | 43,413 | 21,839 | 26,874 | 31,247 |
| findOne with index, sequential | 14,724 | 14,590 | 14,921 | 14,373 | 14,783 | 9,883 | 13,120 | 14,538 |
| find 100 docs → array | 5,349 | 5,427 | 5,343 | 5,406 | 5,294 | 3,388 | 3,969 | 4,764 |
| find + iterate 5000 docs | 188 | 190 | 190 | 190 | 200 | 47 | 269 | 267 |
| insertMany 1000 docs | 283 | 235 | 286 | 274 | 260 | 181 | 186 | 150 |

- **Concurrent work:**
  - Every runtime is clearly ahead of both Java modes and Node.js, in every round.
  - findOne: 1.4–1.8× Java on platform threads and 3.0–3.8× Node.js.
  - insertOne: about 1.4× Java on platform threads and 2× Node.js.
- **Sequential operations:**
  - Level with Java on platform threads on findOne with index, and ahead of Java and Node.js on find 100 docs and insertMany.
  - Java leads when iterating large results. Node.js is last on the find rows.
- **Java's virtual threads** run with `-Djdk.pollerMode=2`, their fastest setting here.
  - They are behind platform threads because, on one core, their concurrent throughput halves once the JVM has handled one large message.
  - The best case before that (48k–50k findOne/s) is still below every PHP runtime.
- **Among the runtimes:** level on insertOne. On findOne Swow is clearly first.

Details are in [bench/README.md](bench/README.md):
- why Node.js is behind (a CPU profile);
- the virtual thread measurements;
- the table with two cores per client, where Java on platform threads uses both cores and is level with the fastest runtimes on findOne;
- the settings and the scripts to reproduce it.

## Testing

```sh
docker compose up --build --exit-code-from tests --abort-on-container-exit tests
```

This command starts a full test environment:
- MongoDB 7 and 8 replica sets, a three-node replica set for failover, and a server with authentication;
- a `requireTLS` server with a self-signed CA and client certificates;
- a sharded cluster behind HAProxy (load-balanced mode) and a SOCKS5 proxy;
- a Kerberos KDC with MongoDB Enterprise, and mongocryptd.

| Suite | Covers |
|---|---|
| `testsuite/run.php` | CRUD, BSON, transactions, change streams, GridFS, coroutines, authentication |
| `testsuite/features.php` | Stable API, `w:0`, `timeoutMS`, snapshot, SDAM, MongoDB 8 bulkWrite, load balancer, SOCKS5 |
| `testsuite/security.php` | Kerberos, CSFLE and Queryable Encryption (crypt_shared and mongocryptd) |
| `testsuite/tls.php` | TLS: CA and host name verification, large messages, concurrency, MONGODB-X509 |
| `testsuite/failover.php` | Repeated primary step downs under load from 50 coroutines: no failed or duplicated operation |
| `testsuite/bson_corpus.php` | The official [BSON corpus](https://github.com/mongodb/specifications/tree/master/source/bson-corpus) (3,800+ checks) |
| `testsuite/cmap.php` | The official [connection pool spec tests](https://github.com/mongodb/specifications/tree/master/source/connection-monitoring-and-pooling/tests/cmap-format) (all 33, failPoint tests included) |
| `testsuite/persistence.php` | Connections kept across requests: a `php -S` server, reuse, `disableClientPersistence`, `close()` |
| `testsuite/sdam.php` | The official [server discovery and monitoring tests](https://github.com/mongodb/specifications/tree/master/source/server-discovery-and-monitoring/tests) (all 186 of `rs`, `single`, `sharded`, `errors`, `load-balanced` and `monitoring`): replica set discovery, stale primaries (`setVersion` / `electionId`), `topologyVersion`, application errors, wire version compatibility |
| `testsuite/srv.php` | The official [initial DNS seedlist discovery tests](https://github.com/mongodb/specifications/tree/master/source/initial-dns-seedlist-discovery/tests) (`replica-set`, `sharded`, `load-balanced`, `stub`), the SRV options of the URI options tests, and the prose tests of that spec and of [SRV polling](https://github.com/mongodb/specifications/tree/master/source/polling-srv-records-for-mongos-discovery). CI runs it against a replica set, a sharded cluster and a load balancer on the ports the public `test.build.10gen.cc` records point at |
| `testsuite/fpm.php` | php-fpm workers driven by a FastCGI client, with and without opcache + JIT: each worker keeps its own connections, workers recycled by `pm.max_requests`, and what a request leaves behind (open cursors, a transaction never committed, a fatal error, `exit()`, an uncaught exception, a worker killed by `request_terminate_timeout`) leaves nothing open on the server. CI runs it on PHP 8.1, 8.3 and 8.5 |
| `testsuite/enterprise_auth.php` | MongoDB Enterprise with PLAIN through OpenLDAP, MONGODB-AWS through a mock STS that checks the SigV4 signature (credentials from the URI, the environment, ECS, EC2 IMDSv2 and `AssumeRoleWithWebIdentity`, and their caching), and MONGODB-OIDC with a mock identity provider (callback, token cache, reauthentication on error 391, `ENVIRONMENT` test, k8s, azure and gcp against mock metadata services), in blocking mode and inside Swoole: `docker compose --profile eauth run --rm eauth-tests` |
| `testsuite/search.php` | Atlas Search and Vector Search against `mongodb/mongodb-atlas-local` (mongod with mongot, no Atlas account): search index management, `$search`, `$searchMeta` and `$vectorSearch`, in blocking mode and from 20 Swoole coroutines at once; CI also runs mongo-php-library's search index prose tests: `docker compose --profile atlas run --rm atlas-tests` |
| `testsuite/uri_spec.php` | The official [connection string tests](https://github.com/mongodb/specifications/tree/master/source/connection-string), including credential disclosure |
| `testsuite/runtimes.php` | The same scenarios under Swoole, OpenSwoole, Swow, AMPHP, ReactPHP and blocking mode: overlapping queries, a timer that keeps ticking, timeouts, pool sharing, cursors, cursors freed by the cycle collector, TLS |
| `testsuite/soak.php` | 32 tasks run a mix of operations (writes, cursors abandoned half way, aggregations, transactions, duplicate key errors, operations that exceed `timeoutMS`) for a while under one runtime; memory, open sockets and server cursors must not grow and the pool must stay within `maxPoolSize`. CI runs it for 15 s under every runtime |
| `testsuite/fuzz_bson.php` | Mutation fuzzer for the BSON and Extended JSON decoders |
| `testsuite/leak.php`, `compression.php` | Memory and cursor leaks, wire compression |

The official [unified spec tests](https://github.com/mongodb/specifications) also run through the test harness of [mongo-php-library](https://github.com/mongodb/mongo-php-library). They cover CRUD, transactions, sessions, retryable reads and writes, change streams, GridFS, command monitoring, read/write concern, versioned API, server discovery and monitoring, connection pool events and client backpressure. In this run every `MongoDB\X` class resolves to `AsyncMongo\X`, and the library's own code is never loaded.

The harness is extended by [`testsuite/unified/harness.patch`](testsuite/unified/harness.patch) with what ext-mongodb cannot run because it has no connection pool: CMAP and SDAM events, `waitForEvent`, `assertEventCount`, `assertNumberConnectionsCheckedOut`, threads and topology operations. This adds the server-discovery-and-monitoring and client-backpressure test directories, and the pool, handshake-retry and backpressure tests the stock harness skips.

CI runs the 2,780 tests **once per runtime** (blocking, Swoole, OpenSwoole, Swow, AMPHP and ReactPHP) against a three-node replica set, a sharded cluster with two mongos and a sharded cluster behind a load balancer, and once more against a MongoDB 4.4, 5.0, 6.0, 7.0 and 9.0 replica set. They include the client-side operations timeout (`timeoutMS`) directory and, with crypt_shared, the client-side encryption tests. Each test runs inside the runtime's scheduler, and the harness's threads are coroutines or fibers of that runtime. All of them pass. Skipped tests need another topology or server version, or services CI does not have (cloud KMS providers, for example). Incomplete ones are marked by the harness itself (ext-mongodb features async-mongo does not reproduce, such as structured log messages), or need the streaming server monitoring protocol (see Limitations).

The client-side encryption tests also run against the mock KMS servers of drivers-evergreen-tools ([`docker/kms`](docker/kms): KMIP, TLS endpoints with an expired certificate, a wrong host name or a required client certificate, KMS fail points), with the unified tests and mongo-php-library's prose tests (`SWM_UNIFIED_TEST=tests/SpecTests/ClientSideEncryptionSpecTest.php`), including the ones it marks incomplete for ext-mongodb (Decimal128 range, named KMS providers, compact). Only the tests that need real AWS, Azure or GCP credentials skip.

```sh
MONGODB_URI='mongodb://127.0.0.1:27017/?replicaSet=rs0' tools/run-unified.sh                 # all groups, blocking
MONGODB_URI=... SWM_UNIFIED_RUNTIME=swoole tools/run-unified.sh --filter testChangeStreams   # inside Swoole
MONGODB_URI=... SWM_UNIFIED_RUNTIME=amp SWM_VENDOR=/path/to/vendor/autoload.php tools/run-unified.sh
```

Pick the versions with environment variables, and set `SANITIZE=asan` to build the extension with AddressSanitizer and UndefinedBehaviorSanitizer:

```sh
PHP_VERSION=8.4 SWOOLE_VERSION=6.2.7 MONGO_IMAGE=mongo:8 docker compose up --build --exit-code-from tests --abort-on-container-exit tests
ASYNC_RUNTIME=swow docker compose up --build --exit-code-from tests --abort-on-container-exit tests   # or openswoole
SANITIZE=asan docker compose up --build --exit-code-from tests --abort-on-container-exit tests
```

GitHub Actions runs every suite for each push on Linux x86_64 and arm64, across PHP 8.1–8.6 (8.6 without the coroutine runtimes, which have no 8.6 release yet), Swoole 5.1 and 6.2, OpenSwoole 22 and 26, Swow 2 and MongoDB 6, 7, 8 and 9, plus one run under ASan/UBSan; every job also runs the runtime and soak suites under AMPHP, ReactPHP and blocking mode. The unified spec tests also run against a MongoDB 4.4, 5.0, 6.0, 7.0 and 9.0 replica set. A separate workflow soaks every runtime for an hour.

## Limitations

- `tlsCRLFile` is not supported.
- Server monitoring polls: a server is checked with `hello` when a check is due (`heartbeatFrequencyMS`) or after an error, never over the streaming protocol. A new primary after a planned step-down is therefore found by the first operation that reaches the old one, or by the next due check, not pushed by the server.
- ZTS (thread-safe) PHP builds are not supported.
- libkrb5 opens its own sockets, which no runtime can hook. So the Kerberos ticket exchange (only when a new connection is opened) briefly blocks the worker.
- Under AMPHP and ReactPHP host names are resolved with the system resolver (`getaddrinfo`), which blocks briefly when a new connection is opened, as in PHP's own stream functions.
- On arm64, Swoole's context switch does not preserve the floating-point registers `d8`–`d15`. The I/O code is therefore compiled with `-mgeneral-regs-only` and keeps all time in integer microseconds. This is handled for you.

## License

[MIT](LICENSE)
