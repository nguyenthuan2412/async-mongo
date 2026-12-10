# Mock services for the Enterprise authentication tests (testsuite/enterprise_auth.php):
#   - an OpenID Connect identity provider (discovery document and JWKS over https) for MONGODB-OIDC
#   - AWS STS (GetCallerIdentity with SigV4 verification, AssumeRoleWithWebIdentity) for MONGODB-AWS
#   - the EC2, ECS, Azure and GCP metadata endpoints on their link-local addresses (needs NET_ADMIN)
#   - an OpenLDAP server for PLAIN
# The tests container shares this container's network namespace, so 169.254.169.254, 169.254.170.2 and
# sts.amazonaws.com (via /etc/hosts) reach the mocks.
FROM python:3.12-slim
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        slapd ldap-utils openssl iproute2 \
    && rm -rf /var/lib/apt/lists/*
COPY mock.py start.sh slapd.conf users.ldif /opt/eauth/
CMD ["sh", "/opt/eauth/start.sh"]
