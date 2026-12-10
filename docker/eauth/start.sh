#!/bin/sh
# Certificates (a CA, one server certificate for every mock), the JWT signing key, LDAP, then the mocks.
set -e
c=/certs
rm -f $c/ready
cd $c
if [ ! -f ca.pem ]; then
  openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj /CN=swm-eauth-ca -keyout ca-key.pem -out ca.pem 2>/dev/null
  openssl req -newkey rsa:2048 -nodes -subj /CN=eauth-mock -keyout server-key.pem -out server.csr 2>/dev/null
  printf 'subjectAltName=DNS:eauth-mock,DNS:sts.amazonaws.com,DNS:localhost,IP:127.0.0.1\n' > ext.cnf
  openssl x509 -req -in server.csr -CA ca.pem -CAkey ca-key.pem -CAcreateserial -days 30 -extfile ext.cnf -out server.pem 2>/dev/null
  openssl genrsa -out jwt-key.pem 2048 2>/dev/null
  openssl genrsa -out jwt-key2.pem 2048 2>/dev/null   # a key the identity provider does not publish
  chmod 644 *.pem
fi

# the metadata services' link-local addresses
ip addr add 169.254.169.254/32 dev lo 2>/dev/null || true
ip addr add 169.254.170.2/32 dev lo 2>/dev/null || true

mkdir -p /var/lib/ldap-swm
rm -rf /var/lib/ldap-swm/*
slapadd -f /opt/eauth/slapd.conf -l /opt/eauth/users.ldif 2>/dev/null
slapd -f /opt/eauth/slapd.conf -h ldap:/// -u root

python3 -u /opt/eauth/mock.py &
pid=$!
# ready once every listener answers
for i in $(seq 1 100); do
  if python3 - <<'EOF' 2>/dev/null
import socket
for host, port in (("127.0.0.1", 8443), ("127.0.0.1", 443), ("169.254.169.254", 80), ("169.254.170.2", 80), ("127.0.0.1", 389)):
    socket.create_connection((host, port), 1).close()
EOF
  then touch $c/ready; break; fi
  sleep 0.2
done
wait $pid
