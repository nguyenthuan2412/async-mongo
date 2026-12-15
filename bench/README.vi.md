# Benchmark: async-mongo trên mọi runtime PHP so với Node.js và Java

[English](README.md) · **Tiếng Việt** · [Về README](../README.vi.md)

Hai môi trường, cùng một workload:
1. **[Mọi runtime, trong Linux container](#mọi-runtime-trong-linux-container)** (mới nhất): async-mongo chạy với Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và ở chế độ blocking, cùng driver Node.js và driver Java chính thức. Mỗi driver chạy trong container riêng, chung một mạng Docker, cùng một container MongoDB.
2. **[Máy macOS](#máy-macos-swoole-và-amphp)**: async-mongo với Swoole và AMPHP, Node.js và Java chạy thẳng trên máy Mac, MongoDB chạy trong Docker Desktop.

Mọi con số là **trung vị của nhiều vòng chạy** (5 vòng trong container, 3 vòng trên máy macOS). Thứ tự driver đổi qua từng vòng, và trước mỗi driver server đều được flush rồi cho nghỉ.

## Mọi runtime, trong Linux container

async-mongo 1.1.0 trên mọi runtime, cùng driver Node.js chính thức và driver Java chính thức, chạy trên virtual thread và trên platform thread. Bảng ghi trung vị của **5 vòng**, đơn vị ops/s (càng cao càng tốt); dòng nhỏ bên dưới là vòng chậm nhất và nhanh nhất. **Hãy đọc khoảng min–max:** khi khoảng của hai bên chồng lên nhau, chênh lệch giữa hai trung vị chưa được chứng minh.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| insertOne, tuần tự | 4,177<br><sub>3.7k–4.5k</sub> | 3,964<br><sub>3.3k–4.7k</sub> | 4,119<br><sub>3.3k–4.7k</sub> | 3,862<br><sub>3.0k–4.4k</sub> | 3,453<br><sub>2.8k–4.7k</sub> | 4,352<br><sub>3.7k–4.7k</sub> | 3,419<br><sub>2.7k–4.1k</sub> | 3,867<br><sub>3.3k–4.1k</sub> | 4,047<br><sub>3.1k–4.2k</sub> |
| findOne không index, tuần tự | 3,016<br><sub>2.7k–3.3k</sub> | 2,964<br><sub>2.6k–3.2k</sub> | 3,044<br><sub>2.9k–3.1k</sub> | 3,006<br><sub>3.0k–3.1k</sub> | 2,989<br><sub>3.0k–3.1k</sub> | 3,085<br><sub>2.7k–3.2k</sub> | 2,795<br><sub>2.6k–2.8k</sub> | 2,830<br><sub>2.8k–2.9k</sub> | 2,968<br><sub>2.9k–3.0k</sub> |
| findOne có index, tuần tự | 14,675<br><sub>14.3k–14.7k</sub> | 14,666<br><sub>14.2k–15.0k</sub> | 14,638<br><sub>14.1k–15.3k</sub> | 14,333<br><sub>14.3k–14.6k</sub> | 14,599<br><sub>14.5k–15.0k</sub> | 15,083<br><sub>13.9k–15.3k</sub> | 10,016<br><sub>9.5k–10.3k</sub> | 10,895<br><sub>10.8k–11.1k</sub> | 14,686<br><sub>14.3k–14.9k</sub> |
| updateOne có index, tuần tự | 1,848<br><sub>1.7k–2.7k</sub> | 2,357<br><sub>1.6k–2.8k</sub> | 2,231<br><sub>1.8k–2.8k</sub> | 2,266<br><sub>1.3k–2.7k</sub> | 2,476<br><sub>2.2k–2.8k</sub> | 2,488<br><sub>2.1k–2.6k</sub> | 2,031<br><sub>1.9k–2.4k</sub> | 1,952<br><sub>1.3k–2.6k</sub> | 2,010<br><sub>1.9k–2.2k</sub> |
| find 100 doc → mảng | 5,417<br><sub>4.7k–5.6k</sub> | 5,419<br><sub>4.6k–5.5k</sub> | 5,474<br><sub>5.3k–5.5k</sub> | 5,430<br><sub>4.7k–5.5k</sub> | 5,391<br><sub>5.2k–5.4k</sub> | 5,646<br><sub>5.5k–5.7k</sub> | 3,498<br><sub>3.4k–3.5k</sub> | 5,281<br><sub>4.2k–5.5k</sub> | 6,030<br><sub>5.3k–6.4k</sub> |
| find + duyệt 5000 doc | 186<br><sub>183–193</sub> | 191<br><sub>160–192</sub> | 195<br><sub>193–199</sub> | 195<br><sub>191–199</sub> | 200<br><sub>191–206</sub> | 201<br><sub>195–208</sub> | 63<br><sub>58–63</sub> | 286<br><sub>231–307</sub> | 287<br><sub>278–294</sub> |
| insertMany 1000 doc | 239<br><sub>225–245</sub> | 229<br><sub>202–241</sub> | 243<br><sub>226–246</sub> | 237<br><sub>231–243</sub> | 243<br><sub>217–288</sub> | 277<br><sub>232–288</sub> | 208<br><sub>207–212</sub> | 174<br><sub>129–185</sub> | 199<br><sub>171–205</sub> |
| aggregate `$match` + `$group` | 254<br><sub>252–258</sub> | 255<br><sub>249–262</sub> | 259<br><sub>251–261</sub> | 252<br><sub>249–258</sub> | 250<br><sub>239–257</sub> | 253<br><sub>252–258</sub> | 244<br><sub>228–247</sub> | 249<br><sub>244–252</sub> | 242<br><sub>234–251</sub> |
| findOne, 100 đồng thời | 62,544<br><sub>62.2k–63.4k</sub> | 63,114<br><sub>61.7k–63.4k</sub> | 67,426<br><sub>66.6k–67.9k</sub> | 57,267<br><sub>56.1k–57.9k</sub> | 55,400<br><sub>53.7k–55.9k</sub> | 14,650<br><sub>14.4k–15.1k</sub> | 21,248<br><sub>20.6k–22.3k</sub> | 58,495<br><sub>54.7k–64.9k</sub> | **80,107**<br><sub>73.5k–84.1k</sub> |
| insertOne, 100 đồng thời | 38,970<br><sub>28.6k–41.8k</sub> | 34,049<br><sub>30.8k–42.8k</sub> | 39,356<br><sub>26.3k–43.4k</sub> | 38,208<br><sub>29.5k–43.2k</sub> | 39,603<br><sub>36.5k–41.8k</sub> | 4,167<br><sub>3.9k–4.6k</sub> | 23,023<br><sub>22.1k–23.6k</sub> | 30,559<br><sub>26.2k–34.8k</sub> | 31,795<br><sub>28.6k–34.6k</sub> |

- "blocking" là async-mongo không dùng runtime nào (giống php-fpm). Các dòng "đồng thời" của nó chạy lần lượt từng thao tác, để làm mốc.
- **Java VT** chạy toàn bộ benchmark trên virtual thread: các dòng tuần tự trong một virtual thread, các dòng đồng thời mỗi tác vụ một virtual thread mới. **Java PT** chạy trên platform thread, các dòng đồng thời dùng một pool cố định 100 thread. Mỗi chế độ chạy trong một JVM riêng.
- **Driver nào cũng dùng connection pool** (`maxPoolSize=100`), và pool đã được làm đầy trước khi đo. Với mọi driver, server đếm được 107–108 connection trong cả lượt chạy: 100 connection của pool cộng các connection monitoring, cho khoảng 60.000 thao tác. Chế độ blocking dùng 8. `run.sh` đánh lỗi lượt chạy nào mở quá 110 connection.
- Độ trễ (p50 / p99) và số liệu từng vòng nằm trong [results-2026-12-v1.1/](results-2026-12-v1.1/).

### Mỗi client một nhân

PHP và Node.js chạy một thread, còn Java chạy thread, JIT và GC trên mọi nhân nó được cấp. Đây là cùng benchmark đó nhưng mỗi client chỉ được **một nhân** (`CLIENT_CPUS=4`), trung vị của 3 vòng:

| Workload | Swoole | Swow | AMPHP | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|
| insertOne, tuần tự | 4,106<br><sub>4.0k–4.5k</sub> | 4,524<br><sub>3.8k–4.6k</sub> | 4,141<br><sub>3.6k–4.4k</sub> | 3,558<br><sub>3.4k–3.9k</sub> | 3,581<br><sub>3.3k–4.1k</sub> | 3,304<br><sub>2.7k–3.6k</sub> |
| findOne không index, tuần tự | 2,941<br><sub>2.9k–3.0k</sub> | 2,969<br><sub>2.4k–3.0k</sub> | 2,940<br><sub>2.7k–3.1k</sub> | 2,726<br><sub>2.6k–2.8k</sub> | 2,765<br><sub>2.7k–2.9k</sub> | 2,730<br><sub>2.7k–2.8k</sub> |
| findOne có index, tuần tự | 14,348<br><sub>14.2k–14.4k</sub> | 14,207<br><sub>13.9k–14.7k</sub> | 14,059<br><sub>13.3k–14.5k</sub> | 9,413<br><sub>9.4k–9.5k</sub> | 12,923<br><sub>12.6k–13.1k</sub> | 14,353<br><sub>10.5k–14.6k</sub> |
| updateOne có index, tuần tự | 1,986<br><sub>985–2.4k</sub> | 2,360<br><sub>2.1k–2.6k</sub> | 2,385<br><sub>552–2.4k</sub> | 2,121<br><sub>2.1k–2.2k</sub> | 1,545<br><sub>1.4k–1.8k</sub> | 1,121<br><sub>973–2.0k</sub> |
| find 100 doc → mảng | 5,452<br><sub>3.5k–5.5k</sub> | 5,462<br><sub>5.4k–5.5k</sub> | 5,204<br><sub>4.9k–5.3k</sub> | 3,280<br><sub>3.3k–3.4k</sub> | 3,055<br><sub>2.9k–4.4k</sub> | 3,139<br><sub>2.4k–4.8k</sub> |
| find + duyệt 5000 doc | 183<br><sub>141–184</sub> | 197<br><sub>178–198</sub> | 195<br><sub>190–195</sub> | 45<br><sub>43–45</sub> | 212<br><sub>190–277</sub> | 223<br><sub>78–247</sub> |
| insertMany 1000 doc | 198<br><sub>192–229</sub> | 218<br><sub>217–244</sub> | 211<br><sub>199–232</sub> | 169<br><sub>158–171</sub> | 127<br><sub>111–136</sub> | 99<br><sub>78–100</sub> |
| aggregate `$match` + `$group` | 244<br><sub>242–250</sub> | 252<br><sub>238–254</sub> | 241<br><sub>239–249</sub> | 236<br><sub>229–238</sub> | 229<br><sub>225–234</sub> | 222<br><sub>172–227</sub> |
| findOne, 100 đồng thời | 62,148<br><sub>60.7k–62.2k</sub> | **66,639**<br><sub>63.9k–67.4k</sub> | 57,024<br><sub>51.1k–57.1k</sub> | 16,225<br><sub>16.0k–16.5k</sub> | 23,168<br><sub>19.5k–25.0k</sub> | 42,694<br><sub>40.6k–43.9k</sub> |
| insertOne, 100 đồng thời | 39,421<br><sub>37.8k–40.8k</sub> | 38,981<br><sub>38.7k–40.5k</sub> | 38,632<br><sub>33.2k–38.8k</sub> | 19,562<br><sub>17.5k–21.0k</sub> | 27,605<br><sub>25.6k–31.1k</sub> | 28,682<br><sub>25.7k–33.8k</sub> |

Số liệu từng vòng nằm trong [results-2026-12-v1.1-1core/](results-2026-12-v1.1-1core/).

### Kết quả nói lên điều gì

"Rõ ràng" nghĩa là khoảng min–max không chồng lên nhau: mọi vòng của bên này đều hơn mọi vòng của bên kia. "Theo trung vị" nghĩa là trung vị khác nhau nhưng có vài vòng chồng lên nhau.

- **findOne, 100 thao tác đồng thời:**
  - Với 2 nhân, Java trên platform thread rõ ràng đứng đầu, ở mức 73,5k–84,1k.
  - Swow đứng sau với 67,4k, nhanh hơn rõ ràng các runtime PHP còn lại. Tiếp theo là Swoole và OpenSwoole khoảng 63k, AMPHP 57k và ReactPHP 55k.
  - Java trên virtual thread đạt 58,5k, Node.js đạt 21,2k.
  - **Khi mỗi bên chỉ có một nhân**, mọi runtime PHP (57k–67k) đều nhanh hơn rõ ràng Java PT (42,7k), Java VT (23,2k) và Node.js (16,2k).
- **insertOne, 100 thao tác đồng thời:**
  - Các runtime PHP đạt 34k–40k theo trung vị, nhỉnh hơn Java theo trung vị (VT 30,6k, PT 31,8k; khoảng min–max chồng lên nhau).
  - Tất cả đều nhanh hơn rõ ràng Node.js (23,0k).
  - Khi chỉ có một nhân, Swoole và Swow (37,8k–40,8k ở mọi vòng) nhanh hơn rõ ràng Java (25,6k–33,8k).
- **Thao tác tuần tự:**
  - Các runtime PHP ngang Java PT ở findOne có index (14,3k–15,1k).
  - Chúng nhanh hơn rõ ràng Java VT (10,9k) và Node.js (10,0k).
  - Java rõ ràng đứng đầu ở find + duyệt 5000 doc (286 so với 186–201), và Java PT đứng đầu theo trung vị ở find 100 doc.
  - async-mongo đứng đầu theo trung vị ở insertMany.
  - Node.js rõ ràng đứng cuối ở cả hai dòng find.
  - Các dòng phụ thuộc vào server (findOne không index, updateOne, aggregate) thì ai cũng ngang nhau.
- **Java: ở đây platform thread nhanh hơn virtual thread.** Ở findOne đồng thời, PT thắng VT ở mọi vòng (73,5k–84,1k so với 54,7k–64,9k; với một nhân là 40,6k–43,9k so với 19,5k–25,0k). Ở findOne có index chạy tuần tự, PT cũng thắng ở mọi vòng (14,3k–14,9k so với 10,8k–11,1k). insertOne thì ngang nhau.
  - **Lý do:** khi một virtual thread chờ socket, nó rời khỏi carrier thread và bị park. Poller của JDK đánh thức nó, rồi nó được xếp lịch lại lên một carrier. Platform thread thì chỉ đơn giản block trong `read()`. Ở đây mỗi round trip chỉ mất 50–70 µs, nên bước chuyển giao đó chiếm một phần lớn chi phí của mỗi thao tác.
  - **Virtual thread mạnh ở đâu:** nó có lợi khi số tác vụ đồng thời lớn hơn nhiều so với số platform thread có thể tạo (hàng nghìn), không phải ở mức 100.
  - **Không phải do pinning:** từ Java 25, virtual thread không còn bị pin trong khối `synchronized` (JEP 491).
  - **Benchmark trước** đo hai chế độ trong cùng một JVM, lần lượt nhau, và kết luận chúng ngang nhau: chế độ nào chạy sau thì được dùng code JIT đã biên dịch cho chế độ trước. Giờ mỗi chế độ có JVM riêng và cùng một lượt warm-up.
- **Ngân sách CPU.** Với 2 nhân, Java dùng cả hai, còn PHP và Node.js dùng một. Khi chạy thật, PHP và Node.js chạy mỗi nhân một process. Bảng một nhân so sánh các driver trên cùng một nhân.

### Cách đo

| | |
|---|---|
| Máy | Apple M4 (10 nhân), RAM 16 GB; VM Linux của Docker Desktop (aarch64, 8 CPU, 7,7 GB) |
| Cách ly | MongoDB gán cố định vào nhân 0–3, mọi client vào nhân 4–5, hoặc nhân 4 với bảng một nhân (`--cpuset-cpus`); mỗi lúc chỉ chạy một driver. Các container khác trên VM vẫn chạy, phần lớn ở trạng thái rảnh |
| MongoDB | 8.3.17 (`mongo:8`), replica set một node, cache WiredTiger 0,25 GB, giới hạn container 1 GB |
| async-mongo | 1.1.0 trên PHP 8.5.13 (`php:8.5-cli`), OPcache + JIT tracing, `typeMap` mảng |
| Runtime | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v24.24.0 + `mongodb` 7.10.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5.1 (Temurin) + `mongodb-driver-sync` 5.17.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch` |
| Quy trình | Mọi driver có cùng một lượt warm-up không tính giờ: 10.000 thao tác insert+find tuần tự, rồi 20.000 insertOne và 20.000 findOne đồng thời với 100 worker, lượt này đồng thời làm đầy pool. `fsync` + nghỉ 5 giây trước mỗi driver; đổi thứ tự driver qua từng vòng |
| Kiểm tra | Sau mỗi lượt, script đếm số document lượt đó đã ghi và số connection server đã nhận, rồi dừng lại nếu không khớp |

Mỗi lượt chạy PHP chỉ nạp extension của runtime cần đo (Swoole, OpenSwoole và Swow xung đột nhau) và đặt `async_mongo.runtime` theo runtime đó.

### Tự chạy lại

```sh
ROUNDS=5 bench/docker/run.sh                                     # build image, khởi động MongoDB, in bảng kết quả
CLIENT_CPUS=4 ROUNDS=3 DRIVERS="swoole swow amp node java javapt" bench/docker/run.sh   # mỗi client một nhân
docker rm -f amb-mongo && docker network rm amb-net             # dọn dẹp
```

`DRIVERS` để chỉ chạy một phần (`java` là virtual thread, `javapt` là platform thread); `MONGO_CPUS` / `CLIENT_CPUS` để chọn nhân, `MONGO_IMAGE` để chọn server và `PHP_VERSION` để chọn image PHP. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` và `BENCH_SETTLE` dùng giống như bên dưới.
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
