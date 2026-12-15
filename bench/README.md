# Benchmark: async-mongo on every PHP runtime vs Node.js vs Java

**English** · [Tiếng Việt](README.vi.md) · [Back to README](../README.md)

Two setups, the same workload:
1. **[All runtimes, Linux containers](#all-runtimes-linux-containers)** (latest): async-mongo under Swoole, OpenSwoole, Swow, AMPHP, ReactPHP and in blocking mode, the official Node.js driver and the official Java driver. Each runs in its own container on one Docker network, against one MongoDB container.
2. **[macOS host](#macos-host-swoole-and-amphp)**: async-mongo under Swoole and AMPHP, Node.js and Java running on the Mac, against MongoDB in Docker Desktop.

Every number is the **median of several rounds** (5 in containers, 3 on the macOS host). The order of the drivers rotates every round, and the server is flushed and left idle before each driver.

## All runtimes, Linux containers

async-mongo 1.1.0 under every runtime, the official Node.js driver and the official Java driver on virtual threads and on platform threads. **Every client gets one CPU core**: PHP's async runtimes and Node.js run on one thread, and in production run one process per core, so one core each compares the drivers on the same CPU budget. The [two-core table](#two-client-cores) is further down.

Median of **5 rounds** in ops/s (higher is better), with the slowest and fastest round underneath. **Read the ranges:** when two ranges overlap, the difference between the medians is not proven.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 concurrent | 62,813<br><sub>61.9k–64.0k</sub> | 62,770<br><sub>61.3k–63.3k</sub> | **67,904**<br><sub>67.3k–68.8k</sub> | 58,078<br><sub>55.7k–59.4k</sub> | 53,853<br><sub>51.4k–55.5k</sub> | 14,898<br><sub>14.6k–15.1k</sub> | 18,022<br><sub>17.5k–18.7k</sub> | 23,094<br><sub>20.7k–24.9k</sub> | 37,738<br><sub>36.5k–40.4k</sub> |
| insertOne, 100 concurrent | 44,838<br><sub>43.3k–46.4k</sub> | 44,079<br><sub>37.0k–48.7k</sub> | 45,754<br><sub>45.2k–48.5k</sub> | 43,658<br><sub>40.9k–47.8k</sub> | 43,413<br><sub>41.2k–45.0k</sub> | 4,804<br><sub>4.5k–5.2k</sub> | 21,839<br><sub>21.5k–22.2k</sub> | 26,874<br><sub>25.6k–29.6k</sub> | 31,247<br><sub>29.7k–33.7k</sub> |
| insertOne, sequential | 4,716<br><sub>4.4k–5.2k</sub> | 4,807<br><sub>4.6k–5.2k</sub> | 4,841<br><sub>4.5k–5.2k</sub> | 4,676<br><sub>4.5k–4.7k</sub> | 4,739<br><sub>4.4k–5.2k</sub> | 4,871<br><sub>4.7k–5.0k</sub> | 4,008<br><sub>3.7k–4.2k</sub> | 3,733<br><sub>3.5k–4.4k</sub> | 3,886<br><sub>3.7k–4.3k</sub> |
| findOne without index, sequential | 3,071<br><sub>3.0k–3.1k</sub> | 3,069<br><sub>3.0k–3.1k</sub> | 3,080<br><sub>3.0k–3.1k</sub> | 3,017<br><sub>3.0k–3.1k</sub> | 3,055<br><sub>3.0k–3.1k</sub> | 3,117<br><sub>3.1k–3.2k</sub> | 2,844<br><sub>2.8k–2.9k</sub> | 2,948<br><sub>2.8k–3.0k</sub> | 2,883<br><sub>2.8k–2.9k</sub> |
| findOne with index, sequential | 14,724<br><sub>14.3k–15.7k</sub> | 14,590<br><sub>14.3k–15.1k</sub> | 14,921<br><sub>14.9k–15.3k</sub> | 14,373<br><sub>14.1k–14.6k</sub> | 14,783<br><sub>13.4k–16.3k</sub> | 15,144<br><sub>14.7k–15.3k</sub> | 9,883<br><sub>9.7k–10.2k</sub> | 13,120<br><sub>11.9k–13.2k</sub> | 14,538<br><sub>14.0k–14.9k</sub> |
| updateOne with index, sequential | 1,993<br><sub>1.8k–2.3k</sub> | 2,198<br><sub>1.9k–2.8k</sub> | 2,520<br><sub>1.6k–3.0k</sub> | 2,383<br><sub>1.8k–2.9k</sub> | 2,532<br><sub>2.1k–2.9k</sub> | 2,412<br><sub>1.8k–3.1k</sub> | 2,141<br><sub>1.6k–2.3k</sub> | 1,932<br><sub>1.6k–2.2k</sub> | 1,999<br><sub>1.8k–2.2k</sub> |
| find 100 docs → array | 5,349<br><sub>5.0k–5.4k</sub> | 5,427<br><sub>5.2k–5.5k</sub> | 5,343<br><sub>5.3k–5.4k</sub> | 5,406<br><sub>5.3k–5.4k</sub> | 5,294<br><sub>4.8k–5.5k</sub> | 5,537<br><sub>5.0k–5.7k</sub> | 3,388<br><sub>3.1k–3.4k</sub> | 3,969<br><sub>3.4k–4.6k</sub> | 4,764<br><sub>3.5k–5.3k</sub> |
| find + iterate 5000 docs | 188<br><sub>180–194</sub> | 190<br><sub>163–196</sub> | 190<br><sub>172–196</sub> | 190<br><sub>180–191</sub> | 200<br><sub>180–201</sub> | 192<br><sub>173–196</sub> | 47<br><sub>45–49</sub> | 269<br><sub>241–293</sub> | 267<br><sub>177–302</sub> |
| insertMany 1000 docs | 283<br><sub>239–299</sub> | 235<br><sub>224–294</sub> | 286<br><sub>238–303</sub> | 274<br><sub>245–304</sub> | 260<br><sub>248–271</sub> | 253<br><sub>249–285</sub> | 181<br><sub>167–189</sub> | 186<br><sub>180–242</sub> | 150<br><sub>139–209</sub> |
| aggregate `$match` + `$group` | 255<br><sub>254–256</sub> | 254<br><sub>250–259</sub> | 255<br><sub>251–260</sub> | 256<br><sub>248–260</sub> | 250<br><sub>239–256</sub> | 256<br><sub>255–263</sub> | 243<br><sub>241–244</sub> | 242<br><sub>239–250</sub> | 230<br><sub>218–240</sub> |

- "blocking" is async-mongo with no runtime (php-fpm style). Its "concurrent" rows run one operation at a time, as the baseline.
- **Java VT** runs the whole benchmark on virtual threads: the sequential rows in one virtual thread, the concurrent rows on a new virtual thread per task. It runs with `-Djdk.pollerMode=2`, its fastest setting (see below). **Java PT** runs on platform threads, with the concurrent rows on a fixed pool of 100. Each mode runs in its own JVM.
- **Every driver uses its connection pool** (`maxPoolSize=100`), filled before measuring. For every driver the server counted 108–109 connections over the whole run: the 100 of the pool plus the monitoring connections, for about 60,000 operations. Blocking mode used 9. `run.sh` fails a run that opens more than 110.
- The concurrent rows run first, right after the warm-up, on their own collection (seeded with 5,000 documents).
- Latency (p50 / p99) and every round are in [results-2026-12-v1.1-1core/](results-2026-12-v1.1-1core/).

### What the numbers say

"Clearly" means the ranges do not overlap: every round of one driver beat every round of the other. "By median" means the medians differ but some rounds overlap.

- **Concurrent findOne, 100 at once:**
  - Every PHP runtime (53.9k–67.9k) is clearly ahead of Java on platform threads (37.7k), Java on virtual threads (23.1k) and Node.js (18.0k).
  - That is 1.4–1.8× Java PT and 3.0–3.8× Node.js.
  - Swow is clearly first among the runtimes (67.3k–68.8k in every round).
- **Concurrent insertOne, 100 at once:**
  - Every PHP runtime (43.4k–45.8k) is clearly ahead of Java PT (31.2k), Java VT (26.9k) and Node.js (21.8k).
  - That is about 1.4× Java PT and 2× Node.js.
- **Sequential operations:**
  - insertOne: async-mongo at 4.7k–4.8k, Node.js at 4.0k, Java at 3.7k–3.9k.
  - findOne with index: async-mongo and Java PT are level (14.4k–14.9k and 14.5k). Java VT is at 13.1k, and Node.js is clearly behind at 9.9k.
  - find 100 docs: async-mongo at 5.3k–5.4k, ahead of Java PT (4.8k) by median and clearly ahead of Java VT (4.0k) and Node.js (3.4k).
  - Java leads on find + iterate 5000 docs (267–269 against 188–200). Java VT is clearly ahead; Java PT is ahead by median.
  - insertMany: async-mongo at 235–286, clearly ahead of Node.js (181) and ahead of Java (150–186) by median.
  - Node.js is clearly last on both find rows.
  - The rows bound by the server (findOne without index, updateOne, aggregate) are level.
- **Java's virtual threads:**
  - **Poller mode.** By default the JDK runs its socket pollers on separate platform threads, so every socket wait hands off between a poller thread and the carrier thread. On one core that halves the concurrent throughput of virtual threads. With `-Djdk.pollerMode=2`, the pollers are virtual threads on the carriers. That is the setting used here; it makes no difference on two cores.
  - **Large messages.** In a JVM that has sent or received one large message, the concurrent throughput of virtual threads on one core drops from about 48k to about 24k findOne/s and stays there. That large message can be a 5,000-document `insertMany` or a 1,000-document batch. Platform threads are not affected.
    - We ruled out the GC (the same young collections in both modes), pinning (JFR records no `VirtualThreadPinned` event) and the NIO temporary buffer cache (`-Djdk.nio.maxCachedBufferSize` changes nothing). We did not find the cause.
    - A real application sends large messages, so the table shows that steady state.
    - The best case we measured for virtual threads, before any large message, is 48k–50k findOne/s on one core. That is still below every PHP runtime.
  - **The previous benchmark** measured both modes in one JVM, one after the other: whichever mode ran second ran on code the JIT had already compiled for the first. Each mode now gets its own JVM and the same warm-up.

### Two client cores

The same benchmark with every client on **two cores** (`CLIENT_CPUS=4-5`). PHP and Node.js still run on one thread and use one of them, while Java runs its threads, JIT and GC on both, so this table is not a comparison on the same CPU budget. Median of 5 rounds:

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 concurrent | 62,828<br><sub>61.8k–63.4k</sub> | 63,044<br><sub>62.8k–63.3k</sub> | 66,893<br><sub>66.6k–69.0k</sub> | 56,788<br><sub>55.4k–58.4k</sub> | 54,176<br><sub>53.3k–55.1k</sub> | 15,033<br><sub>14.9k–15.1k</sub> | 21,396<br><sub>20.8k–22.2k</sub> | 45,027<br><sub>40.5k–53.8k</sub> | 64,902<br><sub>61.8k–69.5k</sub> |
| insertOne, 100 concurrent | 45,256<br><sub>43.1k–48.0k</sub> | 46,244<br><sub>43.2k–48.1k</sub> | 46,241<br><sub>43.8k–46.7k</sub> | 43,876<br><sub>34.4k–46.1k</sub> | 43,113<br><sub>37.3k–44.6k</sub> | 5,043<br><sub>4.5k–5.4k</sub> | 23,597<br><sub>22.6k–24.2k</sub> | 34,166<br><sub>31.7k–35.3k</sub> | 33,364<br><sub>31.8k–34.2k</sub> |
| insertOne, sequential | 5,162<br><sub>4.8k–5.3k</sub> | 5,077<br><sub>5.0k–5.3k</sub> | 5,314<br><sub>5.2k–5.3k</sub> | 5,164<br><sub>4.8k–5.2k</sub> | 5,163<br><sub>5.1k–5.4k</sub> | 4,966<br><sub>4.6k–5.4k</sub> | 4,460<br><sub>4.3k–4.5k</sub> | 4,390<br><sub>4.1k–4.6k</sub> | 4,659<br><sub>4.6k–4.8k</sub> |
| findOne without index, sequential | 3,063<br><sub>2.9k–3.1k</sub> | 3,061<br><sub>3.0k–3.1k</sub> | 3,042<br><sub>2.9k–3.1k</sub> | 3,047<br><sub>3.0k–3.1k</sub> | 3,052<br><sub>3.0k–3.1k</sub> | 3,113<br><sub>3.0k–3.2k</sub> | 2,836<br><sub>2.7k–2.9k</sub> | 2,891<br><sub>2.8k–2.9k</sub> | 3,023<br><sub>2.8k–3.1k</sub> |
| findOne with index, sequential | 14,612<br><sub>14.2k–14.8k</sub> | 14,345<br><sub>14.0k–14.7k</sub> | 14,661<br><sub>14.3k–15.1k</sub> | 14,657<br><sub>14.2k–14.9k</sub> | 14,698<br><sub>13.7k–14.8k</sub> | 14,882<br><sub>14.1k–15.1k</sub> | 9,917<br><sub>9.8k–10.1k</sub> | 10,985<br><sub>10.9k–11.2k</sub> | 14,613<br><sub>14.3k–15.0k</sub> |
| updateOne with index, sequential | 2,431<br><sub>2.2k–3.1k</sub> | 2,229<br><sub>2.2k–2.8k</sub> | 2,597<br><sub>2.4k–3.1k</sub> | 2,625<br><sub>2.1k–2.7k</sub> | 2,862<br><sub>2.0k–3.1k</sub> | 2,405<br><sub>2.3k–2.8k</sub> | 2,350<br><sub>1.5k–2.6k</sub> | 2,395<br><sub>2.2k–2.5k</sub> | 2,373<br><sub>2.0k–2.6k</sub> |
| find 100 docs → array | 5,408<br><sub>5.3k–5.4k</sub> | 5,319<br><sub>5.2k–5.4k</sub> | 5,282<br><sub>5.1k–5.5k</sub> | 5,349<br><sub>4.5k–5.4k</sub> | 5,247<br><sub>5.1k–5.3k</sub> | 5,494<br><sub>5.4k–5.7k</sub> | 3,597<br><sub>3.2k–3.7k</sub> | 4,983<br><sub>4.9k–5.5k</sub> | **6,358**<br><sub>5.9k–6.7k</sub> |
| find + iterate 5000 docs | 192<br><sub>191–196</sub> | 191<br><sub>188–196</sub> | 190<br><sub>173–195</sub> | 192<br><sub>146–196</sub> | 200<br><sub>177–206</sub> | 190<br><sub>169–194</sub> | 58<br><sub>57–60</sub> | 287<br><sub>274–297</sub> | 281<br><sub>276–306</sub> |
| insertMany 1000 docs | 277<br><sub>269–310</sub> | 266<br><sub>261–293</sub> | 253<br><sub>250–301</sub> | 287<br><sub>224–313</sub> | 277<br><sub>219–295</sub> | 235<br><sub>230–304</sub> | 209<br><sub>191–223</sub> | 251<br><sub>243–267</sub> | 255<br><sub>221–273</sub> |
| aggregate `$match` + `$group` | 256<br><sub>248–260</sub> | 253<br><sub>253–259</sub> | 255<br><sub>246–258</sub> | 249<br><sub>242–257</sub> | 256<br><sub>253–260</sub> | 256<br><sub>255–260</sub> | 241<br><sub>231–245</sub> | 250<br><sub>235–254</sub> | 246<br><sub>233–255</sub> |

- **Concurrent findOne:** with the second core, Java on platform threads reaches 64.9k (61.8k–69.5k). That is level with Swow (66.9k) and with Swoole and OpenSwoole (~63k) on one thread. Java on virtual threads reaches 45.0k.
- **Concurrent insertOne:** the PHP runtimes stay ahead of Java (43.1k–46.2k against 33.4k–34.2k), clearly apart from AMPHP, which is ahead by median.
- **Scaling to more cores:** a PHP or Node.js service runs one process per core.
- Every round is in [results-2026-12-v1.1/](results-2026-12-v1.1/).

### How it was measured

| | |
|---|---|
| Machine | Apple M4 (10 cores), 16 GB RAM; Docker Desktop Linux VM (aarch64, 8 CPUs, 7.7 GB) |
| Isolation | MongoDB pinned to cores 0–3, every client to core 4 (cores 4–5 for the two-core table) with `--cpuset-cpus`; one driver at a time. The other containers on the VM kept running, mostly idle |
| MongoDB | 8.3.17 (`mongo:8`), single-node replica set, WiredTiger cache 0.25 GB, container limit 1 GB |
| async-mongo | 1.1.0 on PHP 8.5.13 (`php:8.5-cli`), OPcache + tracing JIT, array `typeMap` |
| Runtimes | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v24.24.0 + `mongodb` 7.10.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5.1 (Temurin) + `mongodb-driver-sync` 5.17.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch`, plus `-Djdk.pollerMode=2` for virtual threads |
| Procedure | The same unmeasured warm-up for every driver: 10,000 sequential insert+find, then 20,000 concurrent insertOne and 20,000 concurrent findOne by 100 workers, which also fills the pool. Then the concurrent rows, then the sequential rows. `fsync` + 5 s idle before every driver; driver order rotated every round |
| Checks | After each run the script counts the documents the run wrote and the connections the server accepted, and aborts on a mismatch |

Each PHP run loads only its own runtime extension (Swoole, OpenSwoole and Swow conflict) and sets `async_mongo.runtime` to it.

**Why Node.js is behind.** A CPU profile of the concurrent rows on one core shows Node.js busy 80–96% of the time. That time goes to the JavaScript driver (31–34%), GC (14–19%), BSON (6–13%) and one socket write per operation (9–21%). It is not waiting on its pool or the server. Node.js spends about 50–60 µs of CPU per operation, async-mongo about 15 µs: its BSON, wire protocol and pool are in C.

### Reproduce

```sh
CLIENT_CPUS=4 ROUNDS=5 bench/docker/run.sh     # one core each: builds the images, starts MongoDB, prints the tables
ROUNDS=5 bench/docker/run.sh                   # two cores each (the default CLIENT_CPUS=4-5)
docker rm -f amb-mongo && docker network rm amb-net    # clean up
```

`DRIVERS` runs a subset (`java` is virtual threads, `javapt` platform threads); `MONGO_CPUS` / `CLIENT_CPUS` set the cores, `MONGO_IMAGE` the server and `PHP_VERSION` the PHP image. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` and `BENCH_SETTLE` work as below. For experiments, the Java benchmark also takes `BENCH_POOL` (a pool size other than `BENCH_CONC`), `BENCH_ONLY_CONCURRENT=1` and `BENCH_SEQ=1,3,...` (which sequential rows to run).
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
