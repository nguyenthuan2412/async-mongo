# Benchmark: async-mongo trên mọi runtime PHP so với Node.js và Java

[English](README.md) · **Tiếng Việt** · [Về README](../README.vi.md)

Hai môi trường, cùng một workload:
1. **[Mọi runtime, trong Linux container](#mọi-runtime-trong-linux-container)** (mới nhất): async-mongo chạy với Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và ở chế độ blocking, cùng driver Node.js và driver Java chính thức. Mỗi driver chạy trong container riêng, chung một mạng Docker, cùng một container MongoDB.
2. **[Máy macOS](#máy-macos-swoole-và-amphp)**: async-mongo với Swoole và AMPHP, Node.js và Java chạy thẳng trên máy Mac, MongoDB chạy trong Docker Desktop.

Mọi con số là **trung vị của 3 vòng chạy**. Thứ tự driver đổi qua từng vòng, và trước mỗi driver server đều được flush rồi cho nghỉ.

## Mọi runtime, trong Linux container

Số thao tác mỗi giây (càng cao càng tốt; số **in đậm** là nhanh nhất của từng dòng):

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java (virtual thread) | Java (platform thread) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| insertOne, tuần tự | 1,375 | 1,751 | 1,557 | 1,500 | **1,871** | 1,760 | 1,406 | 1,348 | |
| findOne không index, tuần tự | 1,591 | 1,713 | 1,651 | 1,654 | 1,542 | 1,654 | 1,470 | **1,714** | |
| findOne có index, tuần tự | 8,134 | **9,613** | 9,384 | 6,701 | 8,367 | 8,758 | 4,541 | 6,787 | |
| updateOne có index, tuần tự | 977 | 932 | **1,015** | 927 | 953 | 908 | 861 | 927 | |
| find 100 doc → mảng | 4,314 | 4,062 | 3,436 | 3,288 | **4,384** | 4,221 | 2,316 | 2,144 | |
| find + duyệt 5000 doc | 142 | 137 | 145 | 114 | 125 | 137 | 35 | **160** | |
| insertMany 1000 doc | 132 | 118 | **154** | 104 | 137 | 122 | 101 | 88 | |
| aggregate `$match` + `$group` | **98** | 85 | 86 | 88 | 89 | 80 | 87 | 77 | |
| findOne, 100 đồng thời | 47,023 | 44,084 | **54,073** | 45,515 | 41,057 | 8,209 | 10,025 | 21,882 | 30,360 |
| insertOne, 100 đồng thời | 16,839 | 14,305 | **18,772** | 15,261 | 15,513 | 1,635 | 9,349 | 10,640 | 12,540 |

"blocking" là async-mongo không dùng runtime nào (giống php-fpm). Ở các dòng "đồng thời", nó chạy lần lượt từng thao tác, và có mặt ở đây để làm mốc so sánh.
Độ trễ (p50 / p99) của mọi dòng và kết quả từng vòng nằm trong [results-2026-12-runtimes/](results-2026-12-runtimes/).

### Kết quả nói lên điều gì

- **Chạy đồng thời: runtime PHP nào cũng bỏ xa.**
  - findOne với 100 thao tác đồng thời: 41k–54k ops/s ở cả năm runtime. Tức là gấp 4–5 lần Node.js, 1,9–2,5 lần Java dùng virtual thread, 1,4–1,8 lần Java dùng platform thread, và 5–6,6 lần async-mongo ở chế độ blocking.
  - insertOne với 100 thao tác đồng thời: 14,3k–18,8k ops/s, trong khi Node.js đạt 9,3k và Java 10,6k / 12,5k.
  - Phần chờ I/O nằm trong C, và việc chuyển sang coroutine hay fiber kế tiếp đều rẻ ở cả năm runtime.
- **Năm runtime chênh nhau không nhiều.** Trên máy này, một dòng có thể dao động tới ±20% giữa các vòng, lớn hơn phần lớn khoảng cách giữa các runtime.
  - Swow có trung vị cao nhất ở cả hai dòng đồng thời; bốn runtime còn lại chậm hơn không quá 1,3 lần, và thứ tự giữa chúng đổi qua từng vòng.
  - AMPHP và ReactPHP chạy trên event loop mặc định dùng `stream_select()`. Cài extension `ev` / `uv` sẽ cho chúng event loop nhanh hơn.
  - Hãy chọn runtime theo ứng dụng của bạn, không phải theo driver.
- **Thao tác tuần tự: async-mongo nhanh hơn Node.js, ngang Java.** Round trip mạng giữa các container chỉ khoảng 0,1 ms, nên phần việc của chính client lộ rõ.
  - findOne có index: 6,7k–9,6k ops/s, so với 4,5k của Node.js và 6,8k của Java.
  - find 100 doc: gấp 1,4–2 lần Node.js và Java.
  - find + duyệt 5000 doc: Java nhanh nhất (160), async-mongo 114–145, Node.js 35.
  - Các dòng phụ thuộc vào server (findOne không index, updateOne, aggregate) thì ai cũng ngang nhau.
- **Runtime gần như không tốn thêm gì cho mỗi thao tác.** Ở các dòng tuần tự, chế độ blocking nhanh ngang các runtime: runtime chỉ tạo khác biệt khi các thao tác chạy chồng lên nhau.
- **Java: platform thread lại thắng virtual thread**, nhanh hơn 39% với findOne và 18% với insertOne.

### Môi trường

| | |
|---|---|
| Máy | Apple M4 (10 nhân), RAM 16 GB; VM Linux của Docker Desktop (aarch64, 8 CPU, 7,7 GB) |
| MongoDB | 7.0.50 (`mongo:7`), replica set một node, cache WiredTiger 0,25 GB, giới hạn container 1 GB |
| async-mongo | 1.0.0 trên PHP 8.3.37 (`php:8.3-cli`), OPcache + JIT tracing, `typeMap` mảng |
| Runtime | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v22.23.5 + `mongodb` 6.22.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5 (Temurin) + `mongodb-driver-sync` 5.15.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch` |
| Giới hạn | 768 MB cho mỗi container PHP / Node, 1,2 GB cho Java; mỗi lúc chỉ chạy một driver |

Mỗi lượt chạy PHP chỉ nạp extension của runtime cần đo (Swoole, OpenSwoole và Swow xung đột nhau) và đặt `async_mongo.runtime` theo runtime đó.
Heap Java nhỏ hơn khi chạy trên máy Mac (768 MB thay vì 2 GB) để vừa VM; workload này cần ít hơn thế nhiều.

### Tự chạy lại

```sh
ROUNDS=3 bench/docker/run.sh    # build image, khởi động MongoDB, in bảng kết quả
docker rm -f amb-mongo && docker network rm amb-net    # dọn dẹp
```

`DRIVERS="swoole amp node"` để chỉ chạy một phần. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` và `BENCH_SETTLE` dùng giống như bên dưới.

## Máy macOS: Swoole và AMPHP

async-mongo với Swoole và AMPHP, Node.js và Java chạy trên máy Mac; MongoDB chạy trong Docker Desktop, nên thao tác nào cũng phải đi qua ranh giới VM (round trip khoảng 0,3–1,1 ms).


Số thao tác mỗi giây (càng cao càng tốt; số **in đậm** là nhanh nhất của từng dòng):

| Workload | async-mongo (Swoole) | async-mongo (AMPHP) | Node.js | Java (virtual thread) | Java (platform thread) |
|---|---:|---:|---:|---:|---:|
| insertOne, tuần tự | 964 | **986** | 812 | 762 | |
| findOne không index, tuần tự | 1,018 | **1,021** | 842 | 811 | |
| findOne có index, tuần tự | **2,294** | 2,102 | 1,721 | 2,122 | |
| updateOne có index, tuần tự | **741** | 708 | 702 | 732 | |
| find 100 doc → mảng | **1,653** | 1,161 | 973 | 1,550 | |
| find + duyệt 5000 doc | 50 | 55 | 41 | **73** | |
| insertMany 1000 doc | 80 | **88** | 65 | 55 | |
| aggregate `$match` + `$group` | 79 | **84** | 69 | 64 | |
| findOne, 100 đồng thời | 21,928 | **24,175** | 14,888 | 11,799 | 18,433 |
| insertOne, 100 đồng thời | 10,287 | **10,572** | 9,151 | 9,162 | 10,321 |

Độ trễ tính bằng mili giây (p50 / p99, càng thấp càng tốt):

| Workload | async-mongo (Swoole) | async-mongo (AMPHP) | Node.js | Java (virtual thread) |
|---|---:|---:|---:|---:|
| insertOne, tuần tự | 0.86 / 4.95 | 0.83 / 5.05 | 0.97 / 5.34 | 1.06 / 5.66 |
| findOne có index, tuần tự | 0.33 / 1.70 | 0.37 / 1.69 | 0.44 / 1.91 | 0.37 / 1.69 |
| find 100 doc → mảng | 0.55 / 1.90 | 0.78 / 3.23 | 0.96 / 2.25 | 0.51 / 2.54 |
| find + duyệt 5000 doc | 18.4 / 31.3 | 14.8 / 28.7 | 22.8 / 46.6 | 13.4 / 24.2 |
| insertMany 1000 doc | 12.1 / 19.9 | 11.3 / 14.1 | 15.2 / 21.8 | 18.2 / 25.6 |
| findOne, 100 đồng thời | 3.55 / 17.7 | 3.37 / 17.6 | 5.88 / 22.8 | 6.52 / 38.1 |
| insertOne, 100 đồng thời | 8.94 / 21.9 | 8.91 / 20.8 | 10.0 / 27.4 | 10.1 / 25.1 |

Dữ liệu gốc (đủ mọi dòng, p50 và p99) nằm trong [results-2026-12/](results-2026-12/). Lần chạy trước (0.2.0, chỉ có Swoole) nằm trong [results-2026-11/](results-2026-11/).

### Kết quả nói lên điều gì (máy macOS)

- **Chạy đồng thời: async-mongo nhanh nhất khi đọc, và dẫn trước khi ghi.**
  - findOne với 100 thao tác đồng thời: 24,2k ops/s với AMPHP và 21,9k với Swoole. Tức là gấp 1,5–1,6 lần Node.js, khoảng 2 lần Java dùng virtual thread và 1,2–1,3 lần Java dùng platform thread; p99 cũng thấp nhất.
  - insertOne với 100 thao tác đồng thời gần như ngang nhau, vì giới hạn nằm ở đường ghi của server:
    - AMPHP dẫn Node.js và Java 2–15%;
    - Swoole ngang Java dùng platform thread (10,29k so với 10,32k).
  - Chuyển sang tác vụ kế tiếp gần như không tốn gì, vì phần chờ I/O nằm trong C: không phải tạo promise cho mỗi thao tác, không phải park/unpark thread.
- **Xử lý nhiều document (encode/decode BSON): phần lớn là async-mongo, Java thắng một dòng.**
  - insertMany: gấp 1,35 lần Node.js và 1,6 lần Java.
  - find 100 doc: async-mongo với Swoole gấp 1,7 lần Node.js và nhanh hơn Java 7%.
  - find + duyệt 5000 doc: **Java nhanh nhất** ở lần chạy này, gấp 1,3 lần async-mongo (AMPHP), còn async-mongo gấp 1,3 lần Node.js. Kết quả của Java ở dòng này dao động mạnh giữa các lần chạy: 43 ops/s ở lần trước, 73 ở lần này.
- **Thao tác tuần tự đơn lẻ: gần như ngang nhau.** Thời gian chủ yếu nằm ở round trip mạng (khoảng 0,3–1,1 ms qua Docker Desktop). async-mongo có số tốt nhất ở cả 4 dòng tuần tự, hơn 1–21%.
- **Swoole hay AMPHP: cùng một lõi driver, tốc độ tương đương.**
  - AMPHP dẫn ở nhiều dòng, trong đó có findOne với 100 thao tác đồng thời.
  - Swoole dẫn rõ ở "find 100 doc" (1,4 lần): mỗi query ở đây rất ngắn, và mỗi lần chờ phải chuyển Fiber cộng một vòng lặp Revolt, tốn hơn một lần chuyển coroutine của Swoole.
  - Hãy chọn runtime theo ứng dụng của bạn, không phải theo driver.
- **Java: virtual thread so với platform thread.** Với findOne, virtual thread *chậm hơn* 36% so với pool 100 thread (11,8k so với 18,4k ops/s), với insertOne chậm hơn khoảng 11%. Khi connection pool là 100, virtual thread chỉ thêm phần lập lịch quanh I/O socket blocking chứ không bỏ được round trip.

#### Vì sao ở đây các thao tác tuần tự trông giống nhau

Khi đo riêng, phần việc phía client của async-mongo chỉ tốn **5–18 µs mỗi thao tác**.
- Driver C chiếm 5–7 µs: dựng và encode lệnh, ghi ra socket, đọc và decode phản hồi.
- Tầng library PHP nhúng sẵn tốn thêm khoảng 11 µs với `insertOne`.

Toàn bộ thời gian còn lại là chờ MongoDB trả lời. Vì thế driver nhanh hơn cũng không làm một thao tác tuần tự nhanh lên được bao nhiêu. Cái thật sự giúp nhanh hơn là chạy song song nhiều thao tác.

Bản benchmark trước đây luôn chạy PHP ngay sau Java. Lúc đó server vẫn đang flush dữ liệu Java vừa ghi, nên bài đầu tiên của PHP (insertOne) trông chậm hơn khoảng 20%.
Giờ script đổi thứ tự driver qua từng vòng, và trước mỗi driver đều `fsync` rồi cho server nghỉ.

Đây là kết quả trên một máy: laptop nói chuyện với container Docker.
- Trên server Linux có mạng thật, số tuyệt đối sẽ cao hơn.
- Các dòng tuần tự dao động khoảng ±15% giữa các lần chạy.
- Hãy chạy lại trên phần cứng của bạn trước khi kết luận (xem bên dưới).

### Môi trường (máy macOS)

| | |
|---|---|
| Máy | Apple M4 (10 nhân), RAM 16 GB, macOS |
| MongoDB | 7.0.50, replica set một node chạy trong Docker Desktop (`mongo:7`), port 27300 |
| async-mongo | 1.0.0 trên PHP 8.3.30, chạy với Swoole 5.1.7 và với AMPHP 3.1.3 (Revolt 1.1.0, `StreamSelectDriver`) |
| Node.js | v22.14.0 + `mongodb` 6.22.0 (driver chính thức, bản major mới nhất) |
| Java | OpenJDK 26.0.1 + `mongodb-driver-sync` 5.15.0 (driver chính thức, mới nhất) |

## Cấu hình: bên nào cũng chạy ở mức nhanh nhất

| Driver | Cấu hình |
|---|---|
| async-mongo | Cùng một script cho cả hai runtime (`BENCH_RUNTIME=swoole` / `amp`); bật OPcache kèm JIT tracing (`opcache.jit=tracing`, buffer 128 MB); `typeMap` trả về mảng PHP thuần (cách biểu diễn rẻ nhất) |
| Node.js | `NODE_ENV=production`; `enableUtf8Validation: false` (cấu hình nhanh nhất của Node; async-mongo luôn validate UTF-8 khi decode, có đường đi nhanh cho ASCII, nên cấu hình này có lợi cho Node) |
| Java | Heap cố định 2 GB (`-Xms2g -Xmx2g`), `-XX:+UseParallelGC` (GC tối ưu throughput), `-XX:+AlwaysPreTouch`; phần đồng thời chạy trên `Executors.newVirtualThreadPerTaskExecutor()`, thêm một lượt với pool 100 platform thread |
| Chung | `maxPoolSize=100`, không nén, cùng document 250 byte, 2000 thao tác insert+find để warm-up trước khi đo (làm nóng JIT của Node, Java và PHP), cùng thứ tự workload, `fsync` + nghỉ 5 giây trước mỗi driver, đổi thứ tự driver qua từng vòng |

Các workload (mỗi dòng tuần tự là 5000 thao tác):

| Workload | Nội dung |
|---|---|
| insertOne, tuần tự | 5000 lệnh insert lần lượt từng cái |
| findOne không / có index | 5000 lần tìm theo field `i`, lượt đầu chưa có index, lượt sau đã có |
| updateOne có index | 5000 lệnh `$inc` theo `i` |
| find 100 doc → mảng | 500 query, mỗi query trả 100 document, gom vào mảng |
| find + duyệt 5000 doc | 20 lần quét toàn bộ 5000 document bằng cursor |
| insertMany 1000 doc | 20 batch, mỗi batch 1000 document |
| aggregate | 200 lần `$match` + `$group` với `$sum` / `$avg` |
| đồng thời | 20 000 lệnh findOne hoặc insertOne, chia cho 100 coroutine / promise / thread |

### Tự chạy lại (máy macOS)

```sh
# 1. MongoDB
docker run -d --name swmbench -p 127.0.0.1:27300:27300 mongo:7 mongod --replSet rb --bind_ip_all --port 27300
docker exec swmbench mongosh --port 27300 --eval "rs.initiate({_id:'rb',members:[{_id:0,host:'127.0.0.1:27300'}]})"

# 2. async-mongo (Swoole và AMPHP), Node.js và Java: 3 vòng, lấy trung vị, in bảng so sánh
export BENCH_URI='mongodb://127.0.0.1:27300/?replicaSet=rb'
ROUNDS=3 ./run.sh
```

Lần đầu chạy, `run.sh` tự cài dependency cho Node, Java và AMPHP (`npm install`, `mvn package`, `composer install`). Cần có PHP kèm Swoole, Composer, Node.js 18+, JDK 21+ và Maven.

| Biến | Mặc định | Ý nghĩa |
|---|---|---|
| `BENCH_URI` | `mongodb://127.0.0.1:27119/?replicaSet=rs0` | Server dùng để test |
| `BENCH_N` | 5000 | Số thao tác cho mỗi workload tuần tự (×4 với phần đồng thời) |
| `BENCH_CONC` | 100 | Mức đồng thời, cũng là `maxPoolSize` |
| `BENCH_WARMUP` | 2000 | Số thao tác warm-up |
| `ROUNDS` | 3 | Số vòng (báo cáo trung vị) |
| `BENCH_SETTLE` | 5 | Số giây cho server nghỉ trước mỗi driver |
| `JAVA` | `java` | Đường dẫn tới lệnh `java` |
| `ASYNC_MONGO_SO` | `../modules/async_mongo.so` | Extension sẽ nạp |

Các file:
- `bench.php` (async-mongo), `node/bench.mjs` và `java/src/main/java/Bench.java` là các bản benchmark.
- `bench.php` nhận `BENCH_RUNTIME=swoole|openswoole|swow|amp|react|blocking`.
- `docker/run.sh` và `docker/*.Dockerfile` chạy phần so sánh trong Linux container.
- `settle.php` flush server và chờ giữa các driver.
- `median.php` gộp các vòng chạy, còn `compare.php` in bảng so sánh.
