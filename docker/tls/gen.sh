#!/bin/sh
# Self-signed CA, a server certificate for "mongo-tls" and a client certificate for MONGODB-X509 (test only).
set -e
cd /certs
[ -f ready ] && exit 0
apk add --no-cache openssl >/dev/null
openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj "/O=swm-ca/CN=swm test CA" -keyout ca.key -out ca.pem 2>/dev/null
cat > server.ext <<X
subjectAltName = DNS:mongo-tls, DNS:localhost, IP:127.0.0.1
extendedKeyUsage = serverAuth
X
openssl req -newkey rsa:2048 -nodes -subj "/O=swm-server/CN=mongo-tls" -keyout server.key -out server.csr 2>/dev/null
openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days 3650 -extfile server.ext -out server.crt 2>/dev/null
cat server.crt server.key > server.pem
printf 'extendedKeyUsage = clientAuth\n' > client.ext
openssl req -newkey rsa:2048 -nodes -subj "/O=swm/OU=clients/CN=swmclient" -keyout client.key -out client.csr 2>/dev/null
openssl x509 -req -in client.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days 3650 -extfile client.ext -out client.crt 2>/dev/null
cat client.crt client.key > client.pem
# a CA that did not sign the server certificate
openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj "/O=other/CN=other CA" -keyout other-ca.key -out other-ca.pem 2>/dev/null
chmod 644 *.pem *.key
touch ready
