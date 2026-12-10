#!/bin/sh
# Runs the official MongoDB unified spec tests from mongodb/mongo-php-library (v2.x) against async-mongo.
# Every MongoDB\X class resolves to AsyncMongo\X; the library's own src/ is never loaded.
#
#   MONGODB_URI='mongodb://127.0.0.1:27017/?replicaSet=rs0' tools/run-unified.sh [phpunit args]
#   e.g. tools/run-unified.sh --filter testCrud
#
# Needs git, composer, a replica set (MongoDB 4.4+) and the extension built in modules/ (or loaded in php.ini).
# Extra PHP flags go in PHP_ARGS, e.g. PHP_ARGS='-d async_mongo.runtime=blocking'.
#
# The library is pinned (MPL_REF) and testsuite/unified/harness.patch extends its runner: CMAP and SDAM events,
# waitForEvent / assertEventCount / threads / topology operations, and the spec directories it does not run
# (server-discovery-and-monitoring, client-backpressure).
# SWM_UNIFIED_RUNTIME=swoole|openswoole|swow|amp|react runs every test inside that runtime (blocking otherwise);
# amp and react need SWM_VENDOR, a composer autoload.php with amphp/amp or react/async.
# SWM_UNIFIED_TEST picks another test file of the library, e.g. tests/SpecTests/ClientSideEncryptionSpecTest.php
# (the client-side encryption prose tests); its list of tests ext-mongodb cannot run is emptied, as async-mongo runs
# them (Decimal128 range, named KMS providers, compact).
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
dir=${UNIFIED_DIR:-$root/build/mongo-php-library}
ref=${MPL_REF:-4a0c9f823be8286d1358551489cc2011a518c98a}   # mongo-php-library v2.x, 2026-12-08
: "${MONGODB_URI:?set MONGODB_URI to a replica set}"

if [ ! -d "$dir/.git" ]; then
  git init --quiet "$dir"
  git -C "$dir" fetch --quiet --depth 1 https://github.com/mongodb/mongo-php-library.git "$ref"
  git -C "$dir" checkout --quiet FETCH_HEAD
  git -C "$dir" submodule update --quiet --init --depth 1 tests/specifications
fi
cd "$dir"
if [ ! -f vendor/autoload.php ]; then
  composer install --quiet --no-interaction --ignore-platform-req=ext-mongodb
fi
cp "$root/testsuite/unified/bootstrap.php" swm-bootstrap.php
# the harness extensions (see above), applied once
if ! grep -q SwmEventObserver tests/UnifiedSpecTests/Context.php; then
  git apply "$root/testsuite/unified/harness.patch"
fi
cp "$root"/testsuite/unified/Swm*.php tests/UnifiedSpecTests/
test=${SWM_UNIFIED_TEST:-tests/UnifiedSpecTests/UnifiedSpecTest.php}
if [ "$test" = tests/SpecTests/ClientSideEncryptionSpecTest.php ]; then
  php "$root/testsuite/unified/cse-incomplete.php" "$test"
fi
ext=
if ! php -m | grep -qx async_mongo && [ -f "$root/modules/async_mongo.so" ]; then ext="-d extension=$root/modules/async_mongo.so"; fi
# shellcheck disable=SC2086
exec php $ext -d memory_limit=2G $PHP_ARGS vendor/bin/phpunit --bootstrap swm-bootstrap.php "$test" "$@"
