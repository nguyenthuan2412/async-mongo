# Changelog

## 2.0.0

### One connection per server, no connection pool

Breaking. Like ext-mongodb, a client now has one connection to each server it uses (plus the monitoring connections).
Applications that need operations to run at the same moment pool clients themselves, with any pool library.

- The coroutines and fibers sharing a client take turns on its connection through a fair FIFO wait queue. An operation
  holds it for one round trip; cursors and transactions hold nothing between round trips.
- Load balanced mode: a cursor or a transaction pinned to the connection gives it back between round trips too (a pin
  count replaces the checked out pinned connection), so the next command on the same client no longer waits for it.
- A command run from inside a callback of a command on the same connection (a monitoring subscriber) fails at once with
  a `LogicException` instead of waiting for itself.
- `timeoutMS` limits the wait for the connection; otherwise an operation waits until the connection comes back, the
  server fails or the client is closed.
- `maxPoolSize`, `minPoolSize`, `maxConnecting`, `maxIdleTimeMS` and `waitQueueTimeoutMS` are accepted and ignored.
- Removed: `Server::getPoolStats()`, `ConnectionPoolSubscriber` and the 11 connection pool event classes,
  `Manager::__swmPool()` and the CMAP spec test runner (`testsuite/cmap.php`).
- The unified test harness marks tests that observe CMAP events or count checked out connections as incomplete, as
  ext-mongodb's does. `testsuite/runtimes.php` checks that a client keeps one connection per server under 50 tasks, that
  the tasks of one client take turns, and that the queries of separate clients overlap.

### Streaming server monitoring

- Under Swoole, OpenSwoole, Swow and AMPHP a server is monitored with the streaming protocol (MongoDB 4.4+): a monitor
  task sends awaitable `hello` commands (`topologyVersion` + `maxAwaitTimeMS`) and the server answers as soon as its
  state changes. A second task per server measures the round trip time over its own connection. Awaited heartbeats
  are reported with `isAwaited()` true.
- New URI option `serverMonitoringMode`: `auto` (the default: stream, except under ReactPHP, in blocking mode and in
  load balanced mode), `stream` or `poll`.
- The monitor tasks never keep a program alive: they stop with the client, when nothing else is left to run (the end of
  `Coroutine\run()`, of the event loop, of the script) and when a Swoole / OpenSwoole server worker is stopping.
- An application error that marks a server unknown cancels its awaited `hello` and checks it again at once.
- `testsuite/runtimes.php` checks the awaited heartbeats, that programs and server workers end promptly while servers
  are monitored, and that an idle server worker keeps streaming. The unified SDAM tests for `serverMonitoringMode`
  and rediscovery now run under every coroutine runtime and AMPHP.

### Fixed

- `Session::withTransaction()` with `timeoutMS`: a `TransientTransactionError` raised by the callback once the time
  had run out (or by an operation that hit the limit) started the callback again with nothing left; it now throws the
  timeout error.
- The CSOT error raised when the remaining time is below the server's round trip time gives both values.

## 1.1.0

### Connection pool (CMAP)

Every server now has a connection pool that follows the MongoDB Connection Monitoring and Pooling specification. It
passes all 33 cmap-format spec tests, which run in CI (`testsuite/cmap.php`, failPoint tests included).

- Pool states: paused until the server's first successful check, ready, paused again when cleared, closed.
- A fair FIFO wait queue. A waiting task suspends only its own coroutine or fiber, and is woken when a connection comes
  back or a slot opens. The previous implementation polled every millisecond.
- New URI options:
  - `minPoolSize`: connections kept open by background tasks in the coroutine and fiber runtimes;
  - `maxConnecting` (default 2): limits the number of connections opened at the same time.
  - `maxPoolSize` now counts connections being opened as well.
- `waitQueueTimeoutMS` (`timeoutMS` takes precedence). The timeout error is now `ConnectionTimeoutException`:
  *Timed out while checking out a connection from connection pool*.
- Clearing a pool:
  - fails every queued checkout at once with a retryable error;
  - closes idle connections of the old generation;
  - with a server monitor timeout, also interrupts the operations in progress on that server.
- SDAM error handling:
  - errors from connections of an older generation are ignored;
  - a failed handshake marks the server unknown and clears its pool before the connection is reported closed;
  - network errors while opening a connection get the backpressure labels `SystemOverloadedError` and `RetryableError`,
    and do not clear the pool.
- Fork safety: after `pcntl_fork()`, the child abandons the inherited connections without touching their sockets, and
  opens its own.
