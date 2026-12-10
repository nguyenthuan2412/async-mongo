# The mock KMS servers of mongodb-labs/drivers-evergreen-tools (.evergreen/csfle) for the client-side encryption tests:
# KMIP (5698), HTTP KMS with an expired certificate (9000), a wrong host name (9001), a required client certificate
# (9002), the KMS fail point server (9003), HTTP proxies (9004, 9005 with TLS) and a fake Azure IMDS (8080).
# cryptography 45: the aarch64 wheels of later releases crash with "Illegal instruction" on some ARM CPUs (Apple VMs)
FROM python:3.12-slim
ARG DET_REF=3766a22
RUN apt-get update && apt-get install -y --no-install-recommends git ca-certificates && rm -rf /var/lib/apt/lists/* \
 && pip install --no-cache-dir pykmip==0.11.0 cryptography==45.0.7 sqlalchemy==2.0.57 boto3 requests \
 && git clone -q https://github.com/mongodb-labs/drivers-evergreen-tools.git /det && git -C /det checkout -q "$DET_REF"
COPY start.sh /start.sh
CMD ["sh", "/start.sh"]
