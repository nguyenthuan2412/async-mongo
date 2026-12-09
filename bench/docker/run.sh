#!/bin/sh
# Benchmarks async-mongo under every PHP runtime (Swoole, OpenSwoole, Swow, AMPHP, ReactPHP, blocking) plus the
# official Node.js and Java drivers, all in Linux containers on one Docker network against one MongoDB container.
#   ROUNDS=3 bench/docker/run.sh            -> bench/docker/results/<driver>.json + table on stdout
# Every container gets a memory limit, so the benchmark cannot starve other containers on the machine.
set -e
cd "$(dirname "$0")"
ROUNDS=${ROUNDS:-3}
OUT=${OUT:-results}
NET=amb-net
MONGO=amb-mongo
DRIVERS=${DRIVERS:-"swoole openswoole swow amp react blocking node java"}
URI="mongodb://$MONGO:27017/?replicaSet=rb"
ENVS="-e BENCH_URI=$URI -e BENCH_N=${BENCH_N:-5000} -e BENCH_CONC=${BENCH_CONC:-100} -e BENCH_WARMUP=${BENCH_WARMUP:-2000}"
mkdir -p "$OUT"

docker build -q -t amb-php -f php.Dockerfile ../.. > /dev/null
docker build -q -t amb-node -f node.Dockerfile ../node > /dev/null
docker build -q -t amb-java -f java.Dockerfile ../java > /dev/null

docker network inspect $NET > /dev/null 2>&1 || docker network create $NET > /dev/null
if ! docker inspect $MONGO > /dev/null 2>&1; then
  docker run -d --name $MONGO --network $NET --memory 1g ${MONGO_IMAGE:-mongo:7} \
    mongod --replSet rb --bind_ip_all --wiredTigerCacheSizeGB 0.25 > /dev/null
  until docker exec $MONGO mongosh --quiet --eval "try { quit(rs.status().myState === 1 ? 0 : 1) } catch (e) { rs.initiate({_id:'rb',members:[{_id:0,host:'$MONGO:27017'}]}); quit(1) }" > /dev/null 2>&1; do sleep 1; done
fi

PHP_RUN="docker run --rm --network $NET --memory 768m $ENVS"
JIT="-d opcache.enable_cli=1 -d opcache.jit=tracing -d opcache.jit_buffer_size=128M"
run_one() {
  # flush the previous driver's writes and let the server go idle
  $PHP_RUN -e BENCH_SETTLE=${BENCH_SETTLE:-5} amb-php php settle.php
  case $1 in
    swoole)     $PHP_RUN -e BENCH_RUNTIME=swoole amb-php php -d extension=swoole $JIT -d async_mongo.runtime=swoole bench.php ;;
    openswoole) $PHP_RUN -e BENCH_RUNTIME=openswoole amb-php php -d extension=openswoole $JIT -d async_mongo.runtime=openswoole bench.php ;;
    swow)       $PHP_RUN -e BENCH_RUNTIME=swow amb-php php -d extension=swow $JIT -d async_mongo.runtime=swow bench.php ;;
    amp)        $PHP_RUN -e BENCH_RUNTIME=amp -e BENCH_VENDOR=/opt/fiber/vendor/autoload.php amb-php php $JIT -d async_mongo.runtime=revolt bench.php ;;
    react)      $PHP_RUN -e BENCH_RUNTIME=react -e BENCH_VENDOR=/opt/fiber/vendor/autoload.php amb-php php $JIT -d async_mongo.runtime=react bench.php ;;
    blocking)   $PHP_RUN -e BENCH_RUNTIME=blocking amb-php php $JIT -d async_mongo.runtime=blocking bench.php ;;
    node)       docker run --rm --network $NET --memory 768m $ENVS amb-node ;;
    java)       docker run --rm --network $NET --memory 1200m $ENVS amb-java \
                  -Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch -cp "bench-java-1.jar:lib/*" Bench ;;
  esac > "$OUT/$1.$2.json"
}

for r in $(seq 1 "$ROUNDS"); do
  # rotate the order every round
  order=$(echo $DRIVERS | awk -v r="$r" '{ for (i = 0; i < NF; i++) printf "%s ", $((i + r - 1) % NF + 1) }')
  echo "round $r/$ROUNDS: $order" >&2
  for d in $order; do echo "  $d" >&2; run_one "$d" "$r"; done
done

for d in $DRIVERS; do
  php ../median.php "$OUT/$d.json" "$OUT"/$d.[0-9]*.json
done
php ../compare.php "Swoole=$OUT/swoole.json" "OpenSwoole=$OUT/openswoole.json" "Swow=$OUT/swow.json" "AMPHP=$OUT/amp.json" \
  "ReactPHP=$OUT/react.json" "blocking=$OUT/blocking.json" "Node.js=$OUT/node.json" "Java=$OUT/java.json"
