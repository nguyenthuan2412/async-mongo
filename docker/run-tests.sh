#!/bin/sh
# Runs every test suite with php-sanitize (= plain php unless the image was built with SANITIZE=asan).
set -e
cd /src
php-sanitize -v | head -1
uname -m
rt=$(php-sanitize -r 'foreach (["swoole", "openswoole", "swow"] as $e) if (extension_loaded($e)) { echo $e; exit; } echo "none";' 2>/dev/null)
echo "coroutine runtime: $rt"
if [ "$rt" = swoole ]; then
  suites="run features leak compression security tls failover bson_corpus uri_spec sdam fuzz_bson persistence"
else
  suites="bson_corpus uri_spec sdam"   # the other suites drive concurrency through Swoole
fi
for t in $suites; do
  [ -f "testsuite/$t.php" ] || continue
  echo "== testsuite/$t.php"
  php-sanitize "testsuite/$t.php"
done
# CMAP spec tests (failPoint tests need enableTestCommands: mongo-rs8)
if [ "$rt" = swoole ]; then
  echo "== testsuite/cmap.php"
  SWM_CMAP_URI="mongodb://mongo-rs8:27017/?directConnection=true" php-sanitize testsuite/cmap.php
fi
# the same scenarios under every runtime available in this image
for r in $rt amp react blocking; do
  [ "$r" = none ] && continue
  echo "== testsuite/runtimes.php $r"
  case $r in amp|react) v=/opt/$r/vendor/autoload.php ;; *) v= ;; esac
  SWM_VENDOR=$v php-sanitize testsuite/runtimes.php $r
done
# AMPHP and ReactPHP installed together: the Fiber in use decides the loop
for r in amp react; do
  echo "== testsuite/runtimes.php $r (amp + react installed)"
  SWM_VENDOR=/opt/both/vendor/autoload.php php-sanitize testsuite/runtimes.php $r
done
# plain blocking code with the event loops installed and loaded, but not running
echo "== testsuite/runtimes.php blocking (amp + react installed)"
SWM_VENDOR=/opt/both/vendor/autoload.php php-sanitize testsuite/runtimes.php blocking
# soak: 32 tasks of mixed operations for a while under every runtime, no growth of memory, sockets or server cursors
for r in $rt amp react blocking; do
  [ "$r" = none ] && continue
  echo "== testsuite/soak.php $r"
  case $r in amp|react) v=/opt/$r/vendor/autoload.php ;; *) v= ;; esac
  SWM_VENDOR=$v php-sanitize testsuite/soak.php $r "${SWM_SOAK_SECONDS:-15}"
done
