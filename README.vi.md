<div align="center">

# async-mongo

**Driver MongoDB non-blocking cho PHP, viết bằng C. Chạy được với Swoole, OpenSwoole, Swow, AMPHP và ReactPHP.**

[![CI](https://github.com/nguyenthuan2412/async-mongo/actions/workflows/ci.yml/badge.svg)](https://github.com/nguyenthuan2412/async-mongo/actions/workflows/ci.yml)
![PHP](https://img.shields.io/badge/PHP-8.1%2B-777bb4)
![MongoDB](https://img.shields.io/badge/MongoDB-7.x%20%7C%208.x-47a248)
![License](https://img.shields.io/badge/license-MIT-blue)

[English](README.md) · **Tiếng Việt** · [Hướng dẫn sử dụng](docs/guide.vi.md)

</div>

---

async-mongo mang đầy đủ tính năng của MongoDB vào ứng dụng PHP mà không làm nghẽn event loop. Mỗi lần đọc/ghi socket
đều nhường cho các coroutine hoặc fiber khác của runtime bạn đang dùng, nên một worker có thể chạy hàng nghìn query cùng lúc.
Runtime được nhận diện tự động:

| Runtime | Cách chờ I/O |
|---|---|
| **Swoole** 5.1 / 6.x, **OpenSwoole** 22+ | coroutine hook (`Runtime::enableCoroutine`, `hook_flags`) |
| **Swow** 1.x / 2.x | stream hook của Swow (luôn bật) |
| **AMPHP v3** (event loop Revolt) | socket non-blocking + `EventLoop::onReadable/onWritable`, tạm dừng fiber |
| **ReactPHP** với `react/async` 4 | socket non-blocking + `Loop::addReadStream/addWriteStream`, `React\Async\await()` |
| không có (php-fpm, CLI) | I/O blocking thông thường, như ext-mongodb; với php-fpm connection được giữ qua các request |

API giống bộ chính thức của PHP tới từng class. Nếu bạn đã quen `ext-mongodb` và `mongodb/mongodb` thì dùng async-mongo được ngay.

| Bộ chính thức của PHP | async-mongo |
|---|---|
| `MongoDB\Driver\*`, `MongoDB\BSON\*` (ext-mongodb) | `AsyncMongo\Driver\*`, `AsyncMongo\BSON\*` (C) |
| `MongoDB\Client`, `Database`, `Collection`, `GridFS\Bucket`, `Operation\*`, `Model\*` (mongodb/mongodb) | `AsyncMongo\Client`, … (PHP, **nhúng sẵn trong extension**) |

Chỉ cần đúng một file `async_mongo.so`. Không cần ext-mongodb, libmongoc/libbson hay package Composer nào.

## Mục lục

- [Vì sao cần async-mongo](#vì-sao-cần-async-mongo)
- [Yêu cầu](#yêu-cầu)
- [Cài đặt](#cài-đặt): [PIE](#bằng-pie-khuyên-dùng) · [PECL](#bằng-pecl) · [từ source](#build-từ-source) · [Docker](#docker)
- [Bắt đầu nhanh](#bắt-đầu-nhanh)
- [Các runtime async](#các-runtime-async) — [Swoole / OpenSwoole](#swoole-và-openswoole) · [Swow](#swow) · [AMPHP](#amphp-v3-revolt) · [ReactPHP](#reactphp)
- [Tính năng](#tính-năng)
- [Connection pool](#connection-pool) — [thiết lập](#thiết-lập) · [tuỳ chọn](#tuỳ-chọn-của-pool) · [kích thước](#chọn-kích-thước-pool) · [sự cố](#khi-pool-đầy-hoặc-server-gặp-sự-cố) · [giám sát](#giám-sát-pool)
- [PHP-FPM và các web server khác](#php-fpm-và-các-web-server-khác)
- [Xác thực](#xác-thực)
- [Mã hoá field phía client](#mã-hoá-field-phía-client)
- [Cấu hình](#cấu-hình)
- [Hiệu năng](#hiệu-năng)
- [Test](#test)
- [Hạn chế](#hạn-chế)
- [Hướng dẫn sử dụng chi tiết](docs/guide.vi.md)
- [Giấy phép](#giấy-phép)

## Vì sao cần async-mongo

Driver chính thức được xây trên libmongoc. libmongoc tự chờ socket bằng `poll()` trên file descriptor gốc, nên khi chạy trong coroutine hay fiber
nó chặn cả worker. Nó cũng không chịu được việc bị chuyển ngữ cảnh giữa chừng một thao tác.

async-mongo tự viết toàn bộ driver bằng C: BSON, giao thức OP_MSG, xác thực, dò và theo dõi server, quản lý connection và cursor.
Socket là PHP stream: các runtime coroutine hook chúng, còn với event loop dùng fiber (AMPHP, ReactPHP) driver tự chuyển
socket sang non-blocking và chờ qua event loop.

- **Trong coroutine hoặc fiber**: I/O không chặn, việc nền (theo dõi server) chạy thành task riêng.
- **Không có runtime** (php-fpm, script CLI): chạy đồng bộ như một driver bình thường, và với php-fpm thì giữ connection
  từ request này sang request sau.

## Yêu cầu

| | |
|---|---|
| PHP | 8.1 trở lên, bản NTS (không hỗ trợ ZTS). CI chạy PHP 8.1 đến 8.6. Trên PHP 8.6, Swoole, OpenSwoole và Swow chưa có bản release, nên phần được test ở đó là chế độ blocking, AMPHP và ReactPHP. Image Docker chính thức `php:8.6` chỉ có bản ZTS: hãy tự build PHP NTS hoặc dùng gói của distro |
| Hệ điều hành | Linux, macOS (x86_64 và arm64) |
| MongoDB | 4.4 trở lên: replica set, sharded cluster, server đơn, load balancer (5.0+). CI chạy unified spec test với MongoDB 4.4, 5.0, 6.0, 7.0, 8.0 và 9.0 |
| Runtime async (không bắt buộc) | Swoole 5.1 / 6.x, OpenSwoole 22+, Swow 1.x / 2.x, AMPHP v3 (`amphp/amp`) hoặc ReactPHP (`react/async` 4). Muốn dùng TLS với Swoole / OpenSwoole thì extension phải được build kèm OpenSSL: `pecl install -D 'enable-openssl="yes"' swoole` |
| zlib | bắt buộc |
| Tuỳ chọn | `ext-intl` (SASLprep cho mật khẩu có ký tự ngoài ASCII), `ext-zstd` (nén zstd), MIT Kerberos (GSSAPI), libmongocrypt ≥ 1.8 (CSFLE / Queryable Encryption; cần 1.13+ cho retry KMS, `keyExpirationMS`, `$lookup` và `bulkWrite` của client có mã hoá) |

## Cài đặt

### Bằng PIE (khuyên dùng)

[PIE](https://github.com/php/pie) là công cụ cài extension chính thức của PHP. Nó tự build extension và bật trong `php.ini` giúp bạn.

```sh
pie install nguyenthuan2412/async-mongo
```

Muốn bật các tính năng tuỳ chọn thì thêm cờ tương ứng. Các cờ này cần những thư viện liệt kê ở mục [Yêu cầu](#yêu-cầu).

```sh
pie install nguyenthuan2412/async-mongo --with-async-mongo-gssapi --with-async-mongo-mongocrypt
```

<details>
<summary>Cài thẳng từ GitHub (khi package chưa lên Packagist, hoặc muốn dùng bản đang phát triển)</summary>

```sh
pie repository:add vcs https://github.com/nguyenthuan2412/async-mongo
pie install nguyenthuan2412/async-mongo:dev-main
```
</details>

### Bằng PECL

```sh
# từ file release trên GitHub
pecl install https://github.com/nguyenthuan2412/async-mongo/releases/download/v1.0.0/async_mongo-1.0.0.tgz

# từ file đã tải về
pecl install async_mongo-1.0.0.tgz
```

PECL sẽ hỏi có bật Kerberos và libmongocrypt không. Cứ Enter để giữ `auto`: thư viện nào đã cài trên máy thì tự được bật.
Sau đó thêm extension vào `php.ini`:

```ini
extension=async_mongo
```

### Build từ source

```sh
git clone https://github.com/nguyenthuan2412/async-mongo.git && cd async-mongo
./build.sh                                   # phpize + configure + make
sudo make install
echo "extension=async_mongo" | sudo tee "$(php -r 'echo PHP_CONFIG_FILE_SCAN_DIR;')/50-async_mongo.ini"
```

Tuỳ chọn khi build (đều không bắt buộc; `auto` tự bật tính năng nếu tìm thấy thư viện):

| Tuỳ chọn | Cần | Bật tính năng |
|---|---|---|
| `--with-async-mongo-gssapi[=DIR]` | MIT Kerberos (`libkrb5-dev`, `brew install krb5`) | `authMechanism=GSSAPI` |
| `--with-async-mongo-mongocrypt[=DIR]` | libmongocrypt ≥ 1.8, nên dùng 1.13+ (tìm qua pkg-config hoặc truyền prefix) | `ClientEncryption`, `autoEncryption` |

```sh
./build.sh --with-async-mongo-gssapi --with-async-mongo-mongocrypt=/opt/libmongocrypt
```

Kiểm tra đã cài thành công chưa:

```sh
php --ri async_mongo
```

### Docker

`Dockerfile` đi kèm build sẵn PHP 8.3 với Swoole, async-mongo, zstd, intl, Kerberos, libmongocrypt và crypt_shared:

```sh
docker build -t async-mongo .
```

## Bắt đầu nhanh

Ví dụ dưới dùng Swoole; phần [Các runtime async](#các-runtime-async) có cách viết tương ứng cho OpenSwoole, Swow, AMPHP và ReactPHP.
Không có runtime thì phần code trong `Co\run()` chạy như PHP đồng bộ bình thường.

```php
<?php
use AsyncMongo\Client;
use AsyncMongo\Operation\FindOneAndUpdate;

Co\run(function () {
    $client = new Client('mongodb://localhost:27017/?replicaSet=rs0');
    $users  = $client->selectCollection('app', 'users');

    // Thêm
    $id = $users->insertOne(['name' => 'An', 'age' => 30])->getInsertedId();

    // Đọc
    $an = $users->findOne(['_id' => $id]);           // BSONDocument: $an->name hoặc $an['name']
    foreach ($users->find(['age' => ['$gte' => 18]], ['sort' => ['age' => -1], 'limit' => 10]) as $user) {
        echo $user->name, PHP_EOL;
    }

    // Sửa
    $users->updateOne(['_id' => $id], ['$inc' => ['age' => 1]]);
    $after = $users->findOneAndUpdate(
        ['_id' => $id],
        ['$set' => ['vip' => true]],
        ['returnDocument' => FindOneAndUpdate::RETURN_DOCUMENT_AFTER],
    );

    // Transaction
    $session = $client->startSession();
    $session->withTransaction(function ($session) use ($users) {
        $users->updateOne(['name' => 'An'], ['$set' => ['level' => 2]], ['session' => $session]);
    });

    // Các query chạy song song: 10 coroutine dưới đây dùng chung một worker
    for ($i = 0; $i < 10; $i++) {
        go(fn () => $users->countDocuments(['age' => ['$gt' => $i]]));
    }
});
```

Code viết cho `mongodb/mongodb` thường chỉ cần đổi namespace `MongoDB\` thành `AsyncMongo\` là chạy.

📖 **[Hướng dẫn sử dụng](docs/guide.vi.md) giải thích chi tiết từng chủ đề.** Tài liệu đi từ kết nối, truy vấn tới transaction, change stream, GridFS, xử lý lỗi, chạy song song và khắc phục sự cố.

## Các runtime async

Cùng một đoạn code chạy được ở mọi nơi, chỉ khác cách bạn khởi động công việc song song. Một `Client` dùng chung an toàn
giữa các coroutine và fiber. Các thao tác song song dùng connection riêng (tối đa `maxPoolSize`, mặc định 100), nên hãy
tạo một `Client` cho mỗi process hoặc worker rồi dùng lại. Nếu bạn quản lý connection bằng thư viện pool bên ngoài, hãy
đặt `maxPoolSize=1` cho mỗi `Client` trong pool.

### Swoole và OpenSwoole

Bật runtime hook (`SWOOLE_HOOK_ALL`, hoặc ít nhất TCP / SSL / UNIX) và tạo client trong `workerStart`:

```php
$server = new Swoole\Http\Server('0.0.0.0', 9501);
$server->set(['worker_num' => 4, 'hook_flags' => SWOOLE_HOOK_ALL]);

$server->on('workerStart', function () use (&$client) {
    $client = new AsyncMongo\Client('mongodb://localhost:27017');
});

$server->on('request', function ($request, $response) use (&$client) {
    $doc = $client->selectCollection('app', 'users')->findOne(['_id' => (int) ($request->get['id'] ?? 0)]);
    $response->header('Content-Type', 'application/json');
    $response->end(json_encode($doc));
});

$server->start();
```

Với OpenSwoole dùng `OpenSwoole\Runtime::enableCoroutine(OpenSwoole\Runtime::HOOK_ALL)` hoặc cùng `hook_flags` như trên.
Nếu một thao tác chạy trong coroutine mà hook cho transport của nó đang tắt, extension cảnh báo một lần
(`async_mongo.warn_blocking`). Xem thêm [examples/http_server.php](examples/http_server.php).

### Swow

Swow hook PHP stream ngay khi được nạp, và script chính cũng là một coroutine:

```php
$client = new AsyncMongo\Client('mongodb://localhost:27017');
$users = $client->selectCollection('app', 'users');
$wg = new Swow\Sync\WaitGroup();
foreach ([1, 2, 3] as $id) {
    $wg->add();
    Swow\Coroutine::run(function () use ($users, $id, $wg) {
        var_dump($users->findOne(['_id' => $id]));
        $wg->done();
    });
}
$wg->wait();
```

### AMPHP v3 (Revolt)

```php
use function Amp\async;
use function Amp\Future\await;

$client = new AsyncMongo\Client('mongodb://localhost:27017');
$users = $client->selectCollection('app', 'users');

[$an, $binh, $count] = await([
    async(fn () => $users->findOne(['name' => 'An'])),
    async(fn () => $users->findOne(['name' => 'Bình'])),
    async(fn () => $users->countDocuments()),
]);
```

Chạy được với `amphp/http-server` và mọi thư viện dùng event loop Revolt. Lệnh gọi từ `{main}` sẽ chạy event loop trong
lúc chờ, nên các fiber khác vẫn tiếp tục chạy.

### ReactPHP

Dùng [`react/async`](https://github.com/reactphp/async) 4 (fiber):

```php
use function React\Async\async;
use function React\Async\await;

$client = new AsyncMongo\Client('mongodb://localhost:27017');
$users = $client->selectCollection('app', 'users');

$http = new React\Http\HttpServer(async(function (Psr\Http\Message\ServerRequestInterface $request) use ($users) {
    $doc = $users->findOne(['_id' => (int) ($request->getQueryParams()['id'] ?? 0)]);
    return React\Http\Message\Response::json($doc);
}));
$http->listen(new React\Socket\SocketServer('0.0.0.0:8080'));
```

Lệnh gọi driver phải nằm trong `async()` (hoặc ở `{main}`, khi đó event loop được chạy trong lúc chờ).

### Chọn runtime thủ công

`async_mongo.runtime` (mặc định `auto`) có thể ép dùng `swoole`, `openswoole`, `swow`, `revolt`, `react` hoặc `blocking`.
Chế độ tự nhận diện chạy ở mỗi lần gọi và chọn theo thứ tự:
1. coroutine Swoole / OpenSwoole;
2. Swow, trừ khi code đang chạy trong một PHP Fiber và có AMPHP / ReactPHP (code đó thuộc về event loop);
3. khi cài cả AMPHP và ReactPHP: event loop đã tạo ra Fiber hiện tại (`Amp\async()` hay `React\Async\async()`);
4. event loop đang được dùng (Revolt rồi tới React);
5. loại đã cài (`amphp/amp` rồi tới `react/async`).

Nếu cài cả AMPHP lẫn ReactPHP mà bạn dùng ReactPHP, hãy đặt `ini_set('async_mongo.runtime', 'react')`.

## Tính năng

**Tầng driver (C)**
- `Manager` và `Server`: `executeCommand`, `executeRead/Write/ReadWriteCommand`, `executeQuery`, `executeBulkWrite`, `executeBulkWriteCommand` (MongoDB 8).
- `Cursor` có `setTypeMap`; `Session` có transaction và `withTransaction`.
- `ReadPreference`, `ReadConcern`, `WriteConcern`, `ServerApi`, `ServerDescription`, `TopologyDescription`.
- Giám sát bằng `CommandSubscriber`, `SDAMSubscriber`, `ConnectionPoolSubscriber` với đầy đủ event, cùng hệ exception `AsyncMongo\Driver\Exception\*`.

**BSON (C)**
- Đủ mọi kiểu BSON (`ObjectId`, `UTCDateTime`, `Binary`, `Decimal128`, `Int64`, `Timestamp`, `Regex`, `Javascript`, `MinKey`, `MaxKey`) và `Document` / `PackedArray`.
- Extended JSON (canonical và relaxed), `Serializable` / `Unserializable` / `Persistable`, cùng typeMap (root, document, array, fieldPaths).

**Library (PHP nhúng sẵn, API của mongodb/mongodb)**
- `Client`, `Database`, `Collection`: CRUD, bulkWrite, aggregate, countDocuments, distinct, findOneAndX, index và search index, explain, watch.
- `ChangeStream` tự nối lại khi lỗi, `GridFS\Bucket` kèm stream wrapper `gridfs://`, và `ClientBulkWrite`.
- Ngoài API của mongodb/mongodb: `Database::runCursorCommand()` (chạy mọi command trả về cursor, duyệt tiếp bằng `getMore`; `batchSize`, `maxTimeMS`, `comment` và `cursorType` áp cho các lần getMore), `Collection::listIndexNames()`, `Database::listCollectionObjects()`, `Client::listDatabaseObjects()`, và `Session::getSnapshotTime()` cùng tuỳ chọn session `snapshotTime` (đọc snapshot tại một cluster time cho trước).
- `Operation\*` và `Model\*`.

**Kết nối**
- URI `mongodb://` và `mongodb+srv://`. `mongodb+srv://` theo spec Initial DNS Seedlist Discovery: hostname DNS trả về được chuẩn hoá (tên quốc tế chuyển sang dạng A-label, chữ thường) và kiểm tra từng label, TXT record chỉ được đặt `authSource`, `replicaSet` và `loadBalanced`; hỗ trợ `srvServiceName`, `srvMaxHosts`, `srvAllowedHostsSuffix` và driver option `srvHostValidator` (một callable nhận từng hostname và trả về `true` hoặc `false`). Với mongos, SRV record được tra lại khi hết TTL (cách nhau ít nhất 60 giây) và topology đi theo các record đó. **CẢNH BÁO: `srvAllowedHostsSuffix` và `srvHostValidator` thay đổi cách kiểm tra hostname của SRV; dùng sai có thể tạo lỗ hổng bảo mật.** Việc tra DNS dùng `dns_get_record()` của PHP, hàm này chặn worker trong lúc chạy.
- Server đơn, replica set, sharded cluster và chế độ load balanced.
- Read preference có tags, `maxStalenessSeconds` và cửa sổ độ trễ.
- Retryable read/write, tự thử lại có giãn cách khi server quá tải (Client Backpressure: `maxAdaptiveRetries`, `enableOverloadRetargeting`), causal consistency, snapshot session, `timeoutMS` (CSOT), Stable API, ghi không chờ phản hồi bằng `moreToCome`.
- Nén zlib, zstd, snappy; TLS; SOCKS5 proxy.
- Theo dõi topology bằng coroutine chạy nền, nên request không bao giờ phải chờ heartbeat. Việc dò topology tuân theo đặc tả SDAM (nhận ra primary cũ qua `setVersion` / `electionId`, `topologyVersion`, kiểm tra wire version).
- [Connection pool](#connection-pool) cho từng server theo đặc tả CMAP: `maxPoolSize`, `minPoolSize`, `maxConnecting`, `maxIdleTimeMS`, `waitQueueTimeoutMS`, hàng đợi công bằng và event của pool.
- [Giữ connection qua các request](#php-fpm-và-các-web-server-khác) với php-fpm, Apache và `php -S`.

## Connection pool

async-mongo giữ sẵn một pool các connection đang mở tới từng server MongoDB và dùng lại chúng cho các thao tác tiếp theo.
Bạn không phải tự tạo hay quản lý pool: nó nằm sẵn trong client. Phần này hướng dẫn cách thiết lập cho từng môi trường,
cách chọn kích thước pool, chuyện gì xảy ra khi pool hết connection, và cách theo dõi pool.

Pool làm theo [đặc tả Connection Monitoring and Pooling](https://github.com/mongodb/specifications/blob/master/source/connection-monitoring-and-pooling/connection-monitoring-and-pooling.md)
của MongoDB, cũng là đặc tả mà các driver chính thức làm theo. Pool qua đủ 33 bài test của đặc tả này.

### Thiết lập

Ở môi trường nào cũng chung một nguyên tắc: **mỗi process tạo một client rồi dùng chung**. Client dùng an toàn từ bao
nhiêu coroutine hay fiber cùng lúc cũng được. Mỗi thao tác mượn một connection từ pool và trả lại khi xong, kể cả khi
lỗi: không có hàm `release()` nào phải gọi, và cursor hay transaction không giữ connection giữa các round trip (chi tiết
và công thức: [hướng dẫn, mục 18](docs/guide.vi.md#18-dùng-connection-pool-trong-thực-tế)).

**Swoole, OpenSwoole, Swow.** Tạo client khi worker khởi động và giữ nó suốt vòng đời của worker:

```php
$server = new Swoole\Http\Server('0.0.0.0', 9501);
$server->set(['worker_num' => 8, 'hook_flags' => SWOOLE_HOOK_ALL]);

$server->on('workerStart', function () {
    $GLOBALS['mongo'] = new AsyncMongo\Client(getenv('MONGODB_URI'), [
        'maxPoolSize' => 50,   // tối đa 50 connection tới mỗi server MongoDB trong worker này
        'minPoolSize' => 5,    // giữ sẵn 5 connection để request đầu tiên không phải chờ handshake
    ]);
});

$server->on('request', function ($request, $response) {
    $user = $GLOBALS['mongo']->app->users->findOne(['_id' => (int) $request->get['id']]);
    $response->end(json_encode($user));
});

$server->start();
```

**AMPHP và ReactPHP.** Tạo client một lần trước khi event loop bắt đầu nhận request, rồi truyền nó cho những chỗ cần
dùng. Mọi fiber dùng chung một pool.

**PHP-FPM, Apache `mod_php`.** Tạo client ở đâu tiện thì tạo, kể cả ở mỗi request. Connection được giữ lại trong worker
process giữa các request, xem [PHP-FPM và các web server khác](#php-fpm-và-các-web-server-khác).

**Nên tránh:**

- *Tạo client cho mỗi coroutine hoặc mỗi request trong server chạy lâu.* Mỗi client mới tự mở connection riêng và dò lại
  topology từ đầu, vừa chậm vừa để lại connection thừa.
- *Bọc client trong một thư viện connection pool* (ví dụ `Swoole\ConnectionPool`). Bản thân client đã là pool. Nếu
  framework bắt buộc phải có, hãy đặt `maxPoolSize=1` cho mỗi client trong pool đó.
- *Tạo client trước `$server->start()`.* Vẫn chạy được (mỗi worker bỏ phần thừa hưởng và tự mở connection riêng), nhưng
  chẳng được lợi gì. Hãy tạo trong `workerStart`.

### Tuỳ chọn của pool

Đặt trong connection string (`?maxPoolSize=50`) hoặc trong mảng `$uriOptions`:

| Tuỳ chọn | Mặc định | Tác dụng | Khi nào nên đổi |
|---|---|---|---|
| `maxPoolSize` | `100` | Số connection tối đa tới mỗi server, tính cả đang dùng, đang rảnh và đang mở. `0` là không giới hạn. | Xem [Chọn kích thước pool](#chọn-kích-thước-pool). |
| `minPoolSize` | `0` | Số connection tới mỗi server được mở sẵn và giữ lại. | Đặt vài cái (5–10) cho dịch vụ cần độ trễ thấp, để worker mới khởi động không phải chờ handshake ở những request đầu. Chỉ áp dụng cho runtime coroutine/fiber. |
| `maxIdleTimeMS` | `0` (không bao giờ) | Đóng connection rảnh lâu hơn mức này. | Đặt thấp hơn idle timeout của firewall, NAT gateway hay proxy nằm giữa bạn và MongoDB (ví dụ `60000`), để pool không đưa ra connection đã bị cắt ngầm. |
| `waitQueueTimeoutMS` | `serverSelectionTimeoutMS` (30 giây) | Thời gian tối đa một thao tác được chờ connection trống khi pool đầy. | Với dịch vụ web nên hạ xuống (ví dụ `2000`) để báo lỗi sớm thay vì để request dồn ứ. |
| `maxConnecting` | `2` | Số connection tối đa tới mỗi server được mở cùng lúc. | Hiếm khi cần đổi. Nó bảo vệ server khỏi một loạt handshake dồn dập khi nhiều request đến cùng lúc. |

Nếu bạn dùng `timeoutMS` thì nó giới hạn toàn bộ thao tác, tính cả thời gian chờ connection. Khi đã đặt `timeoutMS`
thì nó được dùng thay cho `waitQueueTimeoutMS`.

`timeoutMS` (client-side operations timeout) có thể đặt trong URI, làm tuỳ chọn của `Database`, `Collection` hoặc
`GridFS\Bucket`, làm `defaultTimeoutMS` của session, và cho từng thao tác; giá trị ở gần nhất được dùng, `0` là không
giới hạn. Read/write retryable được thử lại cho đến khi hết hạn, và các tuỳ chọn cũ `maxTimeMS`, `wTimeoutMS`,
`socketTimeoutMS` bị bỏ qua khi đã đặt nó. Với cursor, `timeoutMode` chọn phạm vi áp dụng: `cursorLifetime` (mặc định:
cả cursor lẫn mọi lần `getMore`) hoặc `iteration` (từng batch, mặc định của tailable cursor và change stream).
`withTransaction()` chạy trong một `timeoutMS` duy nhất. Thao tác GridFS không nhận `timeoutMS` riêng từng lần gọi: mỗi
command của nó dùng giá trị của bucket.

```php
$users = $client->selectCollection('app', 'users', ['timeoutMS' => 2000]);
$users->findOne(['_id' => $id]);                                  // trong 2 s, tính cả các lần retry
$cursor = $users->find([], ['timeoutMS' => 500, 'timeoutMode' => 'iteration']);   // 500 ms mỗi batch
```

```php
$client = new AsyncMongo\Client(
    'mongodb://db1,db2,db3/?replicaSet=rs0&maxPoolSize=50&minPoolSize=5&maxIdleTimeMS=60000&waitQueueTimeoutMS=2000'
);
```

### Chọn kích thước pool

Mỗi connection chỉ chạy một thao tác tại một thời điểm. Vì vậy `maxPoolSize` chính là số thao tác một process chạy được
trên một server **cùng một lúc**. Khi số thao tác đang chạy vượt mức đó, các thao tác dư sẽ xếp hàng chờ connection
trống, và được phục vụ theo đúng thứ tự đến.

1. **Ước lượng mức song song.** Lúc cao điểm, một worker có bao nhiêu thao tác MongoDB chạy cùng lúc? Một worker Swoole
   phục vụ 200 request song song, mỗi request mỗi lúc chạy một query, cần tối đa 200; thực tế thường cần ít hơn nhiều,
   vì query chỉ mất cỡ một mili giây còn request dành phần lớn thời gian cho việc khác.
2. **Kiểm tra tổng số.** Server sẽ thấy khoảng `số process × maxPoolSize` connection (trên mỗi thành viên replica set có
   nhận truy vấn), cộng thêm mỗi process một connection giám sát cho mỗi server. 16 worker với `maxPoolSize=50` có thể mở
   tới 800 connection vào primary. Hãy giữ con số này thấp hơn nhiều so với giới hạn server cho phép; MongoDB Atlas đặt
   giới hạn connection theo từng gói cluster, và connection nào cũng tốn bộ nhớ phía server.
3. **Theo dõi khi chạy thật.** Nếu thao tác hay phải chờ (`waitQueue` lớn hơn 0 trong [thống kê pool](#giám-sát-pool))
   trong khi server vẫn rảnh, hãy tăng `maxPoolSize`. Nếu server đã quá tải thì tăng pool không giúp gì, hãy giảm mức
   song song.

Mặc định 100 là điểm khởi đầu hợp lý cho một server coroutine đơn lẻ. Nếu chạy nhiều worker, hãy bắt đầu thấp hơn
(20–50) rồi điều chỉnh theo số đo thực tế.

### Khi pool đầy hoặc server gặp sự cố

| Tình huống | Bạn nhận được | Có tự retry không? |
|---|---|---|
| Mọi connection đều bận suốt `waitQueueTimeoutMS` | `ConnectionTimeoutException`: *Timed out while checking out a connection from connection pool* | Không |
| Server mất kết nối trong lúc thao tác đang chờ connection | `ConnectionException` | Có, một lần, khi áp dụng retryable read/write (mặc định là bật) |
| Server lỗi trong lúc thao tác đang chạy | `ConnectionException` | Có, một lần, tương tự |
| Client đã bị đóng bằng `close()` | `ConnectionException`: *Attempted to check out a connection from closed connection pool* | Không |

Khi một server gặp sự cố, pool của nó được làm trống ngay: các thao tác đang chờ connection được giải phóng tức thì chứ
không bị bỏ mặc tới khi hết giờ, và được retry trên server còn sống (sau failover của replica set thì là primary mới).
Pool không mở connection mới tới server lỗi cho đến khi server trả lời lại.

```php
use AsyncMongo\Driver\Exception\ConnectionTimeoutException;

try {
    $orders->insertOne($order);
} catch (ConnectionTimeoutException $e) {
    // pool đầy suốt thời gian chờ (hoặc không tìm được server phù hợp): giảm tải thay vì retry ngay
    http_response_code(503);
}
```

### Giám sát pool

`getPoolStats()` trả về tình trạng hiện tại của pool tới một server:

```php
foreach ($client->getManager()->getServers() as $server) {
    printf("%s:%d %s\n", $server->getHost(), $server->getPort(), json_encode($server->getPoolStats()));
}
// db1:27017 {"state":"ready","generation":0,"total":12,"available":9,"pending":0,"inUse":3,"waitQueue":0,
//            "maxPoolSize":50,"minPoolSize":5,"maxConnecting":2}
```

| Trường | Ý nghĩa |
|---|---|
| `inUse`, `available`, `pending` | Số connection đang chạy thao tác, đang rảnh trong pool, và đang được mở. `total` là tổng của chúng. |
| `waitQueue` | Số thao tác đang chờ connection ngay lúc này. Thường xuyên lớn hơn 0 nghĩa là pool quá nhỏ, hoặc server quá chậm. |
| `state` | `ready`; `paused` khi chưa kết nối được tới server hoặc sau khi server lỗi; `closed` sau `close()`. |
| `generation` | Số lần pool bị làm trống vì server lỗi. |

Để làm metric hay ghi log, hãy implement `AsyncMongo\Driver\Monitoring\ConnectionPoolSubscriber` rồi đăng ký bằng
`$client->addSubscriber()`. Interface có một method cho mỗi event trong 11 event của pool; method nào cần thì viết, còn
lại để trống:

```php
use AsyncMongo\Driver\Monitoring\{ConnectionPoolSubscriber, ConnectionCheckedOutEvent, ConnectionCheckOutFailedEvent};

final class PoolMetrics implements ConnectionPoolSubscriber
{
    // thao tác đã lấy được connection: nó đã phải chờ bao lâu?
    public function connectionCheckedOut(ConnectionCheckedOutEvent $e): void
    {
        if ($e->getDurationMicros() > 50_000) {
            error_log(sprintf('waited %d ms for a connection to %s:%d', $e->getDurationMicros() / 1000, $e->getHost(), $e->getPort()));
        }
    }

    // thao tác không lấy được connection: "timeout", "connectionError" hoặc "poolClosed"
    public function connectionCheckOutFailed(ConnectionCheckOutFailedEvent $e): void
    {
        error_log("no connection to {$e->getHost()}:{$e->getPort()}: {$e->getReason()}");
    }

    public function connectionPoolCreated($e): void {}
    public function connectionPoolReady($e): void {}
    public function connectionPoolCleared($e): void {}
    public function connectionPoolClosed($e): void {}
    public function connectionCreated($e): void {}
    public function connectionReady($e): void {}
    public function connectionClosed($e): void {}
    public function connectionCheckOutStarted($e): void {}
    public function connectionCheckedIn($e): void {}
}

$client->addSubscriber(new PoolMetrics());
```

<details>
<summary>Toàn bộ event của pool</summary>

Event nào cũng có `getHost()` và `getPort()`. Các class nằm trong `AsyncMongo\Driver\Monitoring`.

| Method của subscriber | Class event | Phát ra khi | Getter khác |
|---|---|---|---|
| `connectionPoolCreated` | `ConnectionPoolCreatedEvent` | pool của một server được tạo | `getOptions()` |
| `connectionPoolReady` | `ConnectionPoolReadyEvent` | server đã trả lời và pool bắt đầu nhận thao tác | |
| `connectionPoolCleared` | `ConnectionPoolClearedEvent` | server lỗi và pool bị làm trống | `getServiceId()`, `getInterruptInUseConnections()` |
| `connectionPoolClosed` | `ConnectionPoolClosedEvent` | client bị đóng hoặc server rời khỏi topology | |
| `connectionCreated` | `ConnectionCreatedEvent` | bắt đầu mở một connection | `getConnectionId()` |
| `connectionReady` | `ConnectionReadyEvent` | connection đã kết nối, handshake và xác thực xong | `getConnectionId()`, `getDurationMicros()` |
| `connectionClosed` | `ConnectionClosedEvent` | một connection bị đóng | `getConnectionId()`, `getReason()`: `stale`, `idle`, `error` hoặc `poolClosed` |
| `connectionCheckOutStarted` | `ConnectionCheckOutStartedEvent` | một thao tác xin connection | |
| `connectionCheckOutFailed` | `ConnectionCheckOutFailedEvent` | thao tác không lấy được connection | `getReason()`: `timeout`, `connectionError` hoặc `poolClosed`; `getDurationMicros()` |
| `connectionCheckedOut` | `ConnectionCheckedOutEvent` | thao tác đã lấy được connection | `getConnectionId()`, `getDurationMicros()` (thời gian đã chờ) |
| `connectionCheckedIn` | `ConnectionCheckedInEvent` | thao tác trả connection lại | `getConnectionId()` |

</details>

### Cách hoạt động

Dành cho ai muốn biết chi tiết:

- **Mỗi server một pool.** Trong replica set, primary và từng secondary có pool riêng với `maxPoolSize` riêng.
- **Hàng đợi công bằng.** Khi pool đầy, các thao tác xếp hàng theo kiểu ai đến trước được phục vụ trước. Việc chờ chỉ
  tạm dừng coroutine hay fiber đó, phần còn lại của process vẫn chạy.
- **Mở connection.** Mỗi server cùng lúc chỉ mở tối đa `maxConnecting` connection. Thao tác đang chuẩn bị mở connection
  mà gặp connection do thao tác khác vừa trả về thì lấy luôn connection đó.
- **Kiểm tra sức khoẻ.** Connection sẽ không được đưa ra dùng nếu đã rảnh quá `maxIdleTimeMS`, từng gặp lỗi, hoặc bị
  server đóng trong lúc nằm rảnh trong pool.
- **Khi có sự cố.** Pool ở trạng thái "tạm dừng" cho đến khi server trả lời lần kiểm tra đầu tiên, và tạm dừng lại sau
  khi server lỗi. Sự cố làm trống pool: connection rảnh bị đóng, connection đang dùng bị đóng khi được trả về, các thao
  tác đang chờ báo lỗi ngay bằng một lỗi retry được. Nếu server không còn trả lời monitor nữa thì các thao tác đang chạy
  trên server đó cũng bị ngắt. Lỗi từ những connection mở trước sự cố không làm thay đổi trạng thái server nữa.
- **Quá tải.** Connection lỗi ngay trong lúc đang mở (điều mà server quá tải có thể gây ra) được gắn nhãn
  `SystemOverloadedError` / `RetryableError`, và pool không bị làm trống vì lỗi đó.
- **`fork()`.** Process con không dùng các connection thừa hưởng từ process cha, vì chúng vẫn thuộc về process cha. Nó
  đóng các bản sao mà không đụng tới socket, rồi tự mở connection riêng.
- **Chế độ blocking** (không có runtime async). Mỗi process chạy từng thao tác một, nên mỗi pool thường chỉ giữ một
  connection. `minPoolSize` không có tác dụng ở chế độ này vì không có gì chạy nền.

## PHP-FPM và các web server khác

PHP-FPM, Apache `mod_php` và `php -S` phục vụ nhiều request nối tiếp nhau trong mỗi worker process. Nếu không có gì hỗ
trợ, request nào cũng phải bắt đầu từ con số không: mở TCP connection, TLS handshake, handshake MongoDB, xác thực và dò
topology, tất cả trước câu query đầu tiên. Như vậy mỗi request mất thêm nhiều round trip.

async-mongo giữ lại các kết quả đó trong worker process, giống ext-mongodb. **Không cần sửa code gì.**

```php
// index.php, chạy bằng php-fpm
$client = new AsyncMongo\Client(getenv('MONGODB_URI'));   // nhận lại các connection đang mở của worker này
$user = $client->app->users->findOne(['_id' => $id]);
```

Điều gì xảy ra:

1. Khi một client không còn được dùng (tham chiếu cuối cùng tới nó mất đi, hoặc request kết thúc), các connection đang
   rảnh của nó được cất lại trong worker process thay vì bị đóng. Những gì client đã biết về topology (danh sách server
   và vai trò của chúng) cũng được cất lại.
2. Client tiếp theo được tạo trong cùng worker **với cùng connection string, URI options và driver options** sẽ nhận lại
   tất cả. Câu query đầu tiên của nó đi ngay trên một connection đã xác thực sẵn.
3. Trước khi dùng lại, từng connection được kiểm tra: còn mở, và chưa rảnh quá `maxIdleTimeMS`. Connection bị server đóng
   trong thời gian đó (ví dụ sau khi server khởi động lại) bị bỏ đi và thay bằng connection mới, không báo lỗi gì.
4. Thông tin topology được dùng lại trong tối đa `heartbeatFrequencyMS` (mặc định 10 giây). Quá thời gian đó các server
   được kiểm tra lại, qua connection giám sát cũng được giữ từ các request trước.

Muốn kiểm tra là nó đang hoạt động, hãy chạy đoạn này ở vài request: địa chỉ in ra giữ nguyên chừng nào cùng một worker
phục vụ các request đó.

```php
$you = $client->getManager()->executeCommand('admin', new AsyncMongo\Driver\Command(['whatsmyuri' => 1]))->toArray()[0]->you;
error_log("pid " . getmypid() . " uses $you");
```

Cần biết:

- Connection thuộc về từng worker process. Khi đã chạy ổn định, mỗi worker giữ một connection giám sát cho mỗi server
  trong topology, cộng thêm một connection cho mỗi server mà request của nó dùng tới. Với replica set ba thành viên và
  chỉ đọc từ primary, đó là 4 connection mỗi worker, tức 80 connection cho 20 worker FPM.
- `close()` (`$client->getManager()->close()`) đóng connection thật sự, không giữ lại gì.
- Các client khác thông tin đăng nhập hoặc khác tuỳ chọn không bao giờ dùng chung connection.
- Muốn tắt cho một client, truyền driver option `disableClientPersistence`:

  ```php
  $client = new AsyncMongo\Client($uri, [], ['disableClientPersistence' => true]);
  ```

| Môi trường | Giữ connection giữa các request |
|---|---|
| PHP-FPM, Apache `mod_php`, `php -S`, các web SAPI khác | có |
| Script CLI (`php script.php`) | không: mỗi process chạy một script, không có gì để dùng lại |
| Swoole, OpenSwoole, Swow, AMPHP, ReactPHP | không cần: process sống lâu, bạn tự giữ client |
| `loadBalanced=true`, bản build ZTS | không |

## Xác thực

| Cơ chế | Ghi chú |
|---|---|
| SCRAM-SHA-256, SCRAM-SHA-1 | Mặc định. SASLprep cần `ext-intl` |
| MONGODB-X509 | Chứng chỉ TLS phía client |
| PLAIN | LDAP (bản Enterprise) |
| MONGODB-AWS | Credentials lấy từ URI, biến môi trường, web identity, ECS hoặc EC2 |
| MONGODB-OIDC | Driver option `oidcCallback` hoặc `ENVIRONMENT` (test, azure, gcp, k8s); tự xác thực lại khi gặp lỗi 391 |
| GSSAPI (Kerberos) | Build với `--with-async-mongo-gssapi`. Dùng ticket có sẵn (`kinit`) hoặc mật khẩu trong URI. Hỗ trợ `SERVICE_NAME`, `SERVICE_HOST`, `SERVICE_REALM`, `CANONICALIZE_HOST_NAME` |

```php
new Client('mongodb://app%40EXAMPLE.COM@db.example.com/?authMechanism=GSSAPI');
```

## Mã hoá field phía client

Build với `--with-async-mongo-mongocrypt` để có CSFLE và Queryable Encryption.

```php
use AsyncMongo\BSON\Binary;
use AsyncMongo\Client;

$kms = ['local' => ['key' => new Binary($masterKey96Bytes)]];

// 1. Tạo data key
$keyVault   = new Client($uri);
$encryption = $keyVault->createClientEncryption(['keyVaultNamespace' => 'encryption.__keyVault', 'kmsProviders' => $kms]);
$keyId      = $encryption->createDataKey('local');

// 2. Field được tự động mã hoá khi ghi và giải mã khi đọc
$client = new Client($uri, [], ['autoEncryption' => [
    'keyVaultNamespace'  => 'encryption.__keyVault',
    'kmsProviders'       => $kms,
    'encryptedFieldsMap' => ['app.patients' => ['fields' => [
        ['path' => 'cccd', 'bsonType' => 'string', 'keyId' => $keyId, 'queries' => ['queryType' => 'equality']],
    ]]],
    'extraOptions' => ['cryptSharedLibPath' => '/opt/mongo_crypt_v1.so'],
]]);

$patients = $client->selectCollection('app', 'patients');
$patients->insertOne(['name' => 'An', 'cccd' => '001099012345']);   // cccd được lưu ở dạng mã hoá
$patients->findOne(['cccd' => '001099012345']);                      // nhưng vẫn truy vấn được
```

**Mã hoá thủ công** bằng `ClientEncryption`:
- Data key: `createDataKey`, `rewrapManyDataKey`, `deleteKey`.
- Mã hoá: `encrypt`, `encryptExpression`, `decrypt`.
- Tìm key: `getKey`, `getKeys`, `getKeyByAltName`, `addKeyAltName`, `removeKeyAltName`.
- Thuật toán: Deterministic, Random, Indexed, Unindexed và Range.

**Mã hoá tự động** bằng driver option `autoEncryption`:
- `schemaMap` cho CSFLE, `encryptedFieldsMap` cho Queryable Encryption.
- `keyVaultClient`, `bypassAutoEncryption`, `bypassQueryAnalysis` và `tlsOptions`.
- KMS provider: local, aws, azure, gcp và kmip.
- Phân tích query bằng crypt_shared (`cryptSharedLibPath`) hoặc mongocryptd (`mongocryptdURI`, `mongocryptdBypassSpawn`, `mongocryptdSpawnPath/Args`).

`Database::createEncryptedCollection()` tạo data key và các collection trạng thái của Queryable Encryption.
`dropCollection()` xoá luôn các collection trạng thái đó.

## Cấu hình

Thiết lập trong `php.ini`:

| Thiết lập | Mặc định | Ý nghĩa |
|---|---|---|
| `async_mongo.enable_library` | `1` | Nạp tầng library nhúng sẵn (`AsyncMongo\Client`…) |
| `async_mongo.warn_blocking` | `1` | Cảnh báo khi chạy trong coroutine Swoole / OpenSwoole mà chưa bật runtime hook (lúc đó lệnh sẽ chặn worker) |
| `async_mongo.runtime` | `auto` | `auto`, `swoole`, `openswoole`, `swow`, `revolt`, `react` hoặc `blocking` (xem [Các runtime async](#các-runtime-async)) |

Tham số trong connection string theo [đặc tả URI của MongoDB](https://www.mongodb.com/docs/manual/reference/connection-string/).

## Hiệu năng

Phần nặng đều chạy bằng C: BSON, socket, OP_MSG, nén, xác thực, chia batch cho bulk, cursor và topology. Tầng PHP nhúng chỉ tốn khoảng 1–1,5 µs mỗi thao tác.

Benchmark async-mongo 1.1.0 trên mọi runtime được hỗ trợ, so với driver chính thức của Node.js và Java; driver nào cũng dùng connection pool 100. **Mỗi client được một nhân CPU**: các runtime async của PHP và Node.js chạy một thread (khi chạy thật thì mỗi nhân một process), nên đây là so sánh trên cùng ngân sách CPU. Mỗi driver chạy trong Linux container riêng, với cùng một container MongoDB 8.3. Bảng ghi trung vị của 5 vòng, đơn vị ops/s; khoảng dao động nằm trong phần chi tiết.

| Workload (ops/s, càng cao càng tốt) | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | Node.js 24 | Java 25 (virtual thread) | Java 25 (platform thread) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 đồng thời | 62,813 | 62,770 | 67,904 | 58,078 | 53,853 | 18,022 | 23,094 | 37,738 |
| insertOne, 100 đồng thời | 44,838 | 44,079 | 45,754 | 43,658 | 43,413 | 21,839 | 26,874 | 31,247 |
| findOne có index, tuần tự | 14,724 | 14,590 | 14,921 | 14,373 | 14,783 | 9,883 | 13,120 | 14,538 |
| find 100 doc → mảng | 5,349 | 5,427 | 5,343 | 5,406 | 5,294 | 3,388 | 3,969 | 4,764 |
| find + duyệt 5000 doc | 188 | 190 | 190 | 190 | 200 | 47 | 269 | 267 |
| insertMany 1000 doc | 283 | 235 | 286 | 274 | 260 | 181 | 186 | 150 |

- **Chạy đồng thời:**
  - Mọi runtime đều nhanh hơn rõ ràng cả hai chế độ của Java và Node.js, ở mọi vòng.
  - findOne: gấp 1,4–1,8 lần Java dùng platform thread và 3,0–3,8 lần Node.js.
  - insertOne: khoảng 1,4 lần Java dùng platform thread và gấp đôi Node.js.
- **Thao tác tuần tự:**
  - Ngang Java dùng platform thread ở findOne có index, và nhanh hơn Java và Node.js ở find 100 doc và insertMany.
  - Java dẫn đầu khi duyệt kết quả lớn. Node.js đứng cuối ở các dòng find.
- **Virtual thread của Java** chạy với `-Djdk.pollerMode=2`, cấu hình nhanh nhất của nó ở đây.
  - Nó chậm hơn platform thread vì trên một nhân, thông lượng đồng thời của nó giảm một nửa ngay khi JVM đã xử lý một message lớn.
  - Trường hợp tốt nhất trước khi điều đó xảy ra (48k–50k findOne/s) vẫn thấp hơn mọi runtime PHP.
- **Giữa các runtime:** ngang nhau ở insertOne. Ở findOne, Swow rõ ràng đứng đầu.

Chi tiết nằm trong [bench/README.vi.md](bench/README.vi.md):
- vì sao Node.js chậm hơn (có profile CPU);
- các phép đo về virtual thread;
- bảng mỗi client hai nhân, ở đó Java dùng platform thread chạy trên cả hai nhân và ngang các runtime nhanh nhất ở findOne;
- cấu hình và script để tự chạy lại.

## Test

```sh
docker compose up --build --exit-code-from tests --abort-on-container-exit tests
```

Lệnh trên dựng đủ môi trường test:
- replica set MongoDB 7 và 8, một replica set 3 node để test failover, cùng một server có xác thực;
- một server bắt buộc TLS (`requireTLS`), dùng CA tự ký và có certificate cho client;
- sharded cluster sau HAProxy (chế độ load balanced) và một SOCKS5 proxy;
- KDC Kerberos kèm MongoDB Enterprise, và mongocryptd.

| Bộ test | Nội dung |
|---|---|
| `testsuite/run.php` | CRUD, BSON, transaction, change stream, GridFS, coroutine, xác thực |
| `testsuite/features.php` | Stable API, `w:0`, `timeoutMS`, snapshot, SDAM, bulkWrite của MongoDB 8, load balancer, SOCKS5 |
| `testsuite/security.php` | Kerberos, CSFLE và Queryable Encryption (crypt_shared và mongocryptd) |
| `testsuite/tls.php` | TLS: kiểm tra CA và tên host, message lớn, chạy đồng thời, MONGODB-X509 |
| `testsuite/failover.php` | Step down primary nhiều lần trong khi 50 coroutine đang chạy tải: không thao tác nào lỗi hay bị ghi trùng |
| `testsuite/bson_corpus.php` | Bộ [BSON corpus](https://github.com/mongodb/specifications/tree/master/source/bson-corpus) chính thức (hơn 3.800 phép kiểm tra) |
| `testsuite/cmap.php` | Bộ [test chính thức của connection pool](https://github.com/mongodb/specifications/tree/master/source/connection-monitoring-and-pooling/tests/cmap-format) (đủ 33 bài, kể cả bài dùng failPoint) |
| `testsuite/persistence.php` | Giữ connection qua các request: server `php -S`, dùng lại connection, `disableClientPersistence`, `close()` |
| `testsuite/sdam.php` | Bộ [test server discovery and monitoring](https://github.com/mongodb/specifications/tree/master/source/server-discovery-and-monitoring/tests) chính thức (đủ 186 bài của `rs`, `single`, `sharded`, `errors`, `load-balanced` và `monitoring`): dò replica set, primary cũ (`setVersion` / `electionId`), `topologyVersion`, lỗi từ ứng dụng, tương thích wire version |
| `testsuite/srv.php` | Bộ [test initial DNS seedlist discovery](https://github.com/mongodb/specifications/tree/master/source/initial-dns-seedlist-discovery/tests) chính thức (`replica-set`, `sharded`, `load-balanced`, `stub`), các test SRV trong bộ test URI options, và các prose test của spec đó cùng spec [SRV polling](https://github.com/mongodb/specifications/tree/master/source/polling-srv-records-for-mongos-discovery). CI chạy với replica set, sharded cluster và load balancer trên đúng các cổng mà record công khai `test.build.10gen.cc` trỏ tới |
| `testsuite/fpm.php` | Các worker php-fpm được gọi qua một FastCGI client, có và không có opcache + JIT: mỗi worker giữ connection riêng, worker được thay mới theo `pm.max_requests`, và những gì một request bỏ lại (cursor còn mở, transaction chưa commit, fatal error, `exit()`, exception không bắt, worker bị `request_terminate_timeout` kill) không để lại gì trên server. CI chạy trên PHP 8.1, 8.3 và 8.5 |
| `testsuite/enterprise_auth.php` | MongoDB Enterprise với PLAIN qua OpenLDAP, MONGODB-AWS qua một STS giả có kiểm tra chữ ký SigV4 (credentials từ URI, biến môi trường, ECS, EC2 IMDSv2 và `AssumeRoleWithWebIdentity`, cùng việc cache chúng), và MONGODB-OIDC với một identity provider giả (callback, cache token, xác thực lại khi gặp lỗi 391, `ENVIRONMENT` test, k8s, azure và gcp với các metadata service giả), chạy ở chế độ blocking và trong Swoole: `docker compose --profile eauth run --rm eauth-tests` |
| `testsuite/search.php` | Atlas Search và Vector Search với `mongodb/mongodb-atlas-local` (mongod kèm mongot, không cần tài khoản Atlas): quản lý search index, `$search`, `$searchMeta` và `$vectorSearch`, ở chế độ blocking và từ 20 coroutine Swoole cùng lúc; CI chạy thêm các prose test về search index của mongo-php-library: `docker compose --profile atlas run --rm atlas-tests` |
| `testsuite/uri_spec.php` | Bộ [test connection string](https://github.com/mongodb/specifications/tree/master/source/connection-string) chính thức, gồm cả phần chống lộ mật khẩu |
| `testsuite/runtimes.php` | Cùng các kịch bản chạy dưới Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và chế độ blocking: query chạy chồng nhau, timer vẫn chạy đều, timeout, dùng chung pool, cursor, cursor bị bộ thu gom vòng tham chiếu giải phóng, TLS |
| `testsuite/soak.php` | 32 task chạy xen kẽ nhiều thao tác (ghi, cursor bỏ dở giữa chừng, aggregate, transaction, lỗi trùng khoá, thao tác vượt `timeoutMS`) trong một khoảng thời gian dưới một runtime; bộ nhớ, socket đang mở và cursor trên server không được tăng, pool không vượt `maxPoolSize`. CI chạy 15 s cho mỗi runtime |
| `testsuite/fuzz_bson.php` | Fuzzer đột biến dữ liệu cho bộ decode BSON và Extended JSON |
| `testsuite/leak.php`, `compression.php` | Rò rỉ bộ nhớ và cursor, nén dữ liệu |

Bộ [unified spec test](https://github.com/mongodb/specifications) chính thức cũng được chạy qua test harness của [mongo-php-library](https://github.com/mongodb/mongo-php-library). Bộ này phủ CRUD, transaction, session, retryable read/write, change stream, GridFS, command monitoring, read/write concern, versioned API, server discovery and monitoring, event của connection pool và client backpressure. Khi chạy, mọi class `MongoDB\X` được trỏ sang `AsyncMongo\X`, và code của thư viện gốc không hề được nạp.

Harness được mở rộng bằng [`testsuite/unified/harness.patch`](testsuite/unified/harness.patch) với những phần ext-mongodb không chạy được vì không có connection pool: event CMAP và SDAM, `waitForEvent`, `assertEventCount`, `assertNumberConnectionsCheckedOut`, thread và các thao tác trên topology. Nhờ đó chạy thêm được hai thư mục test server-discovery-and-monitoring và client-backpressure, cùng các test về pool, retry handshake và backpressure mà harness gốc bỏ qua.

CI chạy 2.780 test **mỗi runtime một lượt** (blocking, Swoole, OpenSwoole, Swow, AMPHP và ReactPHP) trên replica set 3 node, sharded cluster có hai mongos và sharded cluster sau load balancer, thêm một lượt trên replica set MongoDB 4.4, 5.0, 6.0, 7.0 và 9.0. Trong đó có thư mục client-side operations timeout (`timeoutMS`) và, với crypt_shared, các test mã hoá phía client. Mỗi test chạy bên trong scheduler của runtime đó, và thread của harness là coroutine hoặc fiber của chính runtime đó. Tất cả đều pass. Test bị skip cần topology hoặc phiên bản server khác, hoặc dịch vụ CI không có (ví dụ KMS trên cloud). Test incomplete do chính harness đánh dấu (tính năng của ext-mongodb mà async-mongo không làm lại, như log message có cấu trúc), hoặc cần giao thức giám sát server dạng streaming (xem phần Hạn chế).

Các test mã hoá phía client cũng chạy với các KMS server giả của drivers-evergreen-tools ([`docker/kms`](docker/kms): KMIP, endpoint TLS có chứng chỉ hết hạn, sai host name hoặc bắt buộc chứng chỉ client, fail point của KMS), gồm cả bộ unified và các prose test của mongo-php-library (`SWM_UNIFIED_TEST=tests/SpecTests/ClientSideEncryptionSpecTest.php`), kể cả những test mà thư viện đánh dấu incomplete cho ext-mongodb (range với Decimal128, KMS provider có tên, compact). Chỉ các test cần credentials AWS, Azure hoặc GCP thật là bị skip.

```sh
MONGODB_URI='mongodb://127.0.0.1:27017/?replicaSet=rs0' tools/run-unified.sh                 # tất cả các nhóm, blocking
MONGODB_URI=... SWM_UNIFIED_RUNTIME=swoole tools/run-unified.sh --filter testChangeStreams   # chạy trong Swoole
MONGODB_URI=... SWM_UNIFIED_RUNTIME=amp SWM_VENDOR=/path/to/vendor/autoload.php tools/run-unified.sh
```

Chọn phiên bản bằng biến môi trường. Đặt `SANITIZE=asan` để build extension kèm AddressSanitizer và UndefinedBehaviorSanitizer:

```sh
PHP_VERSION=8.4 SWOOLE_VERSION=6.2.7 MONGO_IMAGE=mongo:8 docker compose up --build --exit-code-from tests --abort-on-container-exit tests
ASYNC_RUNTIME=swow docker compose up --build --exit-code-from tests --abort-on-container-exit tests   # hoặc openswoole
SANITIZE=asan docker compose up --build --exit-code-from tests --abort-on-container-exit tests
```

Mỗi lần push, GitHub Actions chạy toàn bộ các bộ test trên Linux x86_64 và arm64 với PHP 8.1–8.6 (8.6 chưa có runtime coroutine vì Swoole, OpenSwoole và Swow chưa có bản cho 8.6), Swoole 5.1 và 6.2, OpenSwoole 22 và 26, Swow 2, MongoDB 6, 7, 8 và 9, thêm một lượt chạy dưới ASan/UBSan; job nào cũng chạy thêm bộ test runtime và soak dưới AMPHP, ReactPHP và chế độ blocking. Unified spec test còn chạy trên replica set MongoDB 4.4, 5.0, 6.0, 7.0 và 9.0. Một workflow riêng chạy soak 1 giờ cho từng runtime.

## Hạn chế

- Chưa hỗ trợ `tlsCRLFile`.
- Server được giám sát bằng polling: kiểm tra bằng `hello` khi đến hạn (`heartbeatFrequencyMS`) hoặc sau khi có lỗi, không dùng giao thức streaming. Vì vậy primary mới sau một lần step down có kế hoạch sẽ được phát hiện bởi thao tác đầu tiên gặp primary cũ hoặc bởi lần kiểm tra kế tiếp, chứ server không tự báo.
- Không hỗ trợ PHP bản ZTS (thread-safe).
- libkrb5 tự mở socket riêng, không runtime nào hook được. Vì vậy bước xin ticket Kerberos (chỉ khi mở connection mới) sẽ chặn worker một chút.
- Với AMPHP và ReactPHP, tên host được phân giải bằng resolver của hệ thống (`getaddrinfo`), nên chặn một chút khi mở connection mới, giống các hàm stream của PHP.
- Trên arm64, context switch của Swoole không giữ lại các thanh ghi số thực `d8`–`d15`. Vì thế phần code I/O được build với `-mgeneral-regs-only` và mọi phép tính thời gian dùng số nguyên micro giây. Phần này đã được xử lý sẵn, bạn không cần làm gì.

## Giấy phép

[MIT](LICENSE)
