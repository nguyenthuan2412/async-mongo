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

### Fixed

- **Crash on the second request of a PHP-FPM / Apache / `php -S` process.** The list of live clients was allocated in
  request memory but kept across requests. 1.0.0 is affected under every SAPI that serves more than one request per
  process; upgrading is recommended.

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
