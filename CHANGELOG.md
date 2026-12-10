# Changelog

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

### Fixed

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

### Tests

- The official unified spec tests (mongo-php-library's runner) now run against a three-node replica set **under every
  runtime**: blocking, Swoole, OpenSwoole, Swow, AMPHP and ReactPHP. Each test runs inside the runtime's scheduler.
- The runner is extended (`testsuite/unified/harness.patch`) with what the official PHP driver cannot run because it
  has no connection pool: CMAP and SDAM events, `waitForEvent`, `assertEventCount`, `assertNumberConnectionsCheckedOut`,
  threads, topology operations. This enables the server-discovery-and-monitoring and client-backpressure test
  directories and the pool, handshake-retry and backpressure tests the runner used to skip.
- The Docker health checks of the test servers stop once the servers are up. Each check ran `mongosh`, whose commands
  (an `aggregate` among them) used up the fail points of the tests running at that moment: the cause of the rare
  failures of fail point tests in CI.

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
