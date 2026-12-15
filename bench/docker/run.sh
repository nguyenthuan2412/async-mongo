#!/bin/sh
# Benchmarks async-mongo under every PHP runtime (Swoole, OpenSwoole, Swow, AMPHP, ReactPHP, blocking) plus the
# official Node.js and Java drivers, all in Linux containers on one Docker network against one MongoDB container.
#   ROUNDS=5 bench/docker/run.sh            -> bench/docker/results/<driver>.json + tables on stdout
# Every container gets a memory limit and fixed CPUs: MongoDB on MONGO_CPUS, every client on the same CLIENT_CPUS, so
# no driver gets more cores than another and the clients never compete with the server for a core.
# After each run the document count is checked, so a driver that skipped work cannot produce a number.
set -e
cd "$(dirname "$0")"
ROUNDS=${ROUNDS:-5}
MONGO_CPUS=${MONGO_CPUS:-0-3}
CLIENT_CPUS=${CLIENT_CPUS:-4-5}
OUT=${OUT:-results}
NET=amb-net
MONGO=amb-mongo
DRIVERS=${DRIVERS:-"swoole openswoole swow amp react blocking node java javapt"}
URI="mongodb://$MONGO:27017/?replicaSet=rb"
ENVS="-e BENCH_URI=$URI -e BENCH_N=${BENCH_N:-5000} -e BENCH_CONC=${BENCH_CONC:-100} -e BENCH_WARMUP=${BENCH_WARMUP:-10000}"
mkdir -p "$OUT"

docker build -q -t amb-php --build-arg PHP_VERSION=${PHP_VERSION:-8.5} -f php.Dockerfile ../.. > /dev/null
docker build -q -t amb-node -f node.Dockerfile ../node > /dev/null
docker build -q -t amb-java -f java.Dockerfile ../java > /dev/null

docker network inspect $NET > /dev/null 2>&1 || docker network create $NET > /dev/null
if ! docker inspect $MONGO > /dev/null 2>&1; then
  docker run -d --name $MONGO --network $NET --memory 1g --cpuset-cpus $MONGO_CPUS ${MONGO_IMAGE:-mongo:8} \
    mongod --replSet rb --bind_ip_all --wiredTigerCacheSizeGB 0.25 > /dev/null
  until docker exec $MONGO mongosh --quiet --eval "try { quit(rs.status().myState === 1 ? 0 : 1) } catch (e) { rs.initiate({_id:'rb',members:[{_id:0,host:'$MONGO:27017'}]}); quit(1) }" > /dev/null 2>&1; do sleep 1; done
fi

CLIENT="docker run --rm --network $NET --cpuset-cpus $CLIENT_CPUS $ENVS"
PHP_RUN="$CLIENT --memory 768m"
JIT="-d opcache.enable_cli=1 -d opcache.jit=tracing -d opcache.jit_buffer_size=128M"
run_one() {
  # flush the previous driver's writes and let the server go idle
  $PHP_RUN -e BENCH_SETTLE=${BENCH_SETTLE:-5} amb-php php settle.php
  c0=$(conns)
  case $1 in
    swoole)     $PHP_RUN -e BENCH_RUNTIME=swoole amb-php php -d extension=swoole $JIT -d async_mongo.runtime=swoole bench.php ;;
    openswoole) $PHP_RUN -e BENCH_RUNTIME=openswoole amb-php php -d extension=openswoole $JIT -d async_mongo.runtime=openswoole bench.php ;;
    swow)       $PHP_RUN -e BENCH_RUNTIME=swow amb-php php -d extension=swow $JIT -d async_mongo.runtime=swow bench.php ;;
    amp)        $PHP_RUN -e BENCH_RUNTIME=amp -e BENCH_VENDOR=/opt/fiber/vendor/autoload.php amb-php php $JIT -d async_mongo.runtime=revolt bench.php ;;
    react)      $PHP_RUN -e BENCH_RUNTIME=react -e BENCH_VENDOR=/opt/fiber/vendor/autoload.php amb-php php $JIT -d async_mongo.runtime=react bench.php ;;
    blocking)   $PHP_RUN -e BENCH_RUNTIME=blocking amb-php php $JIT -d async_mongo.runtime=blocking bench.php ;;
    node)       $CLIENT --memory 768m amb-node ;;
    # virtual threads with the JDK's pollers as virtual threads too (jdk.pollerMode=2): with the default platform
    # poller threads, every socket wait hands off between a poller thread and the carrier, which halves the
    # throughput on one core
    java)       $CLIENT --memory 1200m -e BENCH_JAVA_MODE=vt amb-java -XX:UseSVE=0 -Djdk.pollerMode=2 \
                  -Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch -cp "bench-java-1.jar:lib/*" Bench ;;
    javapt)     $CLIENT --memory 1200m -e BENCH_JAVA_MODE=pt amb-java -XX:UseSVE=0 \
                  -Xms768m -Xmx768m -XX:+UseParallelGC -XX:+AlwaysPreTouch -cp "bench-java-1.jar:lib/*" Bench ;;
  esac > "$OUT/$1.$2.json"
  # connections the server accepted during the run (minus the one of the mongosh reading the counter), monitoring
  # included: every driver must reuse a pool, not open one per operation. Node.js and Java: a pool of BENCH_CONC
  # connections and the monitoring ones. PHP: a pool of BENCH_CONC Clients (bench.php), each with its connection,
  # its monitoring connection and, where it streams, its round trip time connection.
  c1=$(conns)
  verify "$1"
  echo "$(( c1 - c0 - 1 ))" > "$OUT/$1.$2.conns"
  case $1 in node|java|javapt) max=$(( ${BENCH_CONC:-100} + 10 )) ;; *) max=$(( ${BENCH_CONC:-100} * 3 + 10 )) ;; esac
  [ $(( c1 - c0 - 1 )) -le $max ] || { echo "$1: $(( c1 - c0 - 1 )) connections opened, no pool?" >&2; exit 1; }
}
conns() { docker exec $MONGO mongosh --quiet --eval "db.serverStatus().connections.totalCreated"; }
# every run must leave exactly the documents its workload writes: sequential N + insertMany 20 x 1000 in bench.<c>,
# N seeded + 4 x N concurrent inserts in bench.<c>_conc
verify() {
  n=${BENCH_N:-5000}
  case $1 in node) c=node ;; java|javapt) c=java ;; *) c=php ;; esac
  for pair in "$c:$(( n + 20000 ))" "${c}_conc:$(( n + 4 * n ))"; do
    coll=${pair%%:*}; want=${pair#*:}
    got=$(docker exec $MONGO mongosh --quiet --eval "db.getSiblingDB('bench').$coll.countDocuments()")
    [ "$got" = "$want" ] || { echo "$1: $got documents in bench.$coll, expected $want" >&2; exit 1; }
  done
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
php report.php "$OUT" $DRIVERS
php ../compare.php "Swoole=$OUT/swoole.json" "OpenSwoole=$OUT/openswoole.json" "Swow=$OUT/swow.json" "AMPHP=$OUT/amp.json" \
  "ReactPHP=$OUT/react.json" "blocking=$OUT/blocking.json" "Node.js=$OUT/node.json" "Java VT=$OUT/java.json" "Java PT=$OUT/javapt.json"
for d in $DRIVERS; do printf '%s connections opened per run: %s\n' "$d" "$(cat "$OUT"/$d.[0-9]*.conns | tr '\n' ' ')"; done
