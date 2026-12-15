# Benchmark: async-mongo on every PHP runtime vs Node.js vs Java

**English** · [Tiếng Việt](README.vi.md) · [Back to README](../README.md)

Two setups, the same workload:
1. **[All runtimes, Linux containers](#all-runtimes-linux-containers)** (latest): async-mongo under Swoole, OpenSwoole, Swow, AMPHP, ReactPHP and in blocking mode, the official Node.js driver and the official Java driver. Each runs in its own container on one Docker network, against one MongoDB container.
2. **[macOS host](#macos-host-swoole-and-amphp)**: async-mongo under Swoole and AMPHP, Node.js and Java running on the Mac, against MongoDB in Docker Desktop.

Every number is the **median of several rounds** (5 in containers, 3 on the macOS host). The order of the drivers rotates every round, and the server is flushed and left idle before each driver.

## All runtimes, Linux containers

async-mongo 1.1.0 under every runtime, the official Node.js driver and the official Java driver, on virtual threads and on platform threads. Median of **5 rounds** in ops/s (higher is better), with the slowest and fastest round underneath. **Read the ranges:** when two ranges overlap, the difference between the medians is not proven.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| insertOne, sequential | 4,177<br><sub>3.7k–4.5k</sub> | 3,964<br><sub>3.3k–4.7k</sub> | 4,119<br><sub>3.3k–4.7k</sub> | 3,862<br><sub>3.0k–4.4k</sub> | 3,453<br><sub>2.8k–4.7k</sub> | 4,352<br><sub>3.7k–4.7k</sub> | 3,419<br><sub>2.7k–4.1k</sub> | 3,867<br><sub>3.3k–4.1k</sub> | 4,047<br><sub>3.1k–4.2k</sub> |
| findOne without index, sequential | 3,016<br><sub>2.7k–3.3k</sub> | 2,964<br><sub>2.6k–3.2k</sub> | 3,044<br><sub>2.9k–3.1k</sub> | 3,006<br><sub>3.0k–3.1k</sub> | 2,989<br><sub>3.0k–3.1k</sub> | 3,085<br><sub>2.7k–3.2k</sub> | 2,795<br><sub>2.6k–2.8k</sub> | 2,830<br><sub>2.8k–2.9k</sub> | 2,968<br><sub>2.9k–3.0k</sub> |
| findOne with index, sequential | 14,675<br><sub>14.3k–14.7k</sub> | 14,666<br><sub>14.2k–15.0k</sub> | 14,638<br><sub>14.1k–15.3k</sub> | 14,333<br><sub>14.3k–14.6k</sub> | 14,599<br><sub>14.5k–15.0k</sub> | 15,083<br><sub>13.9k–15.3k</sub> | 10,016<br><sub>9.5k–10.3k</sub> | 10,895<br><sub>10.8k–11.1k</sub> | 14,686<br><sub>14.3k–14.9k</sub> |
| updateOne with index, sequential | 1,848<br><sub>1.7k–2.7k</sub> | 2,357<br><sub>1.6k–2.8k</sub> | 2,231<br><sub>1.8k–2.8k</sub> | 2,266<br><sub>1.3k–2.7k</sub> | 2,476<br><sub>2.2k–2.8k</sub> | 2,488<br><sub>2.1k–2.6k</sub> | 2,031<br><sub>1.9k–2.4k</sub> | 1,952<br><sub>1.3k–2.6k</sub> | 2,010<br><sub>1.9k–2.2k</sub> |
| find 100 docs → array | 5,417<br><sub>4.7k–5.6k</sub> | 5,419<br><sub>4.6k–5.5k</sub> | 5,474<br><sub>5.3k–5.5k</sub> | 5,430<br><sub>4.7k–5.5k</sub> | 5,391<br><sub>5.2k–5.4k</sub> | 5,646<br><sub>5.5k–5.7k</sub> | 3,498<br><sub>3.4k–3.5k</sub> | 5,281<br><sub>4.2k–5.5k</sub> | 6,030<br><sub>5.3k–6.4k</sub> |
| find + iterate 5000 docs | 186<br><sub>183–193</sub> | 191<br><sub>160–192</sub> | 195<br><sub>193–199</sub> | 195<br><sub>191–199</sub> | 200<br><sub>191–206</sub> | 201<br><sub>195–208</sub> | 63<br><sub>58–63</sub> | 286<br><sub>231–307</sub> | 287<br><sub>278–294</sub> |
| insertMany 1000 docs | 239<br><sub>225–245</sub> | 229<br><sub>202–241</sub> | 243<br><sub>226–246</sub> | 237<br><sub>231–243</sub> | 243<br><sub>217–288</sub> | 277<br><sub>232–288</sub> | 208<br><sub>207–212</sub> | 174<br><sub>129–185</sub> | 199<br><sub>171–205</sub> |
| aggregate `$match` + `$group` | 254<br><sub>252–258</sub> | 255<br><sub>249–262</sub> | 259<br><sub>251–261</sub> | 252<br><sub>249–258</sub> | 250<br><sub>239–257</sub> | 253<br><sub>252–258</sub> | 244<br><sub>228–247</sub> | 249<br><sub>244–252</sub> | 242<br><sub>234–251</sub> |
| findOne, 100 concurrent | 62,544<br><sub>62.2k–63.4k</sub> | 63,114<br><sub>61.7k–63.4k</sub> | 67,426<br><sub>66.6k–67.9k</sub> | 57,267<br><sub>56.1k–57.9k</sub> | 55,400<br><sub>53.7k–55.9k</sub> | 14,650<br><sub>14.4k–15.1k</sub> | 21,248<br><sub>20.6k–22.3k</sub> | 58,495<br><sub>54.7k–64.9k</sub> | **80,107**<br><sub>73.5k–84.1k</sub> |
| insertOne, 100 concurrent | 38,970<br><sub>28.6k–41.8k</sub> | 34,049<br><sub>30.8k–42.8k</sub> | 39,356<br><sub>26.3k–43.4k</sub> | 38,208<br><sub>29.5k–43.2k</sub> | 39,603<br><sub>36.5k–41.8k</sub> | 4,167<br><sub>3.9k–4.6k</sub> | 23,023<br><sub>22.1k–23.6k</sub> | 30,559<br><sub>26.2k–34.8k</sub> | 31,795<br><sub>28.6k–34.6k</sub> |

- "blocking" is async-mongo with no runtime (php-fpm style). Its "concurrent" rows run one operation at a time, as the baseline.
- **Java VT** runs the whole benchmark on virtual threads: the sequential rows in one virtual thread, the concurrent rows on a new virtual thread per task. **Java PT** runs on platform threads, with the concurrent rows on a fixed pool of 100. Each mode runs in its own JVM.
- **Every driver uses its connection pool** (`maxPoolSize=100`), filled before measuring. For every driver the server counted 107–108 connections over the whole run: the 100 of the pool plus the monitoring connections, for about 60,000 operations. Blocking mode used 8. `run.sh` fails a run that opens more than 110.
- Latency (p50 / p99) and every round are in [results-2026-12-v1.1/](results-2026-12-v1.1/).

### One client core each

PHP and Node.js run on one thread, while Java runs its threads, JIT and GC on every core it gets. The same benchmark with every client on **one core** (`CLIENT_CPUS=4`), median of 3 rounds:

| Workload | Swoole | Swow | AMPHP | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|
| insertOne, sequential | 4,106<br><sub>4.0k–4.5k</sub> | 4,524<br><sub>3.8k–4.6k</sub> | 4,141<br><sub>3.6k–4.4k</sub> | 3,558<br><sub>3.4k–3.9k</sub> | 3,581<br><sub>3.3k–4.1k</sub> | 3,304<br><sub>2.7k–3.6k</sub> |
| findOne without index, sequential | 2,941<br><sub>2.9k–3.0k</sub> | 2,969<br><sub>2.4k–3.0k</sub> | 2,940<br><sub>2.7k–3.1k</sub> | 2,726<br><sub>2.6k–2.8k</sub> | 2,765<br><sub>2.7k–2.9k</sub> | 2,730<br><sub>2.7k–2.8k</sub> |
| findOne with index, sequential | 14,348<br><sub>14.2k–14.4k</sub> | 14,207<br><sub>13.9k–14.7k</sub> | 14,059<br><sub>13.3k–14.5k</sub> | 9,413<br><sub>9.4k–9.5k</sub> | 12,923<br><sub>12.6k–13.1k</sub> | 14,353<br><sub>10.5k–14.6k</sub> |
| updateOne with index, sequential | 1,986<br><sub>985–2.4k</sub> | 2,360<br><sub>2.1k–2.6k</sub> | 2,385<br><sub>552–2.4k</sub> | 2,121<br><sub>2.1k–2.2k</sub> | 1,545<br><sub>1.4k–1.8k</sub> | 1,121<br><sub>973–2.0k</sub> |
| find 100 docs → array | 5,452<br><sub>3.5k–5.5k</sub> | 5,462<br><sub>5.4k–5.5k</sub> | 5,204<br><sub>4.9k–5.3k</sub> | 3,280<br><sub>3.3k–3.4k</sub> | 3,055<br><sub>2.9k–4.4k</sub> | 3,139<br><sub>2.4k–4.8k</sub> |
| find + iterate 5000 docs | 183<br><sub>141–184</sub> | 197<br><sub>178–198</sub> | 195<br><sub>190–195</sub> | 45<br><sub>43–45</sub> | 212<br><sub>190–277</sub> | 223<br><sub>78–247</sub> |
| insertMany 1000 docs | 198<br><sub>192–229</sub> | 218<br><sub>217–244</sub> | 211<br><sub>199–232</sub> | 169<br><sub>158–171</sub> | 127<br><sub>111–136</sub> | 99<br><sub>78–100</sub> |
| aggregate `$match` + `$group` | 244<br><sub>242–250</sub> | 252<br><sub>238–254</sub> | 241<br><sub>239–249</sub> | 236<br><sub>229–238</sub> | 229<br><sub>225–234</sub> | 222<br><sub>172–227</sub> |
| findOne, 100 concurrent | 62,148<br><sub>60.7k–62.2k</sub> | **66,639**<br><sub>63.9k–67.4k</sub> | 57,024<br><sub>51.1k–57.1k</sub> | 16,225<br><sub>16.0k–16.5k</sub> | 23,168<br><sub>19.5k–25.0k</sub> | 42,694<br><sub>40.6k–43.9k</sub> |
| insertOne, 100 concurrent | 39,421<br><sub>37.8k–40.8k</sub> | 38,981<br><sub>38.7k–40.5k</sub> | 38,632<br><sub>33.2k–38.8k</sub> | 19,562<br><sub>17.5k–21.0k</sub> | 27,605<br><sub>25.6k–31.1k</sub> | 28,682<br><sub>25.7k–33.8k</sub> |

Every round is in [results-2026-12-v1.1-1core/](results-2026-12-v1.1-1core/).

### What the numbers say

"Clearly" means the ranges do not overlap: every round of one driver beat every round of the other. "By median" means the medians differ but some rounds overlap.

- **Concurrent findOne, 100 at once:**
  - On 2 cores, Java on platform threads is clearly first, at 73.5k–84.1k.
  - Swow is next at 67.4k, clearly ahead of the other PHP runtimes. Then come Swoole and OpenSwoole at ~63k, AMPHP at 57k and ReactPHP at 55k.
  - Java on virtual threads gets 58.5k and Node.js 21.2k.
  - **On one core**, every PHP runtime (57k–67k) is clearly ahead of Java PT (42.7k), Java VT (23.2k) and Node.js (16.2k).
- **Concurrent insertOne, 100 at once:**
  - The PHP runtimes reach 34k–40k by median, ahead of Java by median (30.6k VT, 31.8k PT; the ranges overlap).
  - All of them are clearly ahead of Node.js (23.0k).
  - On one core, Swoole and Swow (37.8k–40.8k in every round) are clearly ahead of Java (25.6k–33.8k).
- **Sequential operations:**
  - The PHP runtimes are level with Java PT on findOne with index (14.3k–15.1k).
  - They are clearly ahead of Java VT (10.9k) and Node.js (10.0k).
  - Java is clearly first on find + iterate 5000 docs (286 against 186–201), and Java PT by median on find 100 docs.
  - async-mongo is first by median on insertMany.
  - Node.js is clearly last on both find rows.
  - The rows bound by the server (findOne without index, updateOne, aggregate) are level.
- **Java: platform threads are faster than virtual threads here.** On concurrent findOne, PT beat VT in every round (73.5k–84.1k against 54.7k–64.9k; on one core 40.6k–43.9k against 19.5k–25.0k). On sequential findOne with index, PT also won every round (14.3k–14.9k against 10.8k–11.1k). insertOne is level.
  - **Why:** a virtual thread that waits for a socket unmounts from its carrier thread and parks. The JDK's poller then wakes it, and it is scheduled again on a carrier. A platform thread just blocks in `read()`. A round trip here takes 50–70 µs, so that hand-off is a large share of each operation.
  - **What virtual threads are for:** they pay off when there are far more concurrent tasks than platform threads can afford (thousands), not at 100.
  - **Not pinning:** Java 25 no longer pins virtual threads in `synchronized` blocks (JEP 491).
  - **The previous benchmark** measured both modes in one JVM, one after the other, and found them level: whichever mode ran second ran on code the JIT had already compiled for the first. Each mode now gets its own JVM and the same warm-up.
- **CPU budget.** With 2 cores, Java uses both, while PHP and Node.js use one. In production, PHP and Node.js run one process per core. The one-core table compares the drivers per core.

### How it was measured

| | |
|---|---|
| Machine | Apple M4 (10 cores), 16 GB RAM; Docker Desktop Linux VM (aarch64, 8 CPUs, 7.7 GB) |
| Isolation | MongoDB pinned to cores 0–3, every client to cores 4–5, or core 4 for the one-core table (`--cpuset-cpus`); one driver at a time. The other containers on the VM kept running, mostly idle |
| MongoDB | 8.3.17 (`mongo:8`), single-node replica set, WiredTiger cache 0.25 GB, container limit 1 GB |
| async-mongo | 1.1.0 on PHP 8.5.13 (`php:8.5-cli`), OPcache + tracing JIT, array `typeMap` |
| Runtimes | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v24.24.0 + `mongodb` 7.10.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5.1 (Temurin) + `mongodb-driver-sync` 5.17.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch` |
| Procedure | The same unmeasured warm-up for every driver: 10,000 sequential insert+find, then 20,000 concurrent insertOne and 20,000 concurrent findOne by 100 workers, which also fills the pool. `fsync` + 5 s idle before every driver; driver order rotated every round |
| Checks | After each run the script counts the documents the run wrote and the connections the server accepted, and aborts on a mismatch |

Each PHP run loads only its own runtime extension (Swoole, OpenSwoole and Swow conflict) and sets `async_mongo.runtime` to it.

### Reproduce

```sh
ROUNDS=5 bench/docker/run.sh                                     # builds the images, starts MongoDB, prints the tables
CLIENT_CPUS=4 ROUNDS=3 DRIVERS="swoole swow amp node java javapt" bench/docker/run.sh   # one core each
docker rm -f amb-mongo && docker network rm amb-net             # clean up
```

`DRIVERS` runs a subset (`java` is virtual threads, `javapt` platform threads); `MONGO_CPUS` / `CLIENT_CPUS` set the cores, `MONGO_IMAGE` the server and `PHP_VERSION` the PHP image. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` and `BENCH_SETTLE` work as below.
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
