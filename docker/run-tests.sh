#!/bin/sh
# Runs every test suite with php-sanitize (= plain php unless the image was built with SANITIZE=asan).
set -e
cd /src
php-sanitize -v | head -1
uname -m
for t in run features leak compression security tls failover bson_corpus uri_spec fuzz_bson; do
  [ -f "testsuite/$t.php" ] || continue
  echo "== testsuite/$t.php"
  php-sanitize "testsuite/$t.php"
done
