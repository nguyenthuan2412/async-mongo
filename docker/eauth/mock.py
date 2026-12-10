"""Mock identity services for testsuite/enterprise_auth.php (standard library only).

https :8443 and :443 (sts.amazonaws.com)
  GET  /.well-known/openid-configuration, /jwks      the OIDC identity provider (issuer https://eauth-mock:8443)
  POST /  Action=GetCallerIdentity                    AWS STS, verifies the SigV4 signature mongod forwards
  GET  /?Action=AssumeRoleWithWebIdentity             AWS STS, for AWS_WEB_IDENTITY_TOKEN_FILE + AWS_ROLE_ARN
http 169.254.169.254:80                               EC2 IMDSv2, Azure IMDS, GCP metadata ("metadata" host)
http 169.254.170.2:80                                 ECS task credentials
Control (any listener): GET /__jwt?sub=&aud=&exp=&key=  a signed token; GET /__stats, POST /__reset, POST /__config
"""
import base64, datetime, hashlib, hmac, json, os, ssl, subprocess, threading, time, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ISSUER = "https://eauth-mock:8443"
ACCOUNT = "123456789012"
KEYS = {
    "AKIDSWMUSER": {"secret": "swmusersecret", "token": None, "arn": f"arn:aws:iam::{ACCOUNT}:user/swmuser"},
    "AKIDSWMTEMP": {"secret": "swmtempsecret", "token": "swm-session-token",
                    "arn": f"arn:aws:sts::{ACCOUNT}:assumed-role/swmrole/swm-session"},
    "AKIDSWMWEB": {"secret": "swmwebsecret", "token": "swm-web-token",
                   "arn": f"arn:aws:sts::{ACCOUNT}:assumed-role/swmwebrole/swm-web"},
}
WEB_ROLE = f"arn:aws:iam::{ACCOUNT}:role/swmwebrole"
WEB_TOKEN = "swm-web-identity-token"
lock = threading.Lock()
stats = {}
config = {"expiration_s": 3600}


def count(name):
    with lock:
        stats[name] = stats.get(name, 0) + 1


def b64u(b):
    return base64.urlsafe_b64encode(b).rstrip(b"=").decode()


def jwt(sub, aud, exp_in=3600, key="/certs/jwt-key.pem"):
    now = int(time.time())
    head = b64u(json.dumps({"alg": "RS256", "typ": "JWT", "kid": "swm1"}).encode())
    body = b64u(json.dumps({"iss": ISSUER, "sub": sub, "aud": aud, "iat": now, "nbf": now - 5, "exp": now + exp_in}).encode())
    sig = subprocess.run(["openssl", "dgst", "-sha256", "-sign", key], input=f"{head}.{body}".encode(),
                         capture_output=True, check=True).stdout
    return f"{head}.{body}.{b64u(sig)}"


def jwks():
    out = subprocess.run(["openssl", "rsa", "-in", "/certs/jwt-key.pem", "-noout", "-modulus"],
                         capture_output=True, check=True, text=True).stdout
    n = bytes.fromhex(out.strip().split("=", 1)[1])
    return {"keys": [{"kty": "RSA", "kid": "swm1", "use": "sig", "alg": "RS256", "n": b64u(n), "e": b64u(b"\x01\x00\x01")}]}


