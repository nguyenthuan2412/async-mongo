# Benchmark: async-mongo (Swoole, AMPHP) vs Node.js vs Java

**English** · [Tiếng Việt](README.vi.md) · [Back to README](../README.md)

The same workload was run against the same MongoDB server with async-mongo under two runtimes (Swoole coroutines and AMPHP v3 on PHP Fibers), the official Node.js driver and the official Java driver, each tuned for speed.
Every number below is the **median of 3 rounds**. The order of the drivers rotates every round, and the server is flushed and left idle before each driver.

## Results

Operations per second (higher is better; the best of each row is **bold**):

| Workload | async-mongo (Swoole) | async-mongo (AMPHP) | Node.js | Java (virtual threads) | Java (platform threads) |
|---|---:|---:|---:|---:|---:|
| insertOne, sequential | 964 | **986** | 812 | 762 | |
| findOne without index, sequential | 1,018 | **1,021** | 842 | 811 | |
| findOne with index, sequential | **2,294** | 2,102 | 1,721 | 2,122 | |
| updateOne with index, sequential | **741** | 708 | 702 | 732 | |
| find 100 docs → array | **1,653** | 1,161 | 973 | 1,550 | |
| find + iterate 5000 docs | 50 | 55 | 41 | **73** | |
| insertMany 1000 docs | 80 | **88** | 65 | 55 | |
| aggregate `$match` + `$group` | 79 | **84** | 69 | 64 | |
| findOne, 100 concurrent | 21,928 | **24,175** | 14,888 | 11,799 | 18,433 |
| insertOne, 100 concurrent | 10,287 | **10,572** | 9,151 | 9,162 | 10,321 |

Latency in milliseconds (p50 / p99, lower is better):

| Workload | async-mongo (Swoole) | async-mongo (AMPHP) | Node.js | Java (virtual threads) |
|---|---:|---:|---:|---:|
| insertOne, sequential | 0.86 / 4.95 | 0.83 / 5.05 | 0.97 / 5.34 | 1.06 / 5.66 |
| findOne with index, sequential | 0.33 / 1.70 | 0.37 / 1.69 | 0.44 / 1.91 | 0.37 / 1.69 |
| find 100 docs → array | 0.55 / 1.90 | 0.78 / 3.23 | 0.96 / 2.25 | 0.51 / 2.54 |
| find + iterate 5000 docs | 18.4 / 31.3 | 14.8 / 28.7 | 22.8 / 46.6 | 13.4 / 24.2 |
| insertMany 1000 docs | 12.1 / 19.9 | 11.3 / 14.1 | 15.2 / 21.8 | 18.2 / 25.6 |
| findOne, 100 concurrent | 3.55 / 17.7 | 3.37 / 17.6 | 5.88 / 22.8 | 6.52 / 38.1 |
| insertOne, 100 concurrent | 8.94 / 21.9 | 8.91 / 20.8 | 10.0 / 27.4 | 10.1 / 25.1 |

The raw data (every row, p50 and p99) is in [results-2026-12/](results-2026-12/). The previous run (0.2.0, Swoole only) is in [results-2026-11/](results-2026-11/).

## What the numbers say

- **Concurrency: async-mongo is fastest on reads, and ahead on writes.**
  - findOne with 100 concurrent operations: 24.2k ops/s under AMPHP and 21.9k under Swoole. That is 1.5–1.6× Node.js, about 2× Java on virtual threads and 1.2–1.3× Java on platform threads, with the lowest p99.
  - insertOne with 100 concurrent operations is close to a tie. The server's write path is the limit here:
    - AMPHP leads Node.js and Java by 2–15%;
    - Swoole is level with Java on platform threads (10.29k vs 10.32k).
  - Switching to the next task costs almost nothing, because the I/O wait is in C. There is no promise per operation and no thread to park or unpark.
- **Bulk document work (BSON encode/decode): mostly async-mongo, with one row for Java.**
  - insertMany: 1.35× Node.js and 1.6× Java.
  - find 100 docs: async-mongo under Swoole is 1.7× Node.js and 7% ahead of Java.
  - find + iterate 5000 docs: **Java is fastest** in this run, 1.3× async-mongo (AMPHP), which is in turn 1.3× Node.js. Java's result for this row varies a lot between runs: 43 ops/s in the previous run against 73 here.
- **Single sequential operations: practically a tie.** The network round trip (~0.3–1.1 ms through Docker Desktop) dominates. async-mongo has the best number in all 4 sequential rows, by 1–21%.
- **Swoole or AMPHP: the same driver core, similar speed.**
  - AMPHP is ahead on several rows, including findOne with 100 concurrent operations.
  - Swoole is clearly ahead on "find 100 docs" (1.4×): every query there is short, and a Fiber switch plus a Revolt loop turn per wait costs more than a Swoole coroutine switch.
  - Choose the runtime for your application, not for the driver.
- **Java: virtual threads vs platform threads.** Virtual threads were 36% *slower* than a 100-thread pool for findOne (11.8k vs 18.4k ops/s), and about 11% slower for insertOne. With a connection pool of 100, virtual threads add scheduling around blocking socket I/O and do not remove the round trip.

