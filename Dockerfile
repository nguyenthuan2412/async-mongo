# Linux build of async-mongo with one coroutine runtime (Swoole, OpenSwoole or Swow), AMPHP v3 and ReactPHP for the
# fiber runtimes, optional zstd/intl extensions, Kerberos (GSSAPI) and libmongocrypt (CSFLE / Queryable Encryption).
ARG PHP_VERSION=8.3
# cli | fpm (the fpm image has the CLI as well: testsuite/fpm.php runs php-fpm)
ARG PHP_VARIANT=cli
FROM php:${PHP_VERSION}-${PHP_VARIANT}

# swoole | openswoole | swow | none (the extensions conflict with each other: one per image)
ARG ASYNC_RUNTIME=swoole
ARG SWOOLE_VERSION=5.1.7
ARG OPENSWOOLE_VERSION=26.11.1
# the current OpenSwoole needs PHP 8.3: PHP 8.1 and 8.2 get the last 22.x
ARG OPENSWOOLE_LEGACY_VERSION=22.1.2
ARG SWOW_VERSION=2.2.0
# "asan": build async-mongo with AddressSanitizer + UndefinedBehaviorSanitizer (tests run through docker/php-sanitize)
ARG SANITIZE=
ARG LIBMONGOCRYPT_VERSION=1.21.3
ARG CRYPT_SHARED_VERSION=8.2.2
# "nts": when the base image's PHP is thread safe (the official php:8.6 images are ZTS only), rebuild it non thread
# safe from the source tarball the image ships, with the image's own configure options minus --enable-zts
ARG PHP_THREAD_SAFETY=

RUN if [ "$PHP_THREAD_SAFETY" = nts ] && php -r 'exit(PHP_ZTS ? 0 : 1);'; then \
      opts="$(php-config --configure-options | sed -e 's/ --enable-zts//' -e 's/ PHP_UNAME=.*//')" \
   && apt-get update \
   && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $PHPIZE_DEPS libargon2-dev libcurl4-openssl-dev \
        libonig-dev libreadline-dev libsodium-dev libsqlite3-dev libssl-dev libxml2-dev zlib1g-dev \
   && docker-php-source extract && cd /usr/src/php \
   && CFLAGS="$PHP_CFLAGS" CPPFLAGS="$PHP_CPPFLAGS" LDFLAGS="$PHP_LDFLAGS" PHP_UNAME='Linux - Docker' \
        PHP_BUILD_PROVIDER=https://github.com/docker-library/php ./configure $opts \
   && make -j"$(nproc)" && find /usr/local/lib/php/extensions -mindepth 1 -maxdepth 1 -exec rm -rf {} + \
   && make install && cd / && docker-php-source delete && rm -rf /var/lib/apt/lists/* \
   && php -r 'exit(PHP_ZTS ? 1 : 0);' && php -m >/dev/null; \
    fi

COPY docker/pecl-build /usr/local/bin/pecl-build
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $PHPIZE_DEPS zlib1g-dev libzstd-dev libicu-dev \
      libssl-dev libbrotli-dev libkrb5-dev krb5-user cmake git curl unzip ca-certificates pkg-config \
 && docker-php-ext-install intl \
 && pecl-build zstd \
 && docker-php-ext-enable zstd \
 && case "$ASYNC_RUNTIME" in \
      swoole) pecl-build swoole-${SWOOLE_VERSION} --enable-openssl && docker-php-ext-enable swoole ;; \
      openswoole) v=${OPENSWOOLE_VERSION}; php -r 'exit(PHP_VERSION_ID < 80300 ? 0 : 1);' && v=${OPENSWOOLE_LEGACY_VERSION}; \
            pecl-build openswoole-$v --enable-openssl && docker-php-ext-enable openswoole ;; \
      swow) curl -fsSL https://github.com/swow/swow/archive/refs/tags/v${SWOW_VERSION}.tar.gz | tar xz -C /tmp \
            && cd /tmp/swow-${SWOW_VERSION}/ext && phpize && ./configure && make -j"$(nproc)" && make install \
            && docker-php-ext-enable swow && cd / && rm -rf /tmp/swow-* ;; \
      none) ;; \
      *) echo "unknown ASYNC_RUNTIME $ASYNC_RUNTIME"; exit 1 ;; \
    esac \
 && rm -rf /var/lib/apt/lists/* /tmp/pear

# AMPHP v3 (Revolt) and ReactPHP (react/async) for the fiber runtime tests: each alone, and both together
COPY --from=composer:2 /usr/bin/composer /usr/bin/composer
RUN for d in amp react both; do mkdir -p /opt/$d && cd /opt/$d && echo '{}' > composer.json; done \
 && cd /opt/amp && composer require -q --no-interaction amphp/amp:^3 \
 && cd /opt/react && composer require -q --no-interaction react/async:^4 react/event-loop:^1 react/promise:^3 \
 && cd /opt/both && composer require -q --no-interaction amphp/amp:^3 react/async:^4 react/event-loop:^1 react/promise:^3

# libmongocrypt (bundles its own libbson)
RUN curl -fsSL https://github.com/mongodb/libmongocrypt/archive/refs/tags/${LIBMONGOCRYPT_VERSION}.tar.gz | tar xz -C /tmp \
 && cmake -S /tmp/libmongocrypt-${LIBMONGOCRYPT_VERSION} -B /tmp/mcb -DBUILD_VERSION=${LIBMONGOCRYPT_VERSION} -DBUILD_TESTING=OFF \
      -DENABLE_ONLINE_TESTS=OFF -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr/local -Wno-dev \
 && cmake --build /tmp/mcb -j"$(nproc)" --target install \
 && ldconfig && rm -rf /tmp/mcb /tmp/libmongocrypt-*

# crypt_shared (automatic encryption query analysis) for the tests
RUN arch="$(uname -m)" && mkdir -p /opt/crypt \
 && curl -fsSL https://downloads.mongodb.com/linux/mongo_crypt_shared_v1-linux-${arch}-enterprise-ubuntu2204-${CRYPT_SHARED_VERSION}.tgz \
    | tar xz -C /opt/crypt --strip-components=1 lib/mongo_crypt_v1.so

COPY . /src
WORKDIR /src
RUN if [ "$SANITIZE" = asan ]; then \
      export CFLAGS="-g -O1 -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize=alignment" LDFLAGS="-fsanitize=address,undefined"; \
    fi \
 && ./build.sh --with-async-mongo-gssapi --with-async-mongo-mongocrypt && make install && docker-php-ext-enable async_mongo \
 && install -m 755 docker/php-sanitize /usr/local/bin/php-sanitize \
 && if [ "$SANITIZE" = asan ]; then gcc -shared -fPIC -O2 -o /usr/local/lib/nodeepbind.so docker/nodeepbind.c -ldl; fi \
 && ASYNC_RUNTIME=$ASYNC_RUNTIME php-sanitize -d display_startup_errors=1 -r 'foreach (array_filter([getenv("ASYNC_RUNTIME") === "none" ? "" : getenv("ASYNC_RUNTIME"), "async_mongo", "zstd", "intl"]) as $e) if (!extension_loaded($e)) { fwrite(STDERR, "$e not loaded\n"); exit(1); } if (!class_exists("AsyncMongo\\Driver\\ClientEncryption")) exit(1); echo "extensions OK\n";'

CMD ["php", "-r", "echo 'async-mongo ', ASYNC_MONGO_VERSION, PHP_EOL;"]
