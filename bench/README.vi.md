# Benchmark: async-mongo trên mọi runtime PHP so với Node.js và Java

[English](README.md) · **Tiếng Việt** · [Về README](../README.vi.md)

Hai môi trường, cùng một workload:
1. **[Mọi runtime, trong Linux container](#mọi-runtime-trong-linux-container)** (mới nhất): async-mongo chạy với Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và ở chế độ blocking, cùng driver Node.js và driver Java chính thức. Mỗi driver chạy trong container riêng, chung một mạng Docker, cùng một container MongoDB.
2. **[Máy macOS](#máy-macos-swoole-và-amphp)**: async-mongo với Swoole và AMPHP, Node.js và Java chạy thẳng trên máy Mac, MongoDB chạy trong Docker Desktop.

Mọi con số là **trung vị của nhiều vòng chạy** (5 vòng trong container, 3 vòng trên máy macOS). Thứ tự driver đổi qua từng vòng, và trước mỗi driver server đều được flush rồi cho nghỉ.

## Mọi runtime, trong Linux container

async-mongo 2.0.0 trên mọi runtime, cùng driver Node.js chính thức và driver Java chính thức chạy trên virtual thread và trên platform thread. **Mỗi client được một nhân CPU**: các runtime async của PHP và Node.js chạy một thread, và khi chạy thật thì mỗi nhân một process, nên cho mỗi bên một nhân là so sánh trên cùng ngân sách CPU. [Bảng hai nhân](#hai-nhân-cho-mỗi-client) nằm ở bên dưới.

Bảng ghi trung vị của **5 vòng**, đơn vị ops/s (càng cao càng tốt); dòng nhỏ bên dưới là vòng chậm nhất và nhanh nhất. **Hãy đọc khoảng min–max:** khi khoảng của hai bên chồng lên nhau, chênh lệch giữa hai trung vị chưa được chứng minh.

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 đồng thời | 60,098<br><sub>54.5k–60.9k</sub> | 57,802<br><sub>54.0k–61.1k</sub> | **65,343**<br><sub>62.5k–66.4k</sub> | 53,011<br><sub>49.6k–55.8k</sub> | 49,703<br><sub>41.8k–53.1k</sub> | 14,799<br><sub>14.5k–14.9k</sub> | 17,972<br><sub>16.0k–18.7k</sub> | 23,065<br><sub>21.3k–26.3k</sub> | 33,905<br><sub>31.5k–37.1k</sub> |
| insertOne, 100 đồng thời | 42,661<br><sub>30.6k–44.0k</sub> | 38,500<br><sub>36.3k–41.2k</sub> | 42,063<br><sub>35.5k–43.0k</sub> | 38,120<br><sub>32.5k–40.2k</sub> | 37,785<br><sub>36.8k–40.1k</sub> | 4,527<br><sub>4.4k–4.8k</sub> | 21,055<br><sub>20.2k–21.9k</sub> | 25,830<br><sub>20.5k–30.5k</sub> | 30,079<br><sub>25.2k–30.8k</sub> |
| insertOne, tuần tự | 4,483<br><sub>3.8k–4.6k</sub> | 4,423<br><sub>4.1k–4.6k</sub> | 4,367<br><sub>3.8k–4.7k</sub> | 4,105<br><sub>3.7k–4.3k</sub> | 4,514<br><sub>4.2k–4.5k</sub> | 4,688<br><sub>4.2k–4.9k</sub> | 3,974<br><sub>3.4k–4.1k</sub> | 3,579<br><sub>3.1k–4.4k</sub> | 3,426<br><sub>3.2k–3.8k</sub> |
| findOne không index, tuần tự | 2,886<br><sub>2.6k–3.0k</sub> | 2,939<br><sub>2.9k–3.0k</sub> | 2,960<br><sub>2.4k–3.0k</sub> | 2,805<br><sub>2.6k–2.9k</sub> | 3,040<br><sub>2.9k–3.1k</sub> | 3,057<br><sub>3.0k–3.1k</sub> | 2,786<br><sub>2.6k–2.8k</sub> | 2,886<br><sub>2.8k–3.0k</sub> | 2,711<br><sub>2.7k–2.9k</sub> |
| findOne có index, tuần tự | 14,059<br><sub>12.9k–14.3k</sub> | 14,053<br><sub>13.9k–15.9k</sub> | 14,693<br><sub>14.4k–19.4k</sub> | 11,998<br><sub>11.6k–12.5k</sub> | 14,165<br><sub>13.9k–14.3k</sub> | 15,111<br><sub>14.7k–15.2k</sub> | 9,659<br><sub>9.1k–11.5k</sub> | 12,851<br><sub>12.3k–13.4k</sub> | 14,318<br><sub>13.3k–15.5k</sub> |
| updateOne có index, tuần tự | 1,411<br><sub>721–2.6k</sub> | 1,921<br><sub>1.2k–2.4k</sub> | 1,244<br><sub>857–2.9k</sub> | 2,003<br><sub>1.5k–2.2k</sub> | 2,208<br><sub>1.3k–2.8k</sub> | 1,907<br><sub>721–2.8k</sub> | 1,555<br><sub>872–2.1k</sub> | 1,548<br><sub>954–1.9k</sub> | 1,714<br><sub>1.5k–2.0k</sub> |
| find 100 doc → mảng | 5,220<br><sub>5.2k–5.3k</sub> | 5,119<br><sub>4.2k–5.2k</sub> | 5,334<br><sub>5.2k–5.4k</sub> | 4,877<br><sub>4.7k–4.9k</sub> | 5,185<br><sub>4.2k–5.3k</sub> | 5,398<br><sub>4.5k–5.5k</sub> | 3,242<br><sub>2.6k–3.4k</sub> | 3,504<br><sub>3.1k–4.2k</sub> | 4,763<br><sub>3.7k–5.1k</sub> |
| find + duyệt 5000 doc | 189<br><sub>182–193</sub> | 182<br><sub>160–192</sub> | 174<br><sub>152–186</sub> | 180<br><sub>141–188</sub> | 180<br><sub>153–185</sub> | 178<br><sub>160–189</sub> | 44<br><sub>42–45</sub> | 238<br><sub>186–263</sub> | 264<br><sub>205–289</sub> |
| insertMany 1000 doc | 246<br><sub>205–284</sub> | 260<br><sub>225–292</sub> | 244<br><sub>231–250</sub> | 244<br><sub>226–249</sub> | 225<br><sub>216–249</sub> | 233<br><sub>221–243</sub> | 170<br><sub>164–188</sub> | 175<br><sub>161–215</sub> | 157<br><sub>127–175</sub> |
| aggregate `$match` + `$group` | 240<br><sub>213–253</sub> | 250<br><sub>238–257</sub> | 251<br><sub>247–255</sub> | 249<br><sub>241–255</sub> | 251<br><sub>246–256</sub> | 253<br><sub>241–259</sub> | 236<br><sub>227–246</sub> | 234<br><sub>230–242</sub> | 236<br><sub>228–238</sub> |

- "blocking" là async-mongo không dùng runtime nào (giống php-fpm). Các dòng "đồng thời" của nó chạy lần lượt từng thao tác, để làm mốc.
- **Java VT** chạy toàn bộ benchmark trên virtual thread: các dòng tuần tự trong một virtual thread, các dòng đồng thời mỗi tác vụ một virtual thread mới. Nó chạy với `-Djdk.pollerMode=2`, cấu hình nhanh nhất của nó (xem bên dưới). **Java PT** chạy trên platform thread, các dòng đồng thời dùng một pool cố định 100 thread. Mỗi chế độ chạy trong một JVM riêng.
- **Driver nào cũng dùng một pool 100**, đã được làm đầy trước khi đo. Node.js và Java dùng connection pool của chúng (`maxPoolSize=100`): server đếm được 109 connection mỗi lượt, gồm 100 connection của pool cộng các connection monitoring. async-mongo 2.0 không có connection pool (mỗi server một connection, như ext-mongodb), nên [bench.php](bench.php) giữ một pool 100 đối tượng `Client`, đúng như một ứng dụng sẽ làm: mỗi thao tác lấy một Client, chạy rồi trả lại. Mỗi Client có thêm connection monitoring riêng, nên server đếm được 207–307 connection mỗi lượt (100 cho thao tác, phần còn lại cho monitoring). Chế độ blocking dùng 9. `run.sh` đánh lỗi lượt chạy nào mở quá 110 connection (Node.js, Java) hoặc 310 (PHP).
- Các dòng đồng thời chạy trước, ngay sau warm-up, trên một collection riêng (đã nạp sẵn 5.000 document).
- Độ trễ (p50 / p99) và số liệu từng vòng nằm trong [results-2026-12-v2.0-1core/](results-2026-12-v2.0-1core/).

### Kết quả nói lên điều gì

"Rõ ràng" nghĩa là khoảng min–max không chồng lên nhau: mọi vòng của bên này đều hơn mọi vòng của bên kia. "Theo trung vị" nghĩa là trung vị khác nhau nhưng có vài vòng chồng lên nhau.

- **findOne, 100 thao tác đồng thời:**
  - Mọi runtime PHP (49,7k–65,3k) đều nhanh hơn rõ ràng Java trên platform thread (33,9k), Java trên virtual thread (23,1k) và Node.js (18,0k).
  - Tức là gấp 1,5–1,9 lần Java PT và 2,8–3,6 lần Node.js.
  - Swow rõ ràng đứng đầu trong các runtime (62,5k–66,4k ở mọi vòng).
- **insertOne, 100 thao tác đồng thời:**
  - Mọi runtime PHP (37,8k–42,7k) đều nhanh hơn rõ ràng Java VT (25,8k) và Node.js (21,1k). Chúng cũng nhanh hơn rõ ràng Java PT (30,1k), trừ Swoole chỉ hơn theo trung vị: vòng chậm nhất của nó (30,6k) ngang vòng nhanh nhất của Java PT.
  - Tức là 1,3–1,4 lần Java PT và khoảng gấp đôi Node.js.
- **Thao tác tuần tự:**
  - insertOne: async-mongo 4,1k–4,7k, Node.js 4,0k, Java 3,4k–3,6k.
  - findOne có index: async-mongo 12,0k–15,1k và Java PT 14,3k ngang nhau. Java VT ở mức 12,9k, Node.js chậm hơn rõ ràng ở mức 9,7k.
  - find 100 doc: async-mongo 4,9k–5,4k, hơn Java PT (4,8k) và Java VT (3,5k) theo trung vị, và hơn rõ ràng Node.js (3,2k).
  - Java dẫn ở find + duyệt 5000 doc (238–264 so với 174–189). Java PT dẫn rõ ràng; Java VT dẫn theo trung vị.
  - insertMany: async-mongo 225–260, nhanh hơn rõ ràng Node.js (170) và hơn Java (157–175) theo trung vị.
  - Node.js rõ ràng đứng cuối ở cả hai dòng find.
  - Các dòng phụ thuộc vào server (findOne không index, updateOne, aggregate) thì ai cũng ngang nhau.
- **So với 1.1.0** (connection pool nằm trong driver, cùng benchmark): trung vị của các runtime thấp hơn 4–9% ở findOne đồng thời và 5–13% ở insertOne đồng thời, và với đa số runtime các khoảng min–max không chồng lên nhau. Một phần do pool Client: việc lấy Client là code PHP, và mỗi Client tự giám sát server. Một phần do máy: Java PT, vốn không thay đổi gì, cũng thấp hơn 10% ở findOne so với lượt đo 1.1.0. Thứ hạng vẫn như cũ.
- **Virtual thread của Java:**
  - **Chế độ poller.** Mặc định JDK chạy các socket poller trên platform thread riêng, nên mỗi lần chờ socket phải chuyển qua lại giữa poller thread và carrier thread. Với một nhân, điều đó làm thông lượng đồng thời của virtual thread giảm một nửa. Với `-Djdk.pollerMode=2`, poller là virtual thread chạy trên chính các carrier. Đây là cấu hình được dùng ở đây; với hai nhân thì nó không tạo khác biệt.
  - **Message lớn.** Trong một JVM đã gửi hoặc nhận một message lớn, thông lượng đồng thời của virtual thread trên một nhân tụt từ khoảng 48k xuống khoảng 24k findOne/s và giữ nguyên mức đó. Message lớn ấy có thể là một lệnh `insertMany` 5.000 document hoặc một batch 1.000 document. Platform thread không bị ảnh hưởng.
    - Chúng tôi đã loại trừ GC (số lần young GC như nhau ở hai chế độ), pinning (JFR không ghi nhận sự kiện `VirtualThreadPinned` nào) và buffer cache tạm của NIO (`-Djdk.nio.maxCachedBufferSize` không thay đổi gì). Chúng tôi chưa tìm ra nguyên nhân.
    - Ứng dụng thật luôn có message lớn, nên bảng ghi trạng thái ổn định đó.
    - Trường hợp tốt nhất đo được cho virtual thread, trước khi có message lớn nào, là 48k–50k findOne/s trên một nhân. Con số đó vẫn thấp hơn mọi runtime PHP.
  - **Benchmark trước** đo hai chế độ trong cùng một JVM, lần lượt nhau: chế độ nào chạy sau thì được dùng code JIT đã biên dịch cho chế độ trước. Giờ mỗi chế độ có JVM riêng và cùng một lượt warm-up.

### Hai nhân cho mỗi client

Cùng benchmark đó nhưng mỗi client được **hai nhân** (`CLIENT_CPUS=4-5`). PHP và Node.js vẫn chạy một thread và chỉ dùng một nhân, còn Java chạy thread, JIT và GC trên cả hai, nên bảng này không so sánh trên cùng ngân sách CPU. Trung vị của 5 vòng, đo với async-mongo 1.1.0 và connection pool của nó (`maxPoolSize=100`):

| Workload | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | blocking | Node.js | Java VT | Java PT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 đồng thời | 62,828<br><sub>61.8k–63.4k</sub> | 63,044<br><sub>62.8k–63.3k</sub> | 66,893<br><sub>66.6k–69.0k</sub> | 56,788<br><sub>55.4k–58.4k</sub> | 54,176<br><sub>53.3k–55.1k</sub> | 15,033<br><sub>14.9k–15.1k</sub> | 21,396<br><sub>20.8k–22.2k</sub> | 45,027<br><sub>40.5k–53.8k</sub> | 64,902<br><sub>61.8k–69.5k</sub> |
| insertOne, 100 đồng thời | 45,256<br><sub>43.1k–48.0k</sub> | 46,244<br><sub>43.2k–48.1k</sub> | 46,241<br><sub>43.8k–46.7k</sub> | 43,876<br><sub>34.4k–46.1k</sub> | 43,113<br><sub>37.3k–44.6k</sub> | 5,043<br><sub>4.5k–5.4k</sub> | 23,597<br><sub>22.6k–24.2k</sub> | 34,166<br><sub>31.7k–35.3k</sub> | 33,364<br><sub>31.8k–34.2k</sub> |
| insertOne, tuần tự | 5,162<br><sub>4.8k–5.3k</sub> | 5,077<br><sub>5.0k–5.3k</sub> | 5,314<br><sub>5.2k–5.3k</sub> | 5,164<br><sub>4.8k–5.2k</sub> | 5,163<br><sub>5.1k–5.4k</sub> | 4,966<br><sub>4.6k–5.4k</sub> | 4,460<br><sub>4.3k–4.5k</sub> | 4,390<br><sub>4.1k–4.6k</sub> | 4,659<br><sub>4.6k–4.8k</sub> |
| findOne không index, tuần tự | 3,063<br><sub>2.9k–3.1k</sub> | 3,061<br><sub>3.0k–3.1k</sub> | 3,042<br><sub>2.9k–3.1k</sub> | 3,047<br><sub>3.0k–3.1k</sub> | 3,052<br><sub>3.0k–3.1k</sub> | 3,113<br><sub>3.0k–3.2k</sub> | 2,836<br><sub>2.7k–2.9k</sub> | 2,891<br><sub>2.8k–2.9k</sub> | 3,023<br><sub>2.8k–3.1k</sub> |
| findOne có index, tuần tự | 14,612<br><sub>14.2k–14.8k</sub> | 14,345<br><sub>14.0k–14.7k</sub> | 14,661<br><sub>14.3k–15.1k</sub> | 14,657<br><sub>14.2k–14.9k</sub> | 14,698<br><sub>13.7k–14.8k</sub> | 14,882<br><sub>14.1k–15.1k</sub> | 9,917<br><sub>9.8k–10.1k</sub> | 10,985<br><sub>10.9k–11.2k</sub> | 14,613<br><sub>14.3k–15.0k</sub> |
| updateOne có index, tuần tự | 2,431<br><sub>2.2k–3.1k</sub> | 2,229<br><sub>2.2k–2.8k</sub> | 2,597<br><sub>2.4k–3.1k</sub> | 2,625<br><sub>2.1k–2.7k</sub> | 2,862<br><sub>2.0k–3.1k</sub> | 2,405<br><sub>2.3k–2.8k</sub> | 2,350<br><sub>1.5k–2.6k</sub> | 2,395<br><sub>2.2k–2.5k</sub> | 2,373<br><sub>2.0k–2.6k</sub> |
| find 100 doc → mảng | 5,408<br><sub>5.3k–5.4k</sub> | 5,319<br><sub>5.2k–5.4k</sub> | 5,282<br><sub>5.1k–5.5k</sub> | 5,349<br><sub>4.5k–5.4k</sub> | 5,247<br><sub>5.1k–5.3k</sub> | 5,494<br><sub>5.4k–5.7k</sub> | 3,597<br><sub>3.2k–3.7k</sub> | 4,983<br><sub>4.9k–5.5k</sub> | **6,358**<br><sub>5.9k–6.7k</sub> |
| find + duyệt 5000 doc | 192<br><sub>191–196</sub> | 191<br><sub>188–196</sub> | 190<br><sub>173–195</sub> | 192<br><sub>146–196</sub> | 200<br><sub>177–206</sub> | 190<br><sub>169–194</sub> | 58<br><sub>57–60</sub> | 287<br><sub>274–297</sub> | 281<br><sub>276–306</sub> |
| insertMany 1000 doc | 277<br><sub>269–310</sub> | 266<br><sub>261–293</sub> | 253<br><sub>250–301</sub> | 287<br><sub>224–313</sub> | 277<br><sub>219–295</sub> | 235<br><sub>230–304</sub> | 209<br><sub>191–223</sub> | 251<br><sub>243–267</sub> | 255<br><sub>221–273</sub> |
| aggregate `$match` + `$group` | 256<br><sub>248–260</sub> | 253<br><sub>253–259</sub> | 255<br><sub>246–258</sub> | 249<br><sub>242–257</sub> | 256<br><sub>253–260</sub> | 256<br><sub>255–260</sub> | 241<br><sub>231–245</sub> | 250<br><sub>235–254</sub> | 246<br><sub>233–255</sub> |

- **findOne đồng thời:** có thêm nhân thứ hai, Java trên platform thread đạt 64,9k (61,8k–69,5k). Mức đó ngang Swow (66,9k) và ngang Swoole, OpenSwoole (~63k) chạy một thread. Java trên virtual thread đạt 45,0k.
- **insertOne đồng thời:** các runtime PHP vẫn dẫn Java (43,1k–46,2k so với 33,4k–34,2k), dẫn rõ ràng trừ AMPHP, vốn dẫn theo trung vị.
- **Mở rộng lên nhiều nhân:** một service PHP hay Node.js chạy mỗi nhân một process.
- Số liệu từng vòng nằm trong [results-2026-12-v1.1/](results-2026-12-v1.1/).

### Cách đo

| | |
|---|---|
| Máy | Apple M4 (10 nhân), RAM 16 GB; VM Linux của Docker Desktop (aarch64, 8 CPU, 7,7 GB) |
| Cách ly | MongoDB gán cố định vào nhân 0–3, mọi client vào nhân 4 (nhân 4–5 với bảng hai nhân) bằng `--cpuset-cpus`; mỗi lúc chỉ chạy một driver. Các container khác trên VM vẫn chạy, phần lớn ở trạng thái rảnh |
| MongoDB | 8.3.17 (`mongo:8`), replica set một node, cache WiredTiger 0,25 GB, giới hạn container 1 GB |
| async-mongo | 2.0.0 (bảng một nhân; bảng hai nhân là 1.1.0) trên PHP 8.5.13 (`php:8.5-cli`), OPcache + JIT tracing, `typeMap` mảng |
| Runtime | Swoole 6.2.7, OpenSwoole 26.11.1, Swow 2.2.0, AMPHP 3.1.3 (Revolt 1.1.0), ReactPHP (react/async 4.3.0, event-loop 1.6.0) |
| Node.js | v24.24.0 + `mongodb` 7.10.0, `NODE_ENV=production`, `enableUtf8Validation: false` |
| Java | OpenJDK 25.0.5.1 (Temurin) + `mongodb-driver-sync` 5.17.0, `-Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch`, thêm `-Djdk.pollerMode=2` cho virtual thread |
| Quy trình | Mọi driver có cùng một lượt warm-up không tính giờ: 10.000 thao tác insert+find tuần tự, rồi 20.000 insertOne và 20.000 findOne đồng thời với 100 worker, lượt này đồng thời làm đầy pool. Sau đó đến các dòng đồng thời, rồi các dòng tuần tự. `fsync` + nghỉ 5 giây trước mỗi driver; đổi thứ tự driver qua từng vòng |
| Kiểm tra | Sau mỗi lượt, script đếm số document lượt đó đã ghi và số connection server đã nhận, rồi dừng lại nếu không khớp |

Mỗi lượt chạy PHP chỉ nạp extension của runtime cần đo (Swoole, OpenSwoole và Swow xung đột nhau) và đặt `async_mongo.runtime` theo runtime đó.

**Vì sao Node.js chậm hơn.** Profile CPU của các dòng đồng thời trên một nhân cho thấy Node.js bận 80–96% thời gian. Thời gian đó đi vào driver JavaScript (31–34%), GC (14–19%), BSON (6–13%) và một lời gọi ghi socket cho mỗi thao tác (9–21%). Nó không phải chờ pool hay chờ server. Node.js tốn khoảng 50–60 µs CPU cho mỗi thao tác, async-mongo khoảng 15 µs vì phần BSON, giao thức và pool của nó viết bằng C.

### Tự chạy lại

```sh
CLIENT_CPUS=4 ROUNDS=5 bench/docker/run.sh     # mỗi client một nhân: build image, khởi động MongoDB, in bảng kết quả
ROUNDS=5 bench/docker/run.sh                   # mỗi client hai nhân (mặc định CLIENT_CPUS=4-5)
docker rm -f amb-mongo && docker network rm amb-net    # dọn dẹp
```

`DRIVERS` để chỉ chạy một phần (`java` là virtual thread, `javapt` là platform thread); `MONGO_CPUS` / `CLIENT_CPUS` để chọn nhân, `MONGO_IMAGE` để chọn server và `PHP_VERSION` để chọn image PHP. `BENCH_N`, `BENCH_CONC`, `BENCH_WARMUP` và `BENCH_SETTLE` dùng giống như bên dưới. Để làm thí nghiệm, benchmark Java còn nhận `BENCH_POOL` (kích thước pool khác `BENCH_CONC`), `BENCH_ONLY_CONCURRENT=1` và `BENCH_SEQ=1,3,...` (chọn những dòng tuần tự sẽ chạy).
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
| `BENCH_CONC` | 100 | Mức đồng thời, `maxPoolSize` (Node.js, Java) và kích thước pool Client (PHP) |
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
