#!/bin/sh
# Runs the benchmarks ROUNDS times (interleaved) against BENCH_URI and prints the comparison table.
# Each driver uses its fastest settings:
#   async-mongo  OPcache + tracing JIT, array typeMap; under Swoole coroutines and under AMPHP (Revolt + Fibers)
#   Node.js       NODE_ENV=production, enableUtf8Validation=false
#   Java          JDK 21+, fixed 2 GB heap, ParallelGC, virtual threads (+ platform threads for reference)
set -e
cd "$(dirname "$0")"
ROUNDS=${ROUNDS:-3}
OUT=${OUT:-results}
EXT=${ASYNC_MONGO_SO:-../modules/async_mongo.so}
JAVA=${JAVA:-java}
mkdir -p "$OUT"
[ -d node/node_modules ] || (cd node && npm install --silent)
[ -d java/target/lib ] || (cd java && mvn -q package -DskipTests)
[ -d amp/vendor ] || (cd amp && composer install -q --no-interaction)
run_one() {
  # flush the previous driver's writes and let the server go idle, so nobody inherits its background work
  php -d extension="$EXT" settle.php
  case $1 in
    php)  php -d extension="$EXT" -d opcache.enable_cli=1 -d opcache.jit=tracing -d opcache.jit_buffer_size=128M bench.php > "$OUT/php.$2.json" ;;
    amp)  BENCH_RUNTIME=amp php -d extension="$EXT" -d opcache.enable_cli=1 -d opcache.jit=tracing -d opcache.jit_buffer_size=128M bench.php > "$OUT/amp.$2.json" ;;
    node) NODE_ENV=production node node/bench.mjs > "$OUT/node.$2.json" ;;
    java) "$JAVA" -Xms2g -Xmx2g -XX:+UseParallelGC -XX:+AlwaysPreTouch -cp "java/target/bench-java-1.jar:java/target/lib/*" Bench > "$OUT/java.$2.json" ;;
  esac
}
for r in $(seq 1 "$ROUNDS"); do
  # rotate the order every round
  case $(( (r - 1) % 4 )) in
    0) order="php amp node java" ;;
    1) order="amp node java php" ;;
    2) order="node java php amp" ;;
    3) order="java php amp node" ;;
  esac
  echo "round $r/$ROUNDS: $order" >&2
  for d in $order; do run_one "$d" "$r"; done
done
for d in php amp node java; do php median.php "$OUT/$d.json" "$OUT"/$d.[0-9]*.json; done
php compare.php "async-mongo (Swoole)=$OUT/php.json" "async-mongo (AMPHP)=$OUT/amp.json" "Node.js=$OUT/node.json" "Java=$OUT/java.json"