- Monitoring:
  - `AsyncMongo\Driver\Monitoring\ConnectionPoolSubscriber` with the 11 CMAP events (`ConnectionPoolCreatedEvent` …
    `ConnectionCheckedInEvent`);
  - `Server::getPoolStats()`.

### Server discovery and monitoring

The topology now follows the state machine of the SDAM specification. It passes all 178 tests of its `rs`, `single`,
`sharded`, `errors` and `load-balanced` directories, which run in CI (`testsuite/sdam.php`). Hello replies and errors
are fed to a topology without any I/O.

- Stale primaries: the topology keeps the highest `setVersion` and `electionId` seen from a primary (electionId first
  from MongoDB 6.0). A primary reporting older ones is ignored and marked unknown, so a member that was primary before
  a network partition can no longer take writes from the driver. A new primary marks the previous one unknown.
- `topologyVersion`: a hello reply or a state change error older than the server's current description is ignored.
  A state change error stores its `topologyVersion` in the server description.
- Replica set members whose `me` differs from the address they were reached at are removed, as are members of
  another set. A member in `hidden` mode is `RSOther` (never selected).
- A standalone server among several seeds, or a mongos in a replica set, is removed. In a sharded topology,
  servers that are not mongos are removed. A replica set ghost leaves the topology type unknown.
- `directConnection` with `replicaSet`: a server of another set is unknown.
- Errors on application connections follow the specification's rules:
  - Errors from a connection of an older pool generation are stale and ignored.
  - A timeout after the handshake changes nothing.
  - "Not writable primary" / "node is recovering" errors (by code, or by legacy message when there is no code) mark
    the server unknown. The pool is cleared only on shutdown codes or before MongoDB 4.2.
  - A `writeConcernError` with such a code counts as well.
- Wire version compatibility: a server whose wire version this driver does not speak (older than MongoDB 4.2) makes
  server selection fail at once, with the reason.
- Fixed: a `timeoutMS` expiry while reading a reply was handled as a network error. It marked the server unknown
  and cleared its pool, and the `killCursors` of a cursor closed after a `getMore` timeout never reached the server.

### New API

Beyond mongodb/mongodb's API, from the drivers' specifications. About 90 unified spec tests that used to be
skipped now run:

- `Database::runCursorCommand($command, $options)` runs any command that returns a cursor (find, aggregate,
  checkMetadataConsistency, ...) and returns that cursor, iterated with `getMore` (run command spec):
  - The options `batchSize`, `maxTimeMS` and `comment` apply to the getMores.
  - `cursorType` is `tailable` or `tailableAwait`; `timeoutMS` and `timeoutMode` apply as usual.
  - A reply that is not a cursor is an error.
  - In the driver, `Command` accepts the getMore options `batchSize`, `maxTimeMS`, `comment`, `tailable` and
    `requireCursor`.
- `Collection::listIndexNames()`, `Database::listCollectionObjects()` (`Collection` objects) and
  `Client::listDatabaseObjects()` (`Database` objects).
- `Session::getSnapshotTime()`, and the `snapshotTime` option of `startSession()` (with `snapshot: true`): snapshot
  reads at a given cluster time, for example the one of another snapshot session.

### Connections kept across requests (PHP-FPM, Apache, `php -S`)

- When a client is released, its idle connections are parked as persistent streams, together with its monitoring
  connection and a topology snapshot.
- The next client in the same process with the same URI, URI options and driver options takes them over. Its first
  command needs no connect, handshake, authentication or topology scan.
- Parked connections are checked for liveness and `maxIdleTimeMS` before reuse.
- Opt out with the driver option `disableClientPersistence`.
- Not used in the CLI, under ZTS, in load-balanced mode or inside an async runtime.

### Retries when the server is overloaded (Client Backpressure)

MongoDB 8.2+ can reject work when it is overloaded, with errors labelled `SystemOverloadedError` and `RetryableError`.
The driver now follows the Client Backpressure specification:

- Such an error is retried for **every** command, including those that are not otherwise retryable (`updateMany`,
  `getMore`, `runCommand`, commands inside a transaction), as long as `retryReads` / `retryWrites` allow it.
- Each retry waits first: a random delay of up to `100 ms × 2^attempt` (at most 10 s), or based on the server's
  `baseBackoffMS` when the error carries one. The delay never goes past `timeoutMS`.
