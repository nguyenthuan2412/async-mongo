# Benchmark: async-mongo trên mọi runtime PHP so với Node.js và Java

[English](README.md) · **Tiếng Việt** · [Về README](../README.vi.md)

Hai môi trường, cùng một workload:
1. **[Mọi runtime, trong Linux container](#mọi-runtime-trong-linux-container)** (mới nhất): async-mongo chạy với Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và ở chế độ blocking, cùng driver Node.js và driver Java chính thức. Mỗi driver chạy trong container riêng, chung một mạng Docker, cùng một container MongoDB.
2. **[Máy macOS](#máy-macos-swoole-và-amphp)**: async-mongo với Swoole và AMPHP, Node.js và Java chạy thẳng trên máy Mac, MongoDB chạy trong Docker Desktop.

Mọi con số là **trung vị của nhiều vòng chạy** (5 vòng trong container, 3 vòng trên máy macOS). Thứ tự driver đổi qua từng vòng, và trước mỗi driver server đều được flush rồi cho nghỉ.

## Mọi runtime, trong Linux container

Trung vị của **5 vòng** tính bằng ops/s (càng cao càng tốt); dòng nhỏ bên dưới là vòng chậm nhất và nhanh nhất. **Hãy đọc khoảng min–max:** khi khoảng của hai bên chồng lên nhau, chênh lệch giữa hai trung vị chưa được chứng minh.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| insertOne, tuần tự | 1,593<br><sub>997–2.0k</sub> | 1,940<br><sub>1.5k–2.3k</sub> | 2,014<br><sub>1.0k–2.5k</sub> | 2,151<br><sub>1.1k–2.7k</sub> | 1,980<br><sub>1.7k–2.2k</sub> | 1,877<br><sub>1.1k–2.9k</sub> | 1,964<br><sub>1.9k–2.2k</sub> | 1,703<br><sub>1.5k–2.0k</sub> |  |
| findOne không index, tuần tự | 2,264<br><sub>2.2k–2.3k</sub> | 2,256<br><sub>2.2k–2.3k</sub> | 2,275<br><sub>2.1k–2.4k</sub> | 2,314<br><sub>1.9k–2.3k</sub> | 2,339<br><sub>2.1k–2.4k</sub> | 2,262<br><sub>2.1k–2.4k</sub> | 2,214<br><sub>2.0k–2.2k</sub> | 2,212<br><sub>2.1k–2.2k</sub> |  |
| findOne có index, tuần tự | 11,194<br><sub>10.6k–11.3k</sub> | 11,785<br><sub>10.5k–12.0k</sub> | 11,793<br><sub>11.4k–12.2k</sub> | 11,784<br><sub>8.2k–11.9k</sub> | 11,600<br><sub>9.2k–12.0k</sub> | 11,740<br><sub>10.8k–11.9k</sub> | 8,556<br><sub>8.3k–8.9k</sub> | 11,136<br><sub>9.1k–11.7k</sub> |  |
| updateOne có index, tuần tự | 677<br><sub>598–995</sub> | 627<br><sub>579–836</sub> | 786<br><sub>649–1.1k</sub> | 960<br><sub>568–1.3k</sub> | 1,008<br><sub>629–2.0k</sub> | 706<br><sub>619–1.9k</sub> | 778<br><sub>537–1.2k</sub> | 768<br><sub>657–1.4k</sub> |  |
| find 100 doc → mảng | 3,589<br><sub>2.2k–4.7k</sub> | 3,993<br><sub>3.5k–4.3k</sub> | 3,983<br><sub>3.6k–5.0k</sub> | 4,927<br><sub>3.7k–5.0k</sub> | 4,722<br><sub>3.5k–5.0k</sub> | 4,521<br><sub>3.8k–5.0k</sub> | 2,890<br><sub>2.2k–3.2k</sub> | 4,056<br><sub>2.7k–5.4k</sub> |  |
| find + duyệt 5000 doc | 183<br><sub>65–187</sub> | 177<br><sub>147–189</sub> | 189<br><sub>174–194</sub> | 181<br><sub>164–185</sub> | 192<br><sub>166–196</sub> | 194<br><sub>182–196</sub> | 52<br><sub>48–53</sub> | 200<br><sub>185–250</sub> |  |
| insertMany 1000 doc | 171<br><sub>62–177</sub> | 172<br><sub>143–187</sub> | 176<br><sub>111–195</sub> | 174<br><sub>138–186</sub> | 181<br><sub>131–193</sub> | 164<br><sub>111–178</sub> | 120<br><sub>113–127</sub> | 100<br><sub>80–125</sub> |  |
| aggregate `$match` + `$group` | 124<br><sub>77–136</sub> | 130<br><sub>122–136</sub> | 133<br><sub>117–137</sub> | 132<br><sub>127–136</sub> | 135<br><sub>134–137</sub> | 124<br><sub>109–133</sub> | 131<br><sub>106–134</sub> | 122<br><sub>114–123</sub> |  |
| findOne, 100 đồng thời | 57,562<br><sub>38.5k–59.1k</sub> | 53,017<br><sub>34.9k–59.5k</sub> | 67,508<br><sub>64.7k–70.1k</sub> | 51,372<br><sub>48.5k–51.6k</sub> | 46,481<br><sub>44.0k–48.9k</sub> | 11,166<br><sub>10.2k–12.1k</sub> | 13,684<br><sub>12.9k–15.1k</sub> | 54,081<br><sub>47.7k–70.6k</sub> | 63,624<br><sub>44.1k–75.9k</sub> |
| insertOne, 100 đồng thời | 29,826<br><sub>14.0k–31.3k</sub> | 29,172<br><sub>20.1k–30.0k</sub> | 29,700<br><sub>24.0k–31.8k</sub> | 29,058<br><sub>21.1k–30.6k</sub> | 29,172<br><sub>27.0k–31.6k</sub> | 1,923<br><sub>1.6k–2.2k</sub> | 16,311<br><sub>15.0k–16.7k</sub> | 21,933<br><sub>18.2k–26.2k</sub> | 22,625<br><sub>19.1k–24.7k</sub> |

- "blocking" là async-mongo không dùng runtime nào (giống php-fpm). Các dòng "đồng thời" của nó chạy lần lượt từng thao tác, để làm mốc.
- Java VT / PT: các dòng đồng thời chạy trên virtual thread / trên pool 100 platform thread.
- Độ trễ (p50 / p99) và số liệu từng vòng nằm trong [results-2026-12-runtimes/](results-2026-12-runtimes/).

### Kết quả nói lên điều gì

"Rõ ràng" nghĩa là khoảng min–max không chồng lên nhau: mọi vòng của bên này đều hơn mọi vòng của bên kia. "Theo trung vị" nghĩa là trung vị khác nhau nhưng có vài vòng chồng lên nhau.

- **Chạy đồng thời: async-mongo bỏ xa Node.js.**
  - findOne với 100 thao tác đồng thời: 46k–68k ops/s ở năm runtime, Node.js 13,7k (gấp 3,4–4,9 lần), chế độ blocking 11,2k.
  - Với findOne, mọi runtime đều nhanh hơn rõ ràng.
  - insertOne với 100 thao tác đồng thời: khoảng 29k–30k ở mọi runtime, Node.js 16,3k (gấp 1,8 lần), chế độ blocking 1,9k. Nhanh hơn rõ ràng, trừ một vòng chậm của Swoole.
- **So với Java: ngang ở findOne, nhỉnh hơn ở insertOne.** Các dòng đồng thời của Java dao động rất mạnh (findOne 44k–76k), và khoảng đó phủ lên các runtime PHP. Ở insertOne, trung vị của PHP gấp 1,3 lần Java, nhưng có vài vòng chồng lên nhau.
- **Giữa các runtime:**
  - insertOne: cả năm ngang nhau.
  - findOne: Swow rõ ràng đứng đầu (65k–70k ở mọi vòng, trong khi không runtime nào khác vượt 60k). Bốn runtime còn lại có trung vị 46k–58k (Swoole, OpenSwoole, AMPHP, ReactPHP theo thứ tự giảm dần), nhưng khoảng min–max chồng lên nhau nên thứ tự đó chưa được chứng minh.
  - AMPHP và ReactPHP chạy trên event loop mặc định dùng `stream_select()`. Extension `ev` / `uv` cho chúng event loop nhanh hơn (chưa đo ở đây).
- **Thao tác tuần tự: ngang Java, nhanh hơn Node.js.**
  - Các runtime, chế độ blocking và Java ngang nhau ở mọi dòng tuần tự. Runtime không tốn thêm gì đo được cho mỗi thao tác.
  - Node.js chậm hơn rõ ràng ở find + duyệt 5000 doc (48–53 ở mọi vòng, các bên khác thấp nhất cũng 65).
  - Theo trung vị, Node.js cũng chậm hơn ở findOne có index (8,6k so với ~11,5k) và find 100 doc (2,9k so với 3,6k–4,9k).
  - insertMany theo trung vị: async-mongo 164–181, Node.js 120, Java 100.
  - Các dòng phụ thuộc vào server (findOne không index, updateOne, aggregate) thì ai cũng ngang nhau.
- **Java: virtual thread và platform thread ngang nhau.** Ở findOne, chế độ nào được đo sau thì nhanh hơn, ở mọi vòng. Warm-up mỗi chế độ 2 lượt đầy đủ vẫn không xóa được hiện tượng này, nên thứ tự được đổi qua từng vòng và không có chênh lệch nào được kết luận.
- **Ngân sách CPU.** Mỗi client được đúng 2 nhân như nhau. PHP và Node.js chạy một thread nên chỉ dùng một nhân; Java dùng cả hai. Khi chạy thật, PHP và Node.js chạy mỗi nhân một process. Nếu mỗi bên chỉ có một nhân, số đồng thời của Java sẽ giảm, còn các bên khác thì không.

### Cách đo

| | |
|---|---|
| Máy | Apple M4 (10 nhân), RAM 16 GB; VM Linux của Docker Desktop (aarch64, 8 CPU, 7,7 GB) |
| Cách ly | MongoDB gán cố định vào nhân 0–3, mọi client vào nhân 4–5 (`--cpuset-cpus`); mỗi lúc chỉ chạy một driver; container bận nhất khác trên VM được tạm dừng trong lúc đo |
| MongoDB | 7.0.50 (`mongo:7`), replica set một node, cache WiredTiger 0,25 GB, giới hạn container 1 GB |
| async-mongo | 1.0.0 trên PHP 8.3.37 (`php:8.3-cli`), OPcache + JIT tracing, `typeMap` mảng |
| Runtime | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v22.23.5 + `mongodb` 6.22.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5 (Temurin) + `mongodb-driver-sync` 5.15.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch` |
| Quy trình | 10.000 thao tác insert+find để warm-up mỗi lượt (Java thêm 2 lượt chạy đồng thời không tính giờ cho mỗi chế độ); `fsync` + nghỉ 5 giây trước mỗi driver; đổi thứ tự driver qua từng vòng; 5 vòng |
| Kiểm tra | Sau mỗi lượt, script đếm số document lượt đó đã ghi và dừng lại nếu không khớp |

Mỗi lượt chạy PHP chỉ nạp extension của runtime cần đo (Swoole, OpenSwoole và Swow xung đột nhau) và đặt `async_mongo.runtime` theo runtime đó.

### Tự chạy lại

```sh
ROUNDS=5 bench/docker/run.sh    # build image, khởi động MongoDB, in bảng kết quả
docker rm -f amb-mongo && docker network rm amb-net    # dọn dẹp
```

`DRIVERS="swoole amp node"` để chỉ chạy một phần; `MONGO_CPUS` / `CLIENT_CPUS` để chọn nhân. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` và `BENCH_SETTLE` dùng giống như bên dưới.
Hãy dừng các container đang bận trước khi chạy: trên máy dùng chung, chúng là nguồn nhiễu lớn nhất.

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
- **Java: virtual thread so với platform thread.** Lần đo này ghi nhận virtual thread chậm hơn pool 100 thread 36% với findOne (11,8k so với 18,4k ops/s). Con số đó **không đáng tin**: virtual thread luôn chạy trước, nên platform thread được chạy trên code mà JIT đã làm nóng trong lúc đó. Khi đổi thứ tự qua từng vòng (lần đo trong container ở trên), hai bên ngang nhau.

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