def creds(akid, iso=True):
    k = KEYS[akid]
    exp = time.time() + config["expiration_s"]
    return {"AccessKeyId": akid, "SecretAccessKey": k["secret"], "Token": k["token"],
            "Expiration": datetime.datetime.fromtimestamp(exp, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ") if iso else exp}


def sigv4_check(method, headers, body):
    """returns the caller's ARN, or an error message"""
    auth = headers.get("authorization", "")
    if not auth.startswith("AWS4-HMAC-SHA256 "):
        return None, "missing AWS4-HMAC-SHA256 authorization"
    parts = dict(p.strip().split("=", 1) for p in auth[len("AWS4-HMAC-SHA256 "):].split(","))
    akid, date, region, service, term = parts["Credential"].split("/")
    if akid not in KEYS:
        return None, f"unknown access key {akid}"
    k = KEYS[akid]
    if k["token"] and headers.get("x-amz-security-token") != k["token"]:
        return None, "bad session token"
    if not k["token"] and "x-amz-security-token" in headers:
        return None, "unexpected session token"
    signed = parts["SignedHeaders"].split(";")
    for h in ("host", "x-amz-date", "x-mongodb-server-nonce", "x-mongodb-gs2-cb-flag"):
        if h not in signed:
            return None, f"{h} not signed"
    canon = "\n".join([method, "/", "", "".join(f"{h}:{headers.get(h, '').strip()}\n" for h in signed),
                       ";".join(signed), hashlib.sha256(body).hexdigest()])
    scope = f"{date}/{region}/{service}/{term}"
    sts = "\n".join(["AWS4-HMAC-SHA256", headers.get("x-amz-date", ""), scope, hashlib.sha256(canon.encode()).hexdigest()])
    key = ("AWS4" + k["secret"]).encode()
    for part in (date, region, service, term):
        key = hmac.new(key, part.encode(), hashlib.sha256).digest()
    if not hmac.compare_digest(hmac.new(key, sts.encode(), hashlib.sha256).hexdigest(), parts["Signature"]):
        return None, "signature mismatch"
    return k["arn"], None


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        print("%s %s" % (self.server.server_address, fmt % args), flush=True)

    def reply(self, code, body, ctype="application/json"):
        if not isinstance(body, (bytes, str)):
            body = json.dumps(body)
        if isinstance(body, str):
            body = body.encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def hdrs(self):
        return {k.lower(): v for k, v in self.headers.items()}

    def do_PUT(self):
        n = int(self.headers.get("Content-Length") or 0)
        self.rfile.read(n)
        if self.path == "/latest/api/token" and self.headers.get("X-aws-ec2-metadata-token-ttl-seconds"):
            count("ec2_token")
            return self.reply(200, "swm-imds-token", "text/plain")
        self.reply(404, "not found", "text/plain")

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n)
        u = urllib.parse.urlparse(self.path)
        if u.path == "/__reset":
            with lock:
                stats.clear()
            config["expiration_s"] = 3600
            return self.reply(200, {})
        if u.path == "/__config":
            config.update(json.loads(body or b"{}"))
            return self.reply(200, config)
        form = urllib.parse.parse_qs(body.decode())
        if u.path == "/" and form.get("Action") == ["GetCallerIdentity"]:
            arn, error = sigv4_check("POST", self.hdrs(), body)
            count("sts_caller" if arn else "sts_caller_rejected")
            if not arn:
                print("STS rejected:", error, dict(self.headers), flush=True)
                return self.reply(403, {"Error": {"Code": "SignatureDoesNotMatch", "Message": error}})
            result = {"Arn": arn, "UserId": "AIDASWM", "Account": ACCOUNT}
            if "json" in self.headers.get("Accept", ""):
                return self.reply(200, {"GetCallerIdentityResponse": {"GetCallerIdentityResult": result,
                                                                      "ResponseMetadata": {"RequestId": "swm"}}})
            xml = ("<GetCallerIdentityResponse xmlns=\"https://sts.amazonaws.com/doc/2011-06-15/\"><GetCallerIdentityResult>"
                   f"<Arn>{arn}</Arn><UserId>AIDASWM</UserId><Account>{ACCOUNT}</Account></GetCallerIdentityResult>"
                   "<ResponseMetadata><RequestId>swm</RequestId></ResponseMetadata></GetCallerIdentityResponse>")
            return self.reply(200, xml, "text/xml")
        self.reply(404, {"error": "not found"})

    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = {k: v[0] for k, v in urllib.parse.parse_qs(u.query).items()}
        h = self.hdrs()
        p = u.path
        if p == "/__stats":
            with lock:
                return self.reply(200, dict(stats))
        if p == "/__jwt":
            return self.reply(200, jwt(q.get("sub", "swmuser"), q.get("aud", "swm-audience"), int(q.get("exp", 3600)),
                                       "/certs/jwt-key2.pem" if q.get("key") == "2" else "/certs/jwt-key.pem"), "text/plain")
        # OIDC identity provider
        if p == "/.well-known/openid-configuration":
            count("oidc_discovery")
            return self.reply(200, {"issuer": ISSUER, "jwks_uri": ISSUER + "/jwks", "authorization_endpoint": ISSUER + "/auth",
                                    "token_endpoint": ISSUER + "/token", "response_types_supported": ["code"],
                                    "subject_types_supported": ["public"], "id_token_signing_alg_values_supported": ["RS256"]})
        if p == "/jwks":
            count("oidc_jwks")
            return self.reply(200, jwks())
        # STS AssumeRoleWithWebIdentity (unsigned, the web identity token is the credential)
        if p == "/" and q.get("Action") == "AssumeRoleWithWebIdentity":
            ok = q.get("WebIdentityToken") == WEB_TOKEN and q.get("RoleArn") == WEB_ROLE
            count("sts_assume" if ok else "sts_assume_rejected")
            if not ok:
                return self.reply(403, {"Error": {"Code": "AccessDenied", "Message": "bad web identity token or role"}})
            c = creds("AKIDSWMWEB", iso=False)
            return self.reply(200, {"AssumeRoleWithWebIdentityResponse": {"AssumeRoleWithWebIdentityResult": {
                "Credentials": {"AccessKeyId": c["AccessKeyId"], "SecretAccessKey": c["SecretAccessKey"],
                                "SessionToken": c["Token"], "Expiration": c["Expiration"]},
                "AssumedRoleUser": {"Arn": KEYS["AKIDSWMWEB"]["arn"]}}}})
        # EC2 IMDSv2
        if p.startswith("/latest/meta-data/iam/security-credentials/"):
            if h.get("x-aws-ec2-metadata-token") != "swm-imds-token":
                return self.reply(401, "", "text/plain")
            role = p[len("/latest/meta-data/iam/security-credentials/"):]
            if role == "":
                return self.reply(200, "swmrole", "text/plain")
            if role == "swmrole":
                count("ec2_creds")
                c = creds("AKIDSWMTEMP")
                c.update({"Code": "Success", "Type": "AWS-HMAC"})
                return self.reply(200, c)
        # ECS
        if p == "/v2/credentials/swm":
            count("ecs_creds")
            c = creds("AKIDSWMTEMP")
            c["RoleArn"] = f"arn:aws:iam::{ACCOUNT}:role/swmrole"
            return self.reply(200, c)
        # Azure IMDS
        if p == "/metadata/identity/oauth2/token":
            if h.get("metadata") != "true" or q.get("api-version") != "2018-02-01" or "resource" not in q:
                return self.reply(400, {"error": "invalid_request"})
            count("azure")
            sub = q.get("client_id", "azureuser")
            return self.reply(200, {"access_token": jwt(sub, q["resource"]), "expires_in": "3600",
                                    "token_type": "Bearer", "resource": q["resource"]})
        # GCP metadata
        if p == "/computeMetadata/v1/instance/service-accounts/default/identity":
            if h.get("metadata-flavor") != "Google" or "audience" not in q:
                return self.reply(403, "", "text/plain")
            count("gcp")
            return self.reply(200, jwt("gcpuser", q["audience"]), "text/plain")
        self.reply(404, {"error": "not found"})


def serve(host, port, tls):
    srv = ThreadingHTTPServer((host, port), Handler)
    if tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain("/certs/server.pem", "/certs/server-key.pem")
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()


serve("0.0.0.0", 8443, True)
serve("0.0.0.0", 443, True)
serve("169.254.169.254", 80, False)
serve("169.254.170.2", 80, False)
print("eauth mock ready", flush=True)
threading.Event().wait()
