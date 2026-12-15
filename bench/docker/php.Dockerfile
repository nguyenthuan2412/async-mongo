# async-mongo benchmark image: PHP with OPcache, Swoole, OpenSwoole and Swow built but NOT enabled (they conflict;
# bench/docker/run.sh loads one per run with -d extension=...), AMPHP v3 + ReactPHP, and async-mongo from this tree.
# Build context: the repository root.
ARG PHP_VERSION=8.5
FROM php:${PHP_VERSION}-cli

ARG SWOOLE_VERSION=6.2.7
ARG OPENSWOOLE_VERSION=26.11.1
ARG SWOW_VERSION=2.2.0

RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends $PHPIZE_DEPS zlib1g-dev libzstd-dev \
      libssl-dev libbrotli-dev curl git unzip ca-certificates pkg-config \
 && { php -r 'exit(PHP_VERSION_ID >= 80500 ? 0 : 1);' || docker-php-ext-install opcache; } \
 && pecl install -D 'enable-openssl="yes"' swoole-${SWOOLE_VERSION} \
 && pecl install -D 'enable-openssl="yes"' openswoole-${OPENSWOOLE_VERSION} \
 && curl -fsSL https://github.com/swow/swow/archive/refs/tags/v${SWOW_VERSION}.tar.gz | tar xz -C /tmp \
 && cd /tmp/swow-${SWOW_VERSION}/ext && phpize && ./configure && make -j"$(nproc)" && make install \
 && cd / && rm -rf /tmp/swow-* /tmp/pear /var/lib/apt/lists/*

# AMPHP v3 (Revolt) and ReactPHP (react/async) in one vendor: the Fiber in use tells async-mongo which loop it is
COPY --from=composer:2 /usr/bin/composer /usr/bin/composer
RUN mkdir -p /opt/fiber && cd /opt/fiber && echo '{}' > composer.json \
 && composer require -q --no-interaction amphp/amp:^3 react/async:^4 react/event-loop:^1 react/promise:^3

COPY . /src
WORKDIR /src
RUN ./build.sh > /dev/null && make install > /dev/null && docker-php-ext-enable async_mongo \
 && { php -r 'exit(PHP_VERSION_ID >= 80500 ? 0 : 1);' || docker-php-ext-enable opcache; } \
 && for e in swoole openswoole swow; do php -d extension=$e -r "exit(extension_loaded('$e') ? 0 : 1);" || exit 1; done \
 && php -r 'echo "async-mongo ", ASYNC_MONGO_VERSION, PHP_EOL;'
WORKDIR /src/bench
