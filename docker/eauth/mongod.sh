#!/bin/sh
# MongoDB Enterprise with PLAIN (LDAP), MONGODB-AWS (STS at the mock) and MONGODB-OIDC (the mock identity provider).
# Runs as root: the mock CA goes into the system trust store, which mongod uses for STS and the identity provider.
set -e
until [ -f /certs/ready ]; do sleep 0.2; done
cp /certs/ca.pem /usr/local/share/ca-certificates/swm-eauth.crt
update-ca-certificates >/dev/null 2>&1
rm -f /tmp/ready
mkdir -p /tmp/db
mongod --bind_ip_all --port 27017 --dbpath /tmp/db --auth \
  --setParameter enableTestCommands=1 \
  --setParameter authenticationMechanisms=SCRAM-SHA-256,PLAIN,MONGODB-AWS,MONGODB-OIDC \
  --setParameter awsSTSUrl=https://eauth-mock:8443 \
  --setParameter 'oidcIdentityProviders=[{"issuer": "https://eauth-mock:8443", "audience": "swm-audience", "authNamePrefix": "swmidp", "useAuthorizationClaim": false, "supportsHumanFlows": false, "principalName": "sub"}]' \
  --ldapServers eauth-mock:389 --ldapTransportSecurity none --ldapBindMethod simple \
  --ldapUserToDNMapping '[{match: "(.+)", substitution: "uid={0},ou=people,dc=example,dc=org"}]' &
pid=$!
until mongosh --quiet --eval 'db.runCommand({ping: 1})' >/dev/null 2>&1; do sleep 0.5; done
mongosh --quiet admin --eval '
  db.createUser({user: "root", pwd: "secret", roles: ["root"]});
  db.auth("root", "secret");
  const ext = db.getSiblingDB("$external"), roles = [{role: "readWrite", db: "swm_eauth"}];
  for (const user of ["swmldap", "swmidp/swmuser", "swmidp/azureuser", "swmidp/gcpuser",
                      "arn:aws:iam::123456789012:user/swmuser", "arn:aws:sts::123456789012:assumed-role/swmrole/*",
                      "arn:aws:sts::123456789012:assumed-role/swmwebrole/*"]) {
    ext.createUser({user, roles});
  }'
touch /tmp/ready
wait $pid
