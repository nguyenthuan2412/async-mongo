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
| không có (php-fpm, CLI) | I/O blocking thông thường, như ext-mongodb |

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
- **Không có runtime** (php-fpm, script CLI): chạy đồng bộ như một driver bình thường.

## Yêu cầu

| | |
|---|---|
| PHP | 8.1 trở lên, bản NTS (không hỗ trợ ZTS). CI chạy PHP 8.3 |
| Hệ điều hành | Linux, macOS (x86_64 và arm64) |
| Runtime async (không bắt buộc) | Swoole 5.1 / 6.x, OpenSwoole 22+, Swow 1.x / 2.x, AMPHP v3 (`amphp/amp`) hoặc ReactPHP (`react/async` 4). Muốn dùng TLS với Swoole / OpenSwoole thì extension phải được build kèm OpenSSL: `pecl install -D 'enable-openssl="yes"' swoole` |
| zlib | bắt buộc |
| Tuỳ chọn | `ext-intl` (SASLprep cho mật khẩu có ký tự ngoài ASCII), `ext-zstd` (nén zstd), MIT Kerberos (GSSAPI), libmongocrypt ≥ 1.8 (CSFLE / Queryable Encryption) |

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
| `--with-async-mongo-mongocrypt[=DIR]` | libmongocrypt ≥ 1.8 (tìm qua pkg-config hoặc truyền prefix) | `ClientEncryption`, `autoEncryption` |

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
- Giám sát bằng `CommandSubscriber`, `SDAMSubscriber` với đầy đủ event, cùng hệ exception `AsyncMongo\Driver\Exception\*`.

**BSON (C)**
- Đủ mọi kiểu BSON (`ObjectId`, `UTCDateTime`, `Binary`, `Decimal128`, `Int64`, `Timestamp`, `Regex`, `Javascript`, `MinKey`, `MaxKey`) và `Document` / `PackedArray`.
- Extended JSON (canonical và relaxed), `Serializable` / `Unserializable` / `Persistable`, cùng typeMap (root, document, array, fieldPaths).

**Library (PHP nhúng sẵn, API của mongodb/mongodb)**
- `Client`, `Database`, `Collection`: CRUD, bulkWrite, aggregate, countDocuments, distinct, findOneAndX, index và search index, explain, watch.
- `ChangeStream` tự nối lại khi lỗi, `GridFS\Bucket` kèm stream wrapper `gridfs://`, và `ClientBulkWrite`.
- `Operation\*` và `Model\*`.

**Kết nối**
- URI `mongodb://` và `mongodb+srv://` (`srvServiceName`, `srvMaxHosts`).
- Server đơn, replica set, sharded cluster và chế độ load balanced.
- Read preference có tags, `maxStalenessSeconds` và cửa sổ độ trễ.
- Retryable read/write, causal consistency, snapshot session, `timeoutMS` (CSOT), Stable API, ghi không chờ phản hồi bằng `moreToCome`.
- Nén zlib, zstd, snappy; TLS; SOCKS5 proxy.
- Theo dõi topology bằng coroutine chạy nền, nên request không bao giờ phải chờ heartbeat.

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

Benchmark async-mongo trên mọi runtime được hỗ trợ, so với driver chính thức của Node.js và Java. Mỗi driver chạy trong Linux container riêng, trên cùng các nhân CPU được gán cố định, với cùng một container MongoDB. Bảng ghi trung vị của 5 vòng, đơn vị ops/s; khoảng dao động nằm trong phần chi tiết.

| Workload (ops/s, càng cao càng tốt) | Swoole | OpenSwoole | Swow | AMPHP | ReactPHP | Node.js 22 | Java 25 (virtual thread) | Java 25 (platform thread) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| findOne, 100 đồng thời | 57,562 | 53,017 | 67,508 | 51,372 | 46,481 | 13,684 | 54,081 | 63,624 |
| insertOne, 100 đồng thời | 29,826 | 29,172 | 29,700 | 29,058 | 29,172 | 16,311 | 21,933 | 22,625 |
| findOne có index, tuần tự | 11,194 | 11,785 | 11,793 | 11,784 | 11,600 | 8,556 | 11,136 | |
| find 100 doc → mảng | 3,589 | 3,993 | 3,983 | 4,927 | 4,722 | 2,890 | 4,056 | |
| find + duyệt 5000 doc | 183 | 177 | 189 | 181 | 192 | 52 | 200 | |
| insertMany 1000 doc | 171 | 172 | 176 | 174 | 181 | 120 | 100 | |