- New URI options:
  - `maxAdaptiveRetries` (default 2): retries after an overload error. Once an overload error is seen, this also caps
    the retries of the retryable reads and writes policies;
  - `enableOverloadRetargeting` (default `false`): retry on another server than the overloaded one when there is one.
- The handshake announces `backpressure: "2"`.

**If your application has its own retry loop around MongoDB calls**, it now runs on top of these retries. Check that the
total time spent retrying is still what you want.

### `mongodb+srv://` (Initial DNS Seedlist Discovery, SRV polling)

`mongodb+srv://` now follows the current specification. All its spec tests (`replica-set`, `sharded`, `load-balanced`,
`stub`) and prose tests pass, and CI runs them against each deployment (`testsuite/srv.php`).

- Host names with one or two labels are accepted (`mongodb+srv://localhost`, `mongodb+srv://mongo.local`); a returned
  host then needs one more label. They used to be rejected.
- Returned host names are normalized: the trailing `.` is removed, international names are converted to their A-label
  (Punycode) form with ext-intl, or with a built-in converter if ext-intl is not loaded, and the name is lowercased.
  Every label must be non-empty and contain only letters, digits, `-` and `_`.
- A returned host outside the SRV domain is now an error. It used to be dropped silently.
- The TXT record may only set `authSource`, `replicaSet` and `loadBalanced`. More than one TXT record is an error.
- `srvMaxHosts` conflicts with `replicaSet` and with `loadBalanced=true`, including when they come from the TXT record.
- `srvServiceName`, `srvMaxHosts` and `srvAllowedHostsSuffix` are rejected with a `mongodb://` URI.
- New URI option `srvAllowedHostsSuffix` and driver option `srvHostValidator`. If the validator throws, the exception
  is the previous exception of the driver's error.
- SRV polling: with mongos (or a topology that is still unknown), the SRV records are looked up again once their
  lowest TTL has passed, at least 60 s apart. Hosts that disappear are removed and new ones added, within
  `srvMaxHosts`. A failed lookup changes nothing and is retried after `heartbeatFrequencyMS`.

### PHP 8.6

