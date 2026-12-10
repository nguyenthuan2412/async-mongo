#!/bin/sh
# Starts the mock KMS servers (see Dockerfile) and copies the CA and client certificate to /certs for the tests.
set -e
x=/det/.evergreen/x509gen
cd /det/.evergreen/csfle
mkdir -p /certs /tmp/kmip && cp $x/ca.pem $x/client.pem $x/server.pem /certs/
TMPDIR=/tmp/kmip python -u kms_kmip_server.py --ca_file $x/ca.pem --cert_file $x/server.pem --port 5698 &
python -u kms_http_server.py --ca_file $x/ca.pem --cert_file $x/expired.pem --port 9000 &
python -u kms_http_server.py --ca_file $x/ca.pem --cert_file $x/wrong-host.pem --port 9001 &
python -u kms_http_server.py --ca_file $x/ca.pem --cert_file $x/server.pem --port 9002 --require_client_cert &
python -u kms_failpoint_server.py --port 9003 --cert-file $x/server.pem --ca-file $x/ca.pem &
python -u kms_http_proxy.py --port 9004 &
python -u kms_http_proxy.py --port 9005 --ca_file $x/ca.pem --cert_file $x/server.pem &
python -u fake_azure.py &
for p in 5698 9000 9001 9002 9003 9004 9005 8080; do
  until python -c "import socket,sys; socket.create_connection(('127.0.0.1', $p), 1)" 2>/dev/null; do sleep 0.5; done
done
touch /certs/ready
echo "mock KMS servers ready"
wait
