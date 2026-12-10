#!/bin/sh
# The deployments of the Initial DNS Seedlist Discovery spec tests, on the localhost ports the public records under
# test.build.10gen.cc point at (testsuite/srv.php). TLS is preferred, not required: a test turns it off with ssl=false.
#   replica-set    replica set "repl0" on 27017, 27018, 27019
#   sharded        mongos on 27017, 27018, 27019, 27020 (SRV polling tests)
#   load-balanced  mongos on 27017 and 27018 with load balancer ports 27050 and 27051 (a proxy on 8000 sends to 27050)
set -e
topology=${1:-replica-set}
mkdir -p /certs /data/srv && cd /certs
if [ ! -f server.pem ]; then
  openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj "/O=swm-srv/CN=swm srv test CA" -keyout ca.key -out ca.pem 2>/dev/null
  printf 'subjectAltName = DNS:localhost, DNS:localhost.test.build.10gen.cc, DNS:localhost.sub.test.build.10gen.cc, IP:127.0.0.1\nextendedKeyUsage = serverAuth, clientAuth\n' > server.ext
  openssl req -newkey rsa:2048 -nodes -subj "/O=swm-srv/CN=localhost" -keyout server.key -out server.csr 2>/dev/null
  openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days 3650 -extfile server.ext -out server.crt 2>/dev/null
  cat server.crt server.key > server.pem
  chmod 644 *.pem *.key
fi
tls="--tlsMode preferTLS --tlsCertificateKeyFile /certs/server.pem --tlsCAFile /certs/ca.pem --tlsAllowConnectionsWithoutCertificates"
small="--wiredTigerCacheSizeGB 0.25 --bind_ip_all"
d() { mkdir -p "/data/srv/$1"; }
shell() { mongosh --quiet --tls --tlsCAFile /certs/ca.pem --host localhost --port "$1" --eval "$2"; }
wait_port() { until mongosh --quiet --tls --tlsCAFile /certs/ca.pem --host localhost --port "$1" --eval 'db.adminCommand({ping: 1})' >/dev/null 2>&1; do sleep 1; done; }
case $topology in
replica-set)
  for p in 27017 27018 27019; do d $p; mongod --replSet repl0 --port $p --dbpath /data/srv/$p $small $tls --fork --logpath /data/srv/$p.log >/dev/null; done
  shell 27017 "rs.initiate({_id: 'repl0', members: [{_id: 0, host: 'localhost:27017'}, {_id: 1, host: 'localhost:27018'}, {_id: 2, host: 'localhost:27019'}]})" >/dev/null
  until shell 27017 "quit(rs.status().members.filter(m => m.stateStr === 'PRIMARY' || m.stateStr === 'SECONDARY').length === 3 ? 0 : 1)" >/dev/null 2>&1; do sleep 1; done
  ;;
sharded|load-balanced)
  d cfg; d sh
  mongod --configsvr --replSet cfg --port 27100 --dbpath /data/srv/cfg $small $tls --fork --logpath /data/srv/cfg.log >/dev/null
  mongod --shardsvr --replSet sh --port 27200 --dbpath /data/srv/sh $small $tls --fork --logpath /data/srv/sh.log >/dev/null
  shell 27100 "rs.initiate({_id: 'cfg', configsvr: true, members: [{_id: 0, host: 'localhost:27100'}]})" >/dev/null
  shell 27200 "rs.initiate({_id: 'sh', members: [{_id: 0, host: 'localhost:27200'}]})" >/dev/null
  until shell 27200 "quit(db.hello().isWritablePrimary ? 0 : 1)" >/dev/null 2>&1; do sleep 1; done
  if [ "$topology" = sharded ]; then ports="27017 27018 27019 27020"; else ports="27017 27018"; fi
  for p in $ports; do
    lb=""
    [ "$topology" = load-balanced ] && lb="--setParameter loadBalancerPort=$((p + 33))"
    mongos --configdb cfg/localhost:27100 --port $p --bind_ip_all $tls $lb --fork --logpath /data/srv/mongos$p.log >/dev/null
  done
  wait_port 27017
  shell 27017 "sh.addShard('sh/localhost:27200')" >/dev/null
  ;;
esac
touch /data/srv/ready
echo "srv cluster ($topology) ready"
exec tail -f /dev/null
