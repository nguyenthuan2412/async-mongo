# Benchmark: async-mongo on every PHP runtime vs Node.js vs Java

**English** · [Tiếng Việt](README.vi.md) · [Back to README](../README.md)

Two setups, the same workload:
1. **[All runtimes, Linux containers](#all-runtimes-linux-containers)** (latest): async-mongo under Swoole, OpenSwoole, Swow, AMPHP, ReactPHP and in blocking mode, the official Node.js driver and the official Java driver. Each runs in its own container on one Docker network, against one MongoDB container.
2. **[macOS host](#macos-host-swoole-and-amphp)**: async-mongo under Swoole and AMPHP, Node.js and Java running on the Mac, against MongoDB in Docker Desktop.

Every number is the **median of several rounds** (5 in containers, 3 on the macOS host). The order of the drivers rotates every round, and the server is flushed and left idle before each driver.

## All runtimes, Linux containers

Median of **5 rounds** in ops/s (higher is better), with the slowest and fastest round underneath. **Read the ranges:** when two ranges overlap, the difference between the medians is not proven.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| insertOne, sequential | 1,593<br><sub>997–2.0k</sub> | 1,940<br><sub>1.5k–2.3k</sub> | 2,014<br><sub>1.0k–2.5k</sub> | 2,151<br><sub>1.1k–2.7k</sub> | 1,980<br><sub>1.7k–2.2k</sub> | 1,877<br><sub>1.1k–2.9k</sub> | 1,964<br><sub>1.9k–2.2k</sub> | 1,703<br><sub>1.5k–2.0k</sub> |  |
| findOne without index, sequential | 2,264<br><sub>2.2k–2.3k</sub> | 2,256<br><sub>2.2k–2.3k</sub> | 2,275<br><sub>2.1k–2.4k</sub> | 2,314<br><sub>1.9k–2.3k</sub> | 2,339<br><sub>2.1k–2.4k</sub> | 2,262<br><sub>2.1k–2.4k</sub> | 2,214<br><sub>2.0k–2.2k</sub> | 2,212<br><sub>2.1k–2.2k</sub> |  |
| findOne with index, sequential | 11,194<br><sub>10.6k–11.3k</sub> | 11,785<br><sub>10.5k–12.0k</sub> | 11,793<br><sub>11.4k–12.2k</sub> | 11,784<br><sub>8.2k–11.9k</sub> | 11,600<br><sub>9.2k–12.0k</sub> | 11,740<br><sub>10.8k–11.9k</sub> | 8,556<br><sub>8.3k–8.9k</sub> | 11,136<br><sub>9.1k–11.7k</sub> |  |
| updateOne with index, sequential | 677<br><sub>598–995</sub> | 627<br><sub>579–836</sub> | 786<br><sub>649–1.1k</sub> | 960<br><sub>568–1.3k</sub> | 1,008<br><sub>629–2.0k</sub> | 706<br><sub>619–1.9k</sub> | 778<br><sub>537–1.2k</sub> | 768<br><sub>657–1.4k</sub> |  |
| find 100 docs → array | 3,589<br><sub>2.2k–4.7k</sub> | 3,993<br><sub>3.5k–4.3k</sub> | 3,983<br><sub>3.6k–5.0k</sub> | 4,927<br><sub>3.7k–5.0k</sub> | 4,722<br><sub>3.5k–5.0k</sub> | 4,521<br><sub>3.8k–5.0k</sub> | 2,890<br><sub>2.2k–3.2k</sub> | 4,056<br><sub>2.7k–5.4k</sub> |  |
| find + iterate 5000 docs | 183<br><sub>65–187</sub> | 177<br><sub>147–189</sub> | 189<br><sub>174–194</sub> | 181<br><sub>164–185</sub> | 192<br><sub>166–196</sub> | 194<br><sub>182–196</sub> | 52<br><sub>48–53</sub> | 200<br><sub>185–250</sub> |  |
| insertMany 1000 docs | 171<br><sub>62–177</sub> | 172<br><sub>143–187</sub> | 176<br><sub>111–195</sub> | 174<br><sub>138–186</sub> | 181<br><sub>131–193</sub> | 164<br><sub>111–178</sub> | 120<br><sub>113–127</sub> | 100<br><sub>80–125</sub> |  |
| aggregate `$match` + `$group` | 124<br><sub>77–136</sub> | 130<br><sub>122–136</sub> | 133<br><sub>117–137</sub> | 132<br><sub>127–136</sub> | 135<br><sub>134–137</sub> | 124<br><sub>109–133</sub> | 131<br><sub>106–134</sub> | 122<br><sub>114–123</sub> |  |
| findOne, 100 concurrent | 57,562<br><sub>38.5k–59.1k</sub> | 53,017<br><sub>34.9k–59.5k</sub> | 67,508<br><sub>64.7k–70.1k</sub> | 51,372<br><sub>48.5k–51.6k</sub> | 46,481<br><sub>44.0k–48.9k</sub> | 11,166<br><sub>10.2k–12.1k</sub> | 13,684<br><sub>12.9k–15.1k</sub> | 54,081<br><sub>47.7k–70.6k</sub> | 63,624<br><sub>44.1k–75.9k</sub> |
| insertOne, 100 concurrent | 29,826<br><sub>14.0k–31.3k</sub> | 29,172<br><sub>20.1k–30.0k</sub> | 29,700<br><sub>24.0k–31.8k</sub> | 29,058<br><sub>21.1k–30.6k</sub> | 29,172<br><sub>27.0k–31.6k</sub> | 1,923<br><sub>1.6k–2.2k</sub> | 16,311<br><sub>15.0k–16.7k</sub> | 21,933<br><sub>18.2k–26.2k</sub> | 22,625<br><sub>19.1k–24.7k</sub> |

- "blocking" is async-mongo with no runtime (php-fpm style). Its "concurrent" rows run one operation at a time, as the baseline.
- Java VT / PT: the concurrent rows on virtual threads / on a pool of 100 platform threads.
- Latency (p50 / p99) and every round are in [results-2026-12-runtimes/](results-2026-12-runtimes/).

### What the numbers say

"Clearly" means the ranges do not overlap: every round of one driver beat every round of the other. "By median" means the medians differ but some rounds overlap.

- **Concurrent operations: async-mongo is far ahead of Node.js.**
  - findOne with 100 concurrent operations: 46k–68k ops/s on the five runtimes, 13.7k for Node.js (3.4–4.9×) and 11.2k for blocking mode.
  - findOne is clearly ahead on every runtime.
  - insertOne with 100 concurrent operations: about 29k–30k on every runtime, 16.3k for Node.js (1.8×) and 1.9k for blocking mode. Clearly ahead apart from one slow Swoole round.
- **Against Java: level on findOne, ahead on insertOne.** Java's concurrent rows vary a lot (findOne 44k–76k), and its range covers the PHP runtimes. On insertOne the PHP medians are 1.3× Java's, but some rounds overlap.
- **Among the runtimes:**
  - insertOne: all five are level.
  - findOne: Swow is clearly first (65k–70k in every round, while no other runtime passed 60k). The other four have medians of 46k–58k (Swoole, OpenSwoole, AMPHP, ReactPHP from high to low), but their ranges overlap, so that order is not proven.
  - AMPHP and ReactPHP ran on their default `stream_select()` loops. The `ev` / `uv` extensions give them faster loops (not measured here).
- **Sequential operations: level with Java, ahead of Node.js.**
  - The runtimes, blocking mode and Java are level on every sequential row. The runtime adds nothing measurable per operation.
  - Node.js is clearly behind on find + iterate 5000 docs (48–53 in every round, at least 65 for everyone else).
  - By median, Node.js is also behind on findOne with index (8.6k vs ~11.5k) and find 100 docs (2.9k vs 3.6k–4.9k).
  - insertMany by median: async-mongo 164–181, Node.js 120, Java 100.
  - Rows bound by the server (findOne without index, updateOne, aggregate) are level for everyone.
- **Java: virtual threads vs platform threads are level.** On findOne, the mode measured second was faster in every round, whichever it was. Two full warm-up passes of each mode did not remove that, so the order is alternated every round and no difference is claimed.
- **CPU budget.** Every client had the same 2 cores. PHP and Node.js run on one thread and use one of them; Java uses both. In production, PHP and Node.js run one process per core. With a single core each, Java's concurrent numbers would drop, the others would not.

### How it was measured

| | |
|---|---|
| Machine | Apple M4 (10 cores), 16 GB RAM; Docker Desktop Linux VM (aarch64, 8 CPUs, 7.7 GB) |
| Isolation | MongoDB pinned to cores 0–3, every client to cores 4–5 (`--cpuset-cpus`); one driver at a time; the busiest other container on the VM was paused during the runs |
| MongoDB | 7.0.50 (`mongo:7`), single-node replica set, WiredTiger cache 0.25 GB, container limit 1 GB |
| async-mongo | 1.0.0 on PHP 8.3.37 (`php:8.3-cli`), OPcache + tracing JIT, array `typeMap` |
| Runtimes | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v22.23.5 + `mongodb` 6.22.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5 (Temurin) + `mongodb-driver-sync` 5.15.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch` |
| Procedure | 10,000 insert+find warm-up operations per run (Java adds 2 unmeasured concurrent passes per mode); `fsync` + 5 s idle before every driver; driver order rotated every round; 5 rounds |
| Checks | After each run the script counts the documents the run wrote and aborts on a mismatch |

Each PHP run loads only its own runtime extension (Swoole, OpenSwoole and Swow conflict) and sets `async_mongo.runtime` to it.

### Reproduce

```sh
ROUNDS=5 bench/docker/run.sh    # builds the images, starts MongoDB, prints the tables
docker rm -f amb-mongo && docker network rm amb-net    # clean up
```

`DRIVERS="swoole amp node"` runs a subset; `MONGO_CPUS` / `CLIENT_CPUS` set the cores. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` and `BENCH_SETTLE` work as below.
Stop other busy containers first: on a shared machine they are the largest source of noise.

## macOS host: Swoole and AMPHP

async-mongo under Swoole and AMPHP, Node.js and Java run on the Mac; MongoDB runs in Docker Desktop, so every operation crosses the VM boundary (~0.3–1.1 ms round trip).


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

### What the numbers say (macOS host)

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
- **Java: virtual threads vs platform threads.** This run measured virtual threads at 36% below a 100-thread pool for findOne (11.8k vs 18.4k ops/s). That figure is **not reliable**: the virtual threads always ran first, so the platform threads ran on code the JIT had warmed meanwhile. With the order alternated (container run above), the two are level.

#### Why sequential operations look the same here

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

### Environment (macOS host)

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

### Reproduce (macOS host)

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
- `bench.php` takes `BENCH_RUNTIME=swoole|openswoole|swow|amp|react|blocking`.
- `docker/run.sh` and `docker/*.Dockerfile` run the Linux container comparison.
- `settle.php` flushes the server and waits between drivers.
- `median.php` merges the rounds, and `compare.php` prints the table.