- **Chạy đồng thời:** runtime nào cũng gấp 3,4–4,9 lần Node.js ở findOne và 1,8 lần ở insertOne.
- **So với Java:** ngang ở findOne (Java dao động từ 44k đến 76k), nhỉnh hơn theo trung vị ở insertOne.
- **Thao tác tuần tự:** ngang Java; Node.js chậm hơn, rõ nhất khi duyệt kết quả lớn.
- **Giữa các runtime:** ngang nhau, trừ findOne đồng thời, nơi Swow đứng đầu rõ ràng.

Chi tiết cấu hình và script để tự chạy lại nằm trong [bench/README.vi.md](bench/README.vi.md).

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
| `testsuite/uri_spec.php` | Bộ [test connection string](https://github.com/mongodb/specifications/tree/master/source/connection-string) chính thức, gồm cả phần chống lộ mật khẩu |
| `testsuite/runtimes.php` | Cùng các kịch bản chạy dưới Swoole, OpenSwoole, Swow, AMPHP, ReactPHP và chế độ blocking: query chạy chồng nhau, timer vẫn chạy đều, timeout, dùng chung pool, cursor, TLS |
| `testsuite/fuzz_bson.php` | Fuzzer đột biến dữ liệu cho bộ decode BSON và Extended JSON |
| `testsuite/leak.php`, `compression.php` | Rò rỉ bộ nhớ và cursor, nén dữ liệu |

Bộ [unified spec test](https://github.com/mongodb/specifications) chính thức cũng được chạy qua test harness của [mongo-php-library](https://github.com/mongodb/mongo-php-library). Bộ này phủ CRUD, transaction, session, retryable read/write, change stream, GridFS, command monitoring, read/write concern, versioned API và nhiều phần khác. Khi chạy, mọi class `MongoDB\X` được trỏ sang `AsyncMongo\X`, và code của thư viện gốc không hề được nạp. Cả 2.015 test (theo bộ specifications mà mongo-php-library v2.x ghim) đều pass, ở cả runtime mặc định (Revolt) lẫn chế độ blocking. Các test bị skip cần cluster sharded, load-balanced hoặc phiên bản server khác. Số còn lại do chính harness đánh dấu incomplete vì ext-mongodb không hỗ trợ.

```sh
MONGODB_URI='mongodb://127.0.0.1:27017/?replicaSet=rs0' tools/run-unified.sh            # tất cả các nhóm
MONGODB_URI=... PHP_ARGS='-d async_mongo.runtime=blocking' tools/run-unified.sh --filter testChangeStreams
```

Chọn phiên bản bằng biến môi trường. Đặt `SANITIZE=asan` để build extension kèm AddressSanitizer và UndefinedBehaviorSanitizer:

```sh
PHP_VERSION=8.4 SWOOLE_VERSION=6.2.7 MONGO_IMAGE=mongo:8 docker compose up --build --exit-code-from tests --abort-on-container-exit tests
ASYNC_RUNTIME=swow docker compose up --build --exit-code-from tests --abort-on-container-exit tests   # hoặc openswoole
SANITIZE=asan docker compose up --build --exit-code-from tests --abort-on-container-exit tests
```

Mỗi lần push, GitHub Actions chạy toàn bộ các bộ test trên Linux x86_64 với PHP 8.1–8.5, Swoole 5.1 và 6.2, MongoDB 6, 7 và 8, thêm một lượt chạy dưới ASan/UBSan. Các job riêng chạy bộ test runtime dưới OpenSwoole và Swow; job nào cũng chạy thêm dưới AMPHP, ReactPHP và chế độ blocking.

## Hạn chế

- Chưa hỗ trợ `tlsCRLFile`.
- Không hỗ trợ PHP bản ZTS (thread-safe).
- libkrb5 tự mở socket riêng, không runtime nào hook được. Vì vậy bước xin ticket Kerberos (chỉ khi mở connection mới) sẽ chặn worker một chút.
- Với AMPHP và ReactPHP, tên host được phân giải bằng resolver của hệ thống (`getaddrinfo`), nên chặn một chút khi mở connection mới, giống các hàm stream của PHP.
- Trên arm64, context switch của Swoole không giữ lại các thanh ghi số thực `d8`–`d15`. Vì thế phần code I/O được build với `-mgeneral-regs-only` và mọi phép tính thời gian dùng số nguyên micro giây. Phần này đã được xử lý sẵn, bạn không cần làm gì.

## Giấy phép

[MIT](LICENSE)