### Why sequential operations look the same

Measured on its own, the client-side work of async-mongo is **5–18 µs per operation**.
- The C driver accounts for 5–7 µs: building and encoding the command, writing to the socket, reading and decoding the reply.
- The embedded PHP library adds about 11 µs on top for `insertOne`.

Everything else is time spent waiting for MongoDB. A faster driver cannot make a single sequential operation much faster; running operations concurrently can.

An earlier version of this benchmark always ran PHP right after Java. The server was still flushing Java's writes, so PHP's first workload (insertOne) looked about 20% slower.
The script now rotates the order every round, and flushes (`fsync`) and idles the server before each driver.

These are results from one machine, a laptop talking to a Docker container.
- Absolute numbers are higher on Linux servers with real networking.
- Sequential rows vary by about ±15% between runs.
- Run the benchmark on your own hardware before drawing conclusions (see below).

## Environment

| | |
|---|---|
| Machine | Apple M4 (10 cores), 16 GB RAM, macOS |
| MongoDB | 7.0.50, single-node replica set in Docker Desktop (`mongo:7`), port 27300 |
| async-mongo | 1.0.0 on PHP 8.3.30, with Swoole 5.1.7 and with AMPHP 3.1.3 (Revolt 1.1.0, `StreamSelectDriver`) |
| Node.js | v22.14.0 + `mongodb` 6.22.0 (official driver, latest major) |
| Java | OpenJDK 26.0.1 + `mongodb-driver-sync` 5.15.0 (official, latest) |

## Settings: each driver at its fastest

| Driver | Settings |
|---|---|
| async-mongo | Same script for both runtimes (`BENCH_RUNTIME=swoole` / `amp`); OPcache enabled with the tracing JIT (`opcache.jit=tracing`, 128 MB buffer); `typeMap` returns plain PHP arrays (the cheapest representation) |
| Node.js | `NODE_ENV=production`; `enableUtf8Validation: false` (its fastest setting; async-mongo always validates UTF-8 on decode, with an ASCII fast path, so this setting favours Node) |
| Java | Fixed 2 GB heap (`-Xms2g -Xmx2g`), `-XX:+UseParallelGC` (throughput collector), `-XX:+AlwaysPreTouch`; concurrency on `Executors.newVirtualThreadPerTaskExecutor()`, plus a run on a 100 platform thread pool |
| All | `maxPoolSize=100`, no compression, same 250-byte documents, 2000 insert+find warm-up operations before measuring (warms the JIT of Node, Java and PHP), same order of workloads, `fsync` + 5 s idle before each driver, driver order rotated every round |

Workloads (5000 operations for each sequential row):

| Workload | What it does |
|---|---|
| insertOne, sequential | 5000 single inserts, one after another |
| findOne without / with index | 5000 lookups by an `i` field, first without, then with an index |
| updateOne with index | 5000 `$inc` updates by `i` |
| find 100 docs → array | 500 queries returning 100 documents each, collected into an array |
| find + iterate 5000 docs | 20 full scans of 5000 documents, iterating the cursor |
| insertMany 1000 docs | 20 batches of 1000 documents |
| aggregate | 200 runs of `$match` + `$group` with `$sum` / `$avg` |
| concurrent | 20 000 findOne or insertOne calls by 100 coroutines, promises or threads |

## Reproduce

```sh
# 1. MongoDB
docker run -d --name swmbench -p 127.0.0.1:27300:27300 mongo:7 mongod --replSet rb --bind_ip_all --port 27300
docker exec swmbench mongosh --port 27300 --eval "rs.initiate({_id:'rb',members:[{_id:0,host:'127.0.0.1:27300'}]})"

# 2. async-mongo (Swoole and AMPHP), Node.js and Java: 3 rounds, median, comparison table
export BENCH_URI='mongodb://127.0.0.1:27300/?replicaSet=rb'
ROUNDS=3 ./run.sh
```

`run.sh` installs the Node, Java and AMPHP dependencies the first time (`npm install`, `mvn package`, `composer install`). It needs PHP with Swoole, Composer, Node.js 18+, JDK 21+ and Maven.

| Variable | Default | Meaning |
|---|---|---|
| `BENCH_URI` | `mongodb://127.0.0.1:27119/?replicaSet=rs0` | Server to test |
| `BENCH_N` | 5000 | Operations per sequential workload (×4 for the concurrent ones) |
| `BENCH_CONC` | 100 | Concurrency and `maxPoolSize` |
| `BENCH_WARMUP` | 2000 | Warm-up operations |
| `ROUNDS` | 3 | Rounds (the median is reported) |
| `BENCH_SETTLE` | 5 | Seconds of idle time before each driver |
| `JAVA` | `java` | Path of the `java` binary |
| `ASYNC_MONGO_SO` | `../modules/async_mongo.so` | Extension to load |

Files:
- `bench.php` (async-mongo), `node/bench.mjs` and `java/src/main/java/Bench.java` run the benchmarks.
- `settle.php` flushes the server and waits between drivers.
- `median.php` merges the rounds, and `compare.php` prints the table.
