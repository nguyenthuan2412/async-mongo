# Benchmark: async-mongo trên mọi runtime PHP so với Node.js và Java

[English](README.md) · **Tiếng Việt** · [Về README](../README.vi.md)

Hai môi trường, cùng một workload:
1. **[Mọi runtime, trong Linux container](#mọi-runtime-trong-linux-container)** (mới nhất): async-mongo chạy với Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và ở chế độ blocking, cùng driver Node.js và driver Java chính thức. Mỗi driver chạy trong container riêng, chung một mạng Docker, cùng một container MongoDB.
2. **[Máy macOS](#máy-macos-swoole-và-amphp)**: async-mongo với Swoole và AMPHP, Node.js và Java chạy thẳng trên máy Mac, MongoDB chạy trong Docker Desktop.

Mọi con số là **trung vị của nhiều vòng chạy** (5 vòng trong container, 3 vòng trên máy macOS). Thứ tự driver đổi qua từng vòng, và trước mỗi driver server đều được flush rồi cho nghỉ.

## Mọi runtime, trong Linux container

async-mongo 1.1.0 trên mọi runtime, cùng driver Node.js chính thức và driver Java chính thức chạy trên virtual thread và trên platform thread. **Mỗi client được một nhân CPU**: các runtime async của PHP và Node.js chạy một thread, và khi chạy thật thì mỗi nhân một process, nên cho mỗi bên một nhân là so sánh trên cùng ngân sách CPU. [Bảng hai nhân](#hai-nhân-cho-mỗi-client) nằm ở bên dưới.

Bảng ghi trung vị của **5 vòng**, đơn vị ops/s (càng cao càng tốt); dòng nhỏ bên dưới là vòng chậm nhất và nhanh nhất. **Hãy đọc khoảng min–max:** khi khoảng của hai bên chồng lên nhau, chênh lệch giữa hai trung vị chưa được chứng minh.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| insertOne, tuần tự | 4,336<br><sub>3.7k–4.6k</sub> | 4,590<br><sub>3.9k–4.8k</sub> | 4,774<br><sub>4.7k–5.2k</sub> | 4,720<br><sub>3.5k–4.9k</sub> | 4,711<br><sub>4.6k–5.0k</sub> | 4,706<br><sub>4.0k–5.1k</sub> | 4,166<br><sub>3.5k–4.5k</sub> | 3,927<br><sub>2.8k–4.2k</sub> | 4,107<br><sub>3.4k–4.2k</sub> |
| findOne không index, tuần tự | 2,952<br><sub>2.7k–3.2k</sub> | 3,000<br><sub>2.9k–3.0k</sub> | 2,980<br><sub>2.9k–3.0k</sub> | 2,913<br><sub>2.7k–3.0k</sub> | 2,980<br><sub>2.9k–3.0k</sub> | 3,035<br><sub>3.0k–3.1k</sub> | 2,816<br><sub>2.3k–2.8k</sub> | 2,882<br><sub>2.7k–3.0k</sub> | 2,766<br><sub>2.6k–3.1k</sub> |
| findOne có index, tuần tự | 14,791<br><sub>13.8k–17.9k</sub> | 14,475<br><sub>13.8k–15.0k</sub> | 14,627<br><sub>14.3k–15.1k</sub> | 14,274<br><sub>13.1k–16.3k</sub> | 14,498<br><sub>14.1k–15.3k</sub> | 15,041<br><sub>15.0k–15.5k</sub> | 9,579<br><sub>8.0k–9.6k</sub> | 13,110<br><sub>11.5k–14.4k</sub> | 13,893<br><sub>12.9k–14.8k</sub> |
| updateOne có index, tuần tự | 2,303<br><sub>1.5k–2.8k</sub> | 2,388<br><sub>2.3k–2.6k</sub> | 2,456<br><sub>2.3k–2.8k</sub> | 1,956<br><sub>1.1k–2.7k</sub> | 1,921<br><sub>1.6k–2.9k</sub> | 2,224<br><sub>2.0k–2.8k</sub> | 1,957<br><sub>1.6k–2.3k</sub> | 1,862<br><sub>1.3k–2.1k</sub> | 1,821<br><sub>1.6k–2.1k</sub> |
| find 100 doc → mảng | 5,338<br><sub>5.1k–5.6k</sub> | 5,440<br><sub>5.1k–5.4k</sub> | 5,422<br><sub>5.3k–5.7k</sub> | 5,358<br><sub>4.9k–5.4k</sub> | 5,371<br><sub>5.0k–5.4k</sub> | 5,507<br><sub>5.3k–5.6k</sub> | 3,336<br><sub>3.0k–3.4k</sub> | 4,302<br><sub>3.4k–4.4k</sub> | 4,456<br><sub>3.6k–4.8k</sub> |
| find + duyệt 5000 doc | 187<br><sub>174–188</sub> | 190<br><sub>180–192</sub> | 197<br><sub>180–200</sub> | 200<br><sub>156–203</sub> | 201<br><sub>197–207</sub> | 200<br><sub>177–202</sub> | 46<br><sub>46–48</sub> | 228<br><sub>199–269</sub> | 237<br><sub>132–286</sub> |
| insertMany 1000 doc | 227<br><sub>203–247</sub> | 238<br><sub>220–249</sub> | 236<br><sub>226–280</sub> | 246<br><sub>219–252</sub> | 279<br><sub>275–294</sub> | 285<br><sub>264–296</sub> | 171<br><sub>168–204</sub> | 135<br><sub>125–140</sub> | 114<br><sub>98–116</sub> |
| aggregate `$match` + `$group` | 253<br><sub>249–260</sub> | 248<br><sub>245–252</sub> | 252<br><sub>250–255</sub> | 247<br><sub>231–263</sub> | 252<br><sub>241–260</sub> | 259<br><sub>253–265</sub> | 242<br><sub>225–246</sub> | 230<br><sub>228–242</sub> | 233<br><sub>217–241</sub> |
| findOne, 100 đồng thời | 62,726<br><sub>57.7k–64.1k</sub> | 62,561<br><sub>55.3k–62.8k</sub> | **67,635**<br><sub>67.5k–68.5k</sub> | 57,225<br><sub>47.6k–58.2k</sub> | 54,490<br><sub>49.4k–55.7k</sub> | 14,662<br><sub>14.6k–14.8k</sub> | 17,319<br><sub>17.0k–17.5k</sub> | 24,552<br><sub>20.8k–29.4k</sub> | 44,730<br><sub>24.6k–45.6k</sub> |
| insertOne, 100 đồng thời | 41,694<br><sub>39.3k–43.4k</sub> | 43,936<br><sub>43.3k–45.0k</sub> | 43,435<br><sub>39.0k–47.7k</sub> | 42,891<br><sub>32.9k–45.2k</sub> | 41,783<br><sub>40.7k–42.8k</sub> | 4,787<br><sub>4.7k–4.9k</sub> | 20,999<br><sub>19.9k–21.7k</sub> | 30,912<br><sub>24.6k–33.8k</sub> | 36,897<br><sub>31.8k–38.2k</sub> |

- "blocking" là async-mongo không dùng runtime nào (giống php-fpm). Các dòng "đồng thời" của nó chạy lần lượt từng thao tác, để làm mốc.
- **Java VT** chạy toàn bộ benchmark trên virtual thread: các dòng tuần tự trong một virtual thread, các dòng đồng thời mỗi tác vụ một virtual thread mới. **Java PT** chạy trên platform thread, các dòng đồng thời dùng một pool cố định 100 thread. Mỗi chế độ chạy trong một JVM riêng.
- **Driver nào cũng dùng connection pool** (`maxPoolSize=100`), và pool đã được làm đầy trước khi đo. Với mọi driver, server đếm được 107–108 connection trong cả lượt chạy: 100 connection của pool cộng các connection monitoring, cho khoảng 60.000 thao tác. Chế độ blocking dùng 8. `run.sh` đánh lỗi lượt chạy nào mở quá 110 connection.
- Độ trễ (p50 / p99) và số liệu từng vòng nằm trong [results-2026-12-v1.1-1core/](results-2026-12-v1.1-1core/).

### Kết quả nói lên điều gì

"Rõ ràng" nghĩa là khoảng min–max không chồng lên nhau: mọi vòng của bên này đều hơn mọi vòng của bên kia. "Theo trung vị" nghĩa là trung vị khác nhau nhưng có vài vòng chồng lên nhau.

- **findOne, 100 thao tác đồng thời:**
  - Mọi runtime PHP (54,5k–67,6k) đều nhanh hơn rõ ràng Java trên platform thread (44,7k), Java trên virtual thread (24,6k) và Node.js (17,3k).
  - Tức là gấp 1,2–1,5 lần Java PT và 3,1–3,9 lần Node.js.
  - Swow rõ ràng đứng đầu trong các runtime (67,5k–68,5k ở mọi vòng).
- **insertOne, 100 thao tác đồng thời:**
  - Các runtime PHP đạt 41,7k–43,9k, so với Java PT 36,9k, Java VT 30,9k và Node.js 21,0k (khoảng gấp đôi).
  - Swoole, OpenSwoole, Swow và ReactPHP nhanh hơn rõ ràng Java; AMPHP nhanh hơn theo trung vị.
- **Thao tác tuần tự:**
  - async-mongo nhanh hơn rõ ràng Java và Node.js ở find 100 doc (5,3k–5,5k so với 4,3k–4,5k và 3,3k).
  - Ở insertMany, nó nhanh hơn rõ ràng Java (227–285 so với 114–135), và nhanh hơn Node.js (171) theo trung vị.
  - Ở findOne có index, nó dẫn Java theo trung vị (14,3k–15,0k so với PT 13,9k và VT 13,1k) và nhanh hơn rõ ràng Node.js (9,6k).
  - Java dẫn theo trung vị ở find + duyệt 5000 doc (228–237 so với 187–201).
  - Node.js rõ ràng đứng cuối ở cả hai dòng find.
  - Các dòng phụ thuộc vào server (findOne không index, updateOne, aggregate) thì ai cũng ngang nhau.
- **Java: ở đây platform thread nhanh hơn virtual thread,** ở findOne đồng thời (44,7k so với 24,6k theo trung vị) và insertOne (36,9k so với 30,9k).
  - **Lý do:** khi một virtual thread chờ socket, nó rời khỏi carrier thread và bị park. Poller của JDK đánh thức nó, rồi nó được xếp lịch lại lên một carrier. Platform thread thì chỉ đơn giản block trong `read()`. Ở đây mỗi round trip chỉ mất 50–70 µs, nên bước chuyển giao đó chiếm một phần lớn chi phí của mỗi thao tác.
  - **Virtual thread mạnh ở đâu:** nó có lợi khi số tác vụ đồng thời lớn hơn nhiều so với số platform thread có thể tạo (hàng nghìn), không phải ở mức 100.
  - **Không phải do pinning:** từ Java 25, virtual thread không còn bị pin trong khối `synchronized` (JEP 491).
  - **Benchmark trước** đo hai chế độ trong cùng một JVM, lần lượt nhau, và kết luận chúng ngang nhau: chế độ nào chạy sau thì được dùng code JIT đã biên dịch cho chế độ trước. Giờ mỗi chế độ có JVM riêng và cùng một lượt warm-up.

### Hai nhân cho mỗi client

Cùng benchmark đó nhưng mỗi client được **hai nhân** (`CLIENT_CPUS=4-5`). PHP và Node.js vẫn chạy một thread và chỉ dùng một nhân, còn Java chạy thread, JIT và GC trên cả hai, nên bảng này không so sánh trên cùng ngân sách CPU. Trung vị của 5 vòng:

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

- Có thêm nhân thứ hai, Java trên platform thread đạt 80,1k ở findOne đồng thời (73,5k–84,1k), vượt mọi runtime PHP chạy một thread (Swow 67,4k). Java trên virtual thread đạt 58,5k.
- Ở insertOne đồng thời, các runtime PHP vẫn dẫn Java theo trung vị (34k–40k so với 30,6k–31,8k).
- Để dùng thêm nhân, một service PHP hay Node.js chạy mỗi nhân một process.
- Số liệu từng vòng nằm trong [results-2026-12-v1.1/](results-2026-12-v1.1/).

### Cách đo

| | |
|---|---|
| Máy | Apple M4 (10 nhân), RAM 16 GB; VM Linux của Docker Desktop (aarch64, 8 CPU, 7,7 GB) |
| Cách ly | MongoDB gán cố định vào nhân 0–3, mọi client vào nhân 4 (nhân 4–5 với bảng hai nhân) bằng `--cpuset-cpus`; mỗi lúc chỉ chạy một driver. Các container khác trên VM vẫn chạy, phần lớn ở trạng thái rảnh |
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
CLIENT_CPUS=4 ROUNDS=5 bench/docker/run.sh     # mỗi client một nhân: build image, khởi động MongoDB, in bảng kết quả
ROUNDS=5 bench/docker/run.sh                   # mỗi client hai nhân (mặc định CLIENT_CPUS=4-5)
docker rm -f amb-mongo && docker network rm amb-net    # dọn dẹp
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