- Builds on PHP 8.6, which removed `XtOffsetOf()` (the extension now uses C's `offsetof()`).
- CI runs every suite on PHP 8.6 in blocking mode and under AMPHP and ReactPHP. Swoole, OpenSwoole and Swow have no
  release that builds on PHP 8.6 yet.
- The official `php:8.6` Docker images are ZTS only, and ZTS is not supported yet. The test Dockerfile takes
  `PHP_THREAD_SAFETY=nts` to rebuild PHP non thread safe from the image's own source.
- The test images build PECL extensions from their tarballs (`docker/pecl-build`): the `php:8.6` images ship without
  `pecl`.

### Fixed

- Retryable writes during a primary step down on MongoDB 9.0, found by `testsuite/failover.php`:
  - when the retry fails with an error labelled `NoWritesPerformed`, the error reported is the previous one (the
    most recent without that label), as the retryable writes specification requires. The retry's error was reported,
    although the first attempt had written the document. When that original error is a write concern error, the
    `BulkWriteException` carries the write's result and its `WriteConcernError`, as when it is not retried
    (mongo-php-library's prose test 3, now run in CI with the other retryable writes prose tests);
  - MongoDB 9.0 interrupts operations (`InterruptedDueToReplStateChange`) before it increments its
    `topologyVersion`, so SDAM ignores the error as stale and the immediate retry went to the primary stepping down.
    After such an error (one with the topologyVersion already known), the retry first checks the topology, for at
    most `minHeartbeatFrequencyMS` (500 ms) until the server steps down or reports a newer topologyVersion. Step
    downs under load no longer fail writes.
- Compatibility with ext-mongodb, found by mongo-php-library's client-side encryption prose tests:
  - a bulk write that fails on authentication or encryption raises a `BulkWriteException`, with the original exception
    as its previous one, as it does for network errors;
  - a connection closed or reset while a command is sent or its reply read raises a
    `ConnectionTimeoutException` (ext-mongodb maps socket errors to it), still a `ConnectionException`;
  - server selection errors read "No suitable servers found", as in ext-mongodb;
  - the `tlsOptions` of `autoEncryption` and `ClientEncryption` (and each provider's entry) may be objects;
  - the library passes command documents (filters, updates, sorts, projections, ...) to the driver as they are, so
    `Int64` values in them keep their type. They were converted to arrays first, which turned a 32-bit-sized `Int64`
    into an `int` and broke Queryable Encryption range queries on `long` fields;
  - `var_dump()`, `(array)` and comparisons of a `Server` show its description (`host`, `port`, `type`, `is_primary`,
    ..., `last_hello_response`, `round_trip_time`), as in ext-mongodb, and `==` tells whether two `Server` objects are the same server of the same client: two servers no longer compare equal
    (mongo-php-library's retryable writes prose test 4);
  - `Collection::listSearchIndexes()` returns a `CachingIterator` (countable, can be iterated more than once), as in
    mongo-php-library.
- End of a request (PHP-FPM, Apache, `php -S`): cursors still open are killed and transactions in progress are
  aborted before the connections are kept for the next request, also after a fatal error, `exit()` or an uncaught
  exception. They used to stay open on the server: cursors until the server's 10 minute timeout, and transactions,
  with the locks they hold, until `transactionLifetimeLimitSeconds`. Each of these commands waits at most 2 s.
- A session freed with a transaction in progress aborts it, as `endSession()` does (sessions spec). It used to go back
  to the pool with the transaction still open on the server.
- A client freed with cursor kills still queued (cursors freed while no command could be sent) sends them first.

- `timeoutMS` short-circuit (the remaining time below the server's minimum round trip time): a server's RTT samples
  are the round trip of the `hello` alone. A check that had to open a new monitoring connection counted the connect
  time too, and a snapshot of the topology kept across requests added an earlier client's RTT, either of which could
  make an operation fail at once with plenty of time left.

- AMPHP and ReactPHP before PHP 8.4: a cursor left open and freed by the cycle collector (`gc_collect_cycles()`, or the
  automatic collection) sent its `killCursors` from the destructor, where PHP does not allow a Fiber switch. The wait
  for a pooled connection then held the whole event loop, and with every connection in use the other tasks timed out
  waiting for the pool. A check out that would have to wait where no Fiber switch is allowed now fails at once; such a
  cursor's `killCursors` goes with the client's next command (or `Manager::close()`). A kill that needs no waiting
  (a free connection, a load balanced cursor's pinned connection) is still sent right away.

- With `timeoutMS`, an operation whose deadline expired while waiting for the reply is no longer retried. The
  coroutine runtimes' timers can fire a little before the deadline, and a retryable read was then sent again.

- A snapshot session on a server older than MongoDB 5.0 fails before the command is sent, with a client error
  (*Snapshot reads require MongoDB 5.0 or later*), instead of the server's error.
- A `find` cursor with a `limit` asks the server in `getMore` for no more than what is left of the limit (`batchSize`),
  and stops once the limit is reached, like libmongoc.
- **AMPHP / Revolt: no background task ever ran.** `Revolt\EventLoop::queue()` takes a `Closure` only and the driver
  gave it a callable string: the call failed silently, so `minPoolSize` was never filled and every server check ran
  in the request that found it due instead of in the background. A runtime test now checks that background tasks run.
  Outside a Fiber (blocking code with Revolt or ReactPHP installed, their loop not running), the work is done right
  away instead of being queued to a loop that may never run.
- **Crash on an unacknowledged command.** `executeWriteCommand()` (and `executeCommand()`, `executeReadWriteCommand()`)
  and a `w: 0` write concern option got no reply and crashed PHP (segmentation fault) building the cursor; it now
  returns an empty cursor.

- **Crash on the second request of a PHP-FPM / Apache / `php -S` process.** The list of live clients was allocated in
  request memory but kept across requests. 1.0.0 is affected under every SAPI that serves more than one request per
  process; upgrading is recommended.
- **With a monitoring subscriber, an exception could vanish and the script stop silently with exit code 0.** When a
  client was freed while an exception was propagating (for example a local `Manager` going out of scope in a function
  that throws), the driver published the closing events to the subscribers, then cleared "the subscriber's" exception,
  which was the application's. Neither the `catch` block nor anything after it ran. Affects every subscriber, global or
  registered on the client. The pending exception is now set aside around every call the driver makes into PHP and
  restored afterwards.
- **Leaked connections when a subscriber references its Manager.** A subscriber that holds the Manager it is registered
  on (for example a service that registers itself) forms a reference cycle. The cycle collector could not see the
  Manager's subscribers, so such clients and their sockets stayed open until the end of the process. A long-running
  worker that creates clients this way eventually ran out of file descriptors.
- **Swoole / OpenSwoole: a client used before `Coroutine\run()` ran every coroutine one after the other inside it.** Its
  connections had been opened outside the scheduler. Connections and monitors are now only reused under the runtime
  that opened them.
- SDAM monitoring events (`SDAMSubscriber`):
  - a server marked unknown after an operation error (network error, "not primary", shutdown) now publishes
    `ServerChangedEvent` and `TopologyChangedEvent`; before, failovers seen by operations were invisible to
    subscribers;
  - server descriptions are compared on every field the specification lists (error, set name, hosts, election id …),
    not only on the server type;
  - one `TopologyChangedEvent` per server description change, the first one from an empty "Unknown" description;
    closing a client publishes `ServerClosedEvent` for every server and a last `TopologyChangedEvent` to "Unknown";
  - load-balanced clients now publish `TopologyOpeningEvent` and their topology changes;
  - the initial topology type is `Single` with `directConnection=true` and `ReplicaSetNoPrimary` with `replicaSet`.
- Monitoring connections use `connectTimeoutMS` as their socket timeout, as the specification requires. A server that
  hung during a check used to hold the check for as long as it hung.
- A network timeout while running an operation no longer marks the server unknown and clears its pool (only a timeout
  while opening a connection or monitoring does).
- After an operation error, the pool is cleared before the failed connection is checked back in.
- A `getMore` that fails with a server error now kills the server cursor right away. Before, the kill waited for the
  client's next command.
- **Sharded transactions:**
  - the `recoveryToken` a mongos returns is now sent with `commitTransaction` and `abortTransaction`. Without it, a
    commit retried on another mongos (after a network error, for example) could not find the transaction and failed,
    although the transaction might have committed;
  - an error labelled `TransientTransactionError`, or a commit error labelled `UnknownTransactionCommitResult`, now
    unpins the session from its mongos, so the retried transaction or commit can run on another mongos. Before, it
    stayed pinned to a mongos that might be down.
- Load-balanced mode: a connection error (for example `loadBalanced=true` against a server that is not behind a load
  balancer) is reported as is, instead of turning the topology to "Unknown" and failing with "No suitable server
  found". The message is the specification's: *driver attempted to initialize in load balancing mode, but the server
  does not support this mode*.
- **Load-balanced mode** now passes the whole load balancer specification test suite:
  - sessions are used from the first command (a load balancer is assumed to support them; MongoDB 5.0+);
  - a transaction is pinned to its connection by its first command, even when that command fails with a
    non-transient error. An abort, or a `TransientTransactionError`, releases the connection; a commit keeps it, so
    that it can be retried;
  - a cursor keeps its pinned connection after a `getMore` error until it is closed, and `killCursors` runs on that
    connection;
  - a network error or a state change error (for example `ShutdownInProgress`) clears only the connections of the
    failing service (`serviceId`). `ConnectionPoolClearedEvent` carries the `serviceId`, and errors from connections
    made before that clear are ignored;
  - an overload error (client backpressure) on a pinned cursor or transaction is retried on its connection;
  - `aggregate()` with `$out` / `$merge` keeps a secondary read preference before the first connection is made;
  - the wait queue timeout message gives the number of connections in use by cursors, by transactions and by other
    operations.
- `listCollections()` and `listIndexes()` send their `batchSize` option to the server (it was ignored).
- A `BulkWriteException` caused by a network error has the `ConnectionException` as its previous exception, like
  ext-mongodb.
- The exception of a `CommandFailedEvent` no longer keeps the arguments of the functions on its stack trace. A
  subscriber that stored failed events kept the objects passed to them alive, a cursor for example, which then held
  its connection.
- Retrying on a sharded cluster prefers another mongos than the one that failed (server selection
  "deprioritized servers").
- A retried `commitTransaction` keeps its write concern after an overload error and switches to `w: "majority"` only
  after other errors (transactions specification).
- **OpenSwoole: an operation could hang forever.** A wait with less than a millisecond left (the end of a `timeoutMS`
  budget, or a pool wait queue) asked OpenSwoole for a 0 ms timer, which it refuses: the coroutine then slept until the
  scheduler gave up ("all coroutines are asleep - deadlock"). Waits and socket timeouts now last at least 1 ms.
- Freeing a client, session or cursor after the coroutine scheduler has ended (at script shutdown, for example) no
  longer ends in a fatal error ("API must be called in the coroutine") when another coroutine was waiting for a pooled
  connection.
- `ClientEncryption` reports a write error or a write concern error of its key vault writes (`createDataKey()`,
  `deleteKey()`, `addKeyAltName()`, `rewrapManyDataKey()`...). Before, a write concern error was ignored.
- Errors from libmongocrypt while it reads collection information or key documents carry libmongocrypt's message
  instead of "libmongocrypt rejected a document".
- `AsyncMongo\BSON\Int64` supports comparison (`==`, `<`, ...), casts (`(int)`, `(float)`, `(bool)`) and the
  arithmetic and bitwise operators, like ext-mongodb 1.16+. An integer result is an `Int64`, a float result a float.

### Client-side encryption

- With libmongocrypt 1.13 or later (checked when the extension is built):
  - KMS requests are retried after network and HTTP errors, with a backoff (client-side encryption specification);
  - the `keyExpirationMS` option of `autoEncryption` and `ClientEncryption` sets how long data keys stay cached;
  - automatic encryption handles `$lookup` and client `bulkWrite` on collections of other databases.
- `phpinfo()` shows the libmongocrypt version, and the authentication mechanisms that are actually available.
- The Docker image uses libmongocrypt 1.21.3 and crypt_shared 8.2.2.

### Client-side operations timeout (`timeoutMS`)

- `timeoutMS` can be set on a `Database`, a `Collection` and a `GridFS\Bucket` (constructor options, `withOptions()`,
  `selectCollection()`, `selectGridFSBucket()`), and is inherited client → database → collection → operation.
  `timeoutMS: 0` on an operation turns a client-level timeout off for that operation.
- `startSession(['defaultTimeoutMS' => ...])`: the timeout of the operations run with that session.
- Retryable reads and writes are retried until `timeoutMS` expires, not only once.
- With `timeoutMS` set, the deprecated `maxTimeMS` and `wTimeoutMS` options are ignored: `maxTimeMS` is derived from
  what is left of `timeoutMS`, and the write concern does not carry a `wtimeout`.
- Cursors: `timeoutMode` (`cursorLifetime`, the default for non-tailable cursors, where the `getMore`s share the
  timeout of the cursor, or `iteration`, where each one gets the whole timeout). The invalid combinations raise an
  `InvalidArgumentException`: `timeoutMode` without `timeoutMS`, `cursorLifetime` on a tailable cursor, `iteration`
  with `$out` / `$merge`, `maxAwaitTimeMS` not below `timeoutMS`.
- A bulk write's batches share one deadline; `withTransaction()` runs its callback, commit and retries within one
  `timeoutMS` (which then replaces the 120 second retry limit; an operation in the callback cannot set its own).
  `Session::commitTransaction()` and `abortTransaction()` take a `timeoutMS` option.
- The `killCursors` sent when a cursor is closed gets a fresh `timeoutMS`. A cursor whose `getMore` timed out on the
  client side is killed when it is closed, as the server still has it; behind a load balancer, over a new connection
  (the pinned one may still receive the late `getMore` reply).
- A command is not sent when what is left of `timeoutMS` is below the server's minimum round trip time (of the last
  ten checks, once there are two); `maxTimeMS` is the remaining time minus that round trip time.
- The connection handshake gets at least `connectTimeoutMS`: a `socketTimeoutMS` below it is for commands only.
- Change streams honour `timeoutMS`, and no longer send `maxAwaitTimeMS: 1000` when none is given: the server's
  default wait applies, as in the official driver.
- `createIndex()` no longer puts `timeoutMS` into the index specification, and the write concern of
  `findOneAndDelete/Replace/Update()` goes through the driver like every other one (it was put into the command
  document as is, `wtimeout` included).

### Tests

- Benchmark (`bench/docker/run.sh`), rerun for this release on PHP 8.5, MongoDB 8.3, Node.js 24 with driver 7.10 and
  Java 25 with driver 5.17:
  - Every driver gets the same unmeasured warm-up, which also fills its connection pool. Before, only Java warmed up
    its concurrent paths.
  - The script counts the connections the server accepted during each run, and fails a run that did not reuse a pool.
  - Java's virtual and platform threads run in separate JVMs. Before, both ran in one JVM, and whichever ran second
    benefited from the JIT work of the first. Virtual threads run with `-Djdk.pollerMode=2`, which doubles their
    throughput on one core.
  - The concurrent rows run first, right after the warm-up, on their own collection.
  - The main table gives every client one CPU core, the same budget for every driver: PHP's async runtimes and
    Node.js run on one thread. The two-core table is in `bench/README.md`.
- The official unified spec tests (mongo-php-library's runner) now run against a three-node replica set **under every
  runtime**: blocking, Swoole, OpenSwoole, Swow, AMPHP and ReactPHP. Each test runs inside the runtime's scheduler.
- The runner is extended (`testsuite/unified/harness.patch`) with what the official PHP driver cannot run because it
  has no connection pool: CMAP and SDAM events, `waitForEvent`, `assertEventCount`, `assertNumberConnectionsCheckedOut`,
  threads, topology operations. This enables the server-discovery-and-monitoring and client-backpressure test
  directories and the pool, handshake-retry and backpressure tests the runner used to skip.
- The unified tests also run on a sharded cluster with two mongos and behind a load balancer (HAProxy), for every
  runtime, and with crypt_shared: the 418 client-side encryption tests (schema 1.25) and the write concern error tests
  of `ClientEncryption` run as well. The runner supports the test format up to schema 1.30 (`autoEncryptOpts`,
  `keyExpirationMS`, `csfle.minLibmongocryptVersion`, `accessToken`, `awaitMinPoolSizeMS`, `dsc`), and the client-side
  operations timeout (`timeoutMS`) test directory, which the stock runner does not run.
- The Docker health checks of the test servers stop once the servers are up. Each check ran `mongosh`, whose commands
  (an `aggregate` among them) used up the fail points of the tests running at that moment: the cause of the rare
  failures of fail point tests in CI.
- The test containers whose image runs an init step (`mongo-auth`, `krb-mongo`) restart when that step fails to stop
  its temporary `mongod`, a sporadic failure of the official image that aborted whole CI jobs.
- The unified spec tests also run against MongoDB 4.4, 5.0, 6.0, 7.0 and 9.0 (a replica set, under Swoole). The test
  servers' health checks work with the legacy `mongo` shell of the 4.4 image.
- CI also runs on Linux arm64 (Swoole and Swow), Swow on PHP 8.1, 8.3, 8.4 and 8.5, and OpenSwoole on PHP 8.2, 8.3 and 8.4
  (OpenSwoole 22.1 on PHP 8.2, the current release needs PHP 8.3). A weekly workflow soaks every runtime for an hour.
- `testsuite/soak.php`: 32 tasks run a mix of operations under one runtime for a while, and memory, open sockets and
  server cursors must not grow. CI runs it for 15 s under every runtime.
- `testsuite/fpm.php`: php-fpm workers behind a FastCGI client, with and without opcache and the tracing JIT, on PHP
  8.1, 8.3 and 8.5 in CI. `testsuite/srv.php`: the mongodb+srv spec tests against a replica set, a sharded cluster and
  a load balancer.
- Client-side encryption against the mock KMS servers of drivers-evergreen-tools (`docker/kms`: KMIP, TLS error
  endpoints, KMS fail points) in CI: the unified client-side-encryption tests and mongo-php-library's prose tests
  (`SWM_UNIFIED_TEST`), including those it marks incomplete for ext-mongodb (Decimal128 range, named KMS providers,
  compact). Only tests that need real AWS, Azure or GCP credentials skip.
- `testsuite/enterprise_auth.php`: MongoDB Enterprise with PLAIN through OpenLDAP, MONGODB-AWS through a mock STS
  that checks the SigV4 signature (URI, environment, ECS, EC2 IMDSv2 and web identity credentials, and their cache),
  and MONGODB-OIDC with a mock identity provider (callback, token cache, reauthentication, `ENVIRONMENT` test, k8s,
  azure, gcp), in blocking mode and inside Swoole (`docker/eauth`, a CI job).
- `testsuite/search.php`: Atlas Search and Vector Search against `mongodb/mongodb-atlas-local` (search index
  management, `$search`, `$searchMeta`, `$vectorSearch`, from Swoole coroutines too), with mongo-php-library's search
  index prose tests, in CI.
- Not run: `rediscover-quickly-after-step-down` expects the streaming server monitoring protocol, which this driver does
  not implement (see Limitations in the README).

## 1.0.0

The project is now **async-mongo**. It is no longer tied to Swoole: the same extension runs on every common PHP async runtime and in plain blocking PHP.

### Renamed (breaking)

| | 0.2.0 | 1.0.0 |
|---|---|---|
| Extension | `swoole_mongo` | `async_mongo` |
| Namespace | `SwooleMongo\` | `AsyncMongo\` |
| Composer / PIE package | `nguyenthuan2412/swoole-mongo` | `nguyenthuan2412/async-mongo` |
| INI settings | `swoole_mongo.*` | `async_mongo.*` |
| Configure flags | `--with-swoole-mongo-gssapi`, `--with-swoole-mongo-mongocrypt` | `--with-async-mongo-gssapi`, `--with-async-mongo-mongocrypt` |
| Version constant | `SWOOLE_MONGO_VERSION` | `ASYNC_MONGO_VERSION` |

To upgrade, replace `SwooleMongo\` with `AsyncMongo\` in your code, then rename the extension and the INI settings in `php.ini`.

### Async runtimes

- Socket I/O now yields to whichever runtime is running the code. The supported runtimes are:
  - Swoole and OpenSwoole coroutines;
  - Swow;
  - PHP Fibers on the Revolt event loop (AMPHP v3);
  - ReactPHP (`react/async`).
- Outside of all of these, the driver runs in plain blocking mode. The runtime is detected on every call. With both AMPHP and ReactPHP installed, the loop that started the current Fiber is used. To force one, set `async_mongo.runtime` (`auto`, `swoole`, `openswoole`, `swow`, `revolt`, `react`, `blocking`).
- On the event-loop runtimes (Revolt, ReactPHP), connecting and the TLS handshake are non-blocking. Background tasks (monitoring, parallel scans) run as loop tasks.
- The handshake reports the runtime to the server, e.g. `PHP 8.3 / revolt`.

### Specification conformance

The official MongoDB unified spec tests now run against async-mongo through the mongo-php-library test harness (`tools/run-unified.sh`). The covered groups are CRUD, transactions, sessions, retryable reads and writes, change streams, GridFS, command monitoring, read/write concern, versioned API and more. All 2,015 tests pass in both event-loop and blocking mode. Fixes made along the way:

**Sessions**
- Every acknowledged command now carries an implicit session. A cursor keeps its implicit session for `getMore` and `killCursors`.
- Sessions that saw a network error are discarded instead of being returned to the pool.
- In a snapshot session, every command sends `readConcern: snapshot`, and the server rejects unsupported operations (previously the driver rejected writes itself).

**Retryable writes**
- MongoDB 4.4+ decides with the `RetryableWriteError` label.
- If the retry fails at server selection, the original error is reported.
- `commitTransaction` and `abortTransaction` are always retried once.

**Write errors**
- `executeWriteCommand` and `executeReadWriteCommand` report a `writeConcernError` as a `CommandException`. This affects `findOneAndUpdate`, index and collection management, and `aggregate` with `$out`/`$merge`.
- `executeBulkWrite` reports server and network errors as a `BulkWriteException` with the partial `WriteResult` and the error labels, as ext-mongodb does. The new `WriteResult::getErrorReplies()` returns the server's error replies.

**Change streams**
- An empty first batch caches its `postBatchResumeToken`. Without a token, the stream resumes at the aggregate's `operationTime`.
- `rewind()` no longer sends a `getMore`.
- Consecutive errors each resume.
- On MongoDB 4.4+, only errors labelled `ResumableChangeStreamError` resume.

**Command monitoring**
- The started event is published after connection checkout and carries `serverConnectionId` and `serviceId`.
- Sensitive commands are redacted.
- A retried write concern error publishes a succeeded event.
- New global subscribers: `AsyncMongo\Driver\Monitoring\addSubscriber()` / `removeSubscriber()`.

**Other**
- The Stable API parameters are sent with `getMore` too.
- `runCommand` with an object command keeps empty and list-shaped embedded documents as BSON documents.
- Cursors are killed as soon as they are destroyed (as libmongoc does), not on the next command.
- GridFS queries files and chunks with `$eq`. `delete()` removes the file document and its chunks without a prior lookup.
- A `timeoutMS` that expires while reading a reply is always reported as an `ExecutionTimeoutException`.
- The BSON type interfaces (`ObjectIdInterface`, `UTCDateTimeInterface`, …) are implemented.
- `WriteConcern` has `isAcknowledged()` and handles the default and `majority` constructor forms.

### Reliability

- Fixed a 60-second stall on the first command after a connection had been idle (blocking mode).
- TLS certificate and host name verification now also applies:
  - to connections made through PHP's OpenSSL streams;
  - to KMS requests for client-side encryption.
- Connection and TLS failures no longer emit PHP warnings. The reason (e.g. `certificate verify failed`) is in the exception message.
- An exception pending in a destructor no longer breaks I/O on the event-loop runtimes.

### Packaging

- The PECL package is marked `stable` and lists OpenSwoole and Swow as optional dependencies.
- CI runs the suites:
  - on PHP 8.1–8.5;
  - under Swoole 5 and 6, OpenSwoole, Swow, AMPHP, ReactPHP and blocking mode;
  - with AddressSanitizer;
  - plus the official unified tests.
