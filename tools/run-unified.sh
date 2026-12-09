#!/bin/sh
# Runs the official MongoDB unified spec tests from mongodb/mongo-php-library (v2.x) against async-mongo.
# Every MongoDB\X class resolves to AsyncMongo\X; the library's own src/ is never loaded.
#
#   MONGODB_URI='mongodb://127.0.0.1:27017/?replicaSet=rs0' tools/run-unified.sh [phpunit args]
#   e.g. tools/run-unified.sh --filter testCrud
#
# Needs git, composer, a replica set (MongoDB 4.4+) and the extension built in modules/ (or loaded in php.ini).
# Extra PHP flags go in PHP_ARGS, e.g. PHP_ARGS='-d async_mongo.runtime=blocking'.
set -e
root=$(cd "$(dirname "$0")/.." && pwd)
dir=${UNIFIED_DIR:-$root/build/mongo-php-library}
ref=${MPL_REF:-v2.x}
: "${MONGODB_URI:?set MONGODB_URI to a replica set}"

if [ ! -d "$dir/.git" ]; then
  git clone --quiet --depth 1 --branch "$ref" https://github.com/mongodb/mongo-php-library.git "$dir"
  git -C "$dir" submodule update --quiet --init --depth 1 tests/specifications
fi
cd "$dir"
if [ ! -f vendor/autoload.php ]; then
  composer install --quiet --no-interaction --ignore-platform-req=ext-mongodb
fi
cp "$root/testsuite/unified/bootstrap.php" swm-bootstrap.php
# the harness compares class name strings; map AsyncMongo\X back to MongoDB\X
if ! grep -q swm_class tests/UnifiedSpecTests/Operation.php; then
  for f in tests/UnifiedSpecTests/Operation.php tests/UnifiedSpecTests/EventObserver.php tests/UnifiedSpecTests/EventCollector.php; do
    sed -i.bak -e 's/\$object::class/swm_class($object)/g' -e 's/\$actual::class/swm_class($actual)/g' \
      -e 's/\[\$event::class\]/[swm_class($event)]/g' "$f" && rm -f "$f.bak"
  done
  sed -i.bak "s#^require __DIR__ . '/../vendor/autoload.php';#// autoload done by swm-bootstrap.php#" tests/bootstrap.php && rm -f tests/bootstrap.php.bak
fi
ext=
if ! php -m | grep -qx async_mongo && [ -f "$root/modules/async_mongo.so" ]; then ext="-d extension=$root/modules/async_mongo.so"; fi
# shellcheck disable=SC2086
exec php $ext -d memory_limit=2G $PHP_ARGS vendor/bin/phpunit --bootstrap swm-bootstrap.php tests/UnifiedSpecTests/UnifiedSpecTest.php "$@"
