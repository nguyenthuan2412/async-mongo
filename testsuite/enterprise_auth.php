<?php
/**
 * Enterprise authentication against MongoDB Enterprise and mock identity services (docker/eauth):
 *   - PLAIN through OpenLDAP
 *   - MONGODB-AWS: credentials from the URI, the environment, ECS, EC2 IMDSv2 and AssumeRoleWithWebIdentity; the mock
 *     STS checks the SigV4 signature mongod forwards; credentials fetched from a metadata service are cached
 *   - MONGODB-OIDC: the callback (cached token, reauthentication on error 391), ENVIRONMENT test, k8s, azure and gcp
 * Every test runs in the blocking runtime, then inside Swoole (or OpenSwoole) when it is loaded.
 * docker compose --profile eauth run --rm eauth-tests. Env: SWM_EAUTH_HOST
 */
declare(strict_types=1);

use AsyncMongo\Driver\Command;
use AsyncMongo\Driver\Exception\AuthenticationException;
use AsyncMongo\Driver\Exception\InvalidArgumentException;
use AsyncMongo\Driver\Manager;
use AsyncMongo\Driver\Query;

$host = getenv('SWM_EAUTH_HOST') ?: 'eauth-mongod:27017';
const META = 'http://169.254.169.254';
const ACCOUNT = '123456789012';
$passed = $failed = 0;
$seq = 0;

function http(string $method, string $url, ?string $body = null): string
{
    $ctx = stream_context_create(['http' => ['method' => $method, 'content' => $body ?? '', 'ignore_errors' => true, 'timeout' => 10,
                                             'header' => "Content-Type: application/json\r\n"]]);
    $r = file_get_contents($url, false, $ctx);
    if ($r === false) throw new RuntimeException("$method $url failed");
    return $r;
}
function stats(): array { return json_decode(http('GET', META . '/__stats'), true) ?: []; }
function reset_mock(array $config = []): void
{
    http('POST', META . '/__reset');
    if ($config) http('POST', META . '/__config', json_encode($config));
}
function token(string $sub = 'swmuser', string $aud = 'swm-audience', int $exp = 3600, int $key = 1): string
{
    return http('GET', META . "/__jwt?sub=$sub&aud=$aud&exp=$exp&key=$key");
}
function clear_env(): void
{
    foreach (['AWS_ACCESS_KEY_ID', 'AWS_SECRET_ACCESS_KEY', 'AWS_SESSION_TOKEN', 'AWS_CONTAINER_CREDENTIALS_RELATIVE_URI',
              'AWS_WEB_IDENTITY_TOKEN_FILE', 'AWS_ROLE_ARN', 'AWS_ROLE_SESSION_NAME', 'OIDC_TOKEN_FILE',
              'AZURE_FEDERATED_TOKEN_FILE'] as $v) putenv($v);
}
/** a URI whose appname is unique, so that no test shares a client (and its cached credentials) with another */
function uri(string $userinfo, string $query): string
{
    global $host, $seq;
    $seq++;
    return "mongodb://$userinfo$host/?$query&appname=eauth-$seq-" . getmypid() . "&serverSelectionTimeoutMS=5000";
}
function app(string $uri): string { parse_str(parse_url($uri, PHP_URL_QUERY), $q); return $q['appname']; }
function whoami(Manager $m): string
{
    $s = $m->executeCommand('admin', new Command(['connectionStatus' => 1]))->toArray()[0];
    return $s->authInfo->authenticatedUsers[0]->user ?? '(none)';
}
/** a write and a read with the authenticated user */
function use_db(Manager $m): void
{
    $m->executeCommand('swm_eauth', new Command(['insert' => 'c', 'documents' => [['x' => 1]]]));
    $m->executeQuery('swm_eauth.c', new Query(['x' => 1], ['limit' => 1]))->toArray();
}
function admin(): Manager
{
    global $host;
    static $m;
    return $m ??= new Manager("mongodb://root:secret@$host/?authSource=admin&appname=eauth-admin");
}
function fail_point(string $appname, array $data, int $times = 1): void
{
    admin()->executeCommand('admin', new Command(['configureFailPoint' => 'failCommand', 'mode' => ['times' => $times],
                                                  'data' => $data + ['appName' => $appname]]));
}
/** the next find drops its connection: the retried find opens and authenticates a new one */
function reconnect(Manager $m, string $uri): void
{
    fail_point(app($uri), ['failCommands' => ['find'], 'closeConnection' => true]);
    $m->executeQuery('swm_eauth.c', new Query([], ['limit' => 1]))->toArray();
}
function same(mixed $a, mixed $b, string $what): void
{
    if ($a !== $b) throw new RuntimeException("$what: expected " . var_export($b, true) . ', got ' . var_export($a, true));
}
function throws(string $class, callable $fn, string $what): string
{
    try {
        $fn();
    } catch (Throwable $e) {
        if (!$e instanceof $class) throw new RuntimeException("$what: expected $class, got " . get_class($e) . ': ' . $e->getMessage());
        return $e->getMessage();
    }
    throw new RuntimeException("$what: no exception");
}

$tests = [];
$t = function (string $name, callable $fn) use (&$tests) { $tests[$name] = $fn; };

// ---------------------------------------------------------------- PLAIN (LDAP)
$t('PLAIN: LDAP user, authSource $external', function () {
    $m = new Manager(uri('swmldap:swmldappass@', 'authMechanism=PLAIN&authSource=$external'));
    same(whoami($m), 'swmldap', 'user');
    use_db($m);
});
$t('PLAIN: authSource defaults to $external', function () {
    $m = new Manager(uri('swmldap:swmldappass@', 'authMechanism=PLAIN'));
    same(whoami($m), 'swmldap', 'user');
});
$t('PLAIN: wrong password -> AuthenticationException', function () {
    throws(AuthenticationException::class, fn () => whoami(new Manager(uri('swmldap:nope@', 'authMechanism=PLAIN'))), 'bad password');
});

// ---------------------------------------------------------------- MONGODB-AWS
$role = 'arn:aws:sts::' . ACCOUNT . ':assumed-role/swmrole/*';   // mongod's user for every session of the role
$t('AWS: credentials in the URI (signature checked by the mock STS)', function () {
    reset_mock();
    $m = new Manager(uri('AKIDSWMUSER:swmusersecret@', 'authMechanism=MONGODB-AWS'));
    same(whoami($m), 'arn:aws:iam::' . ACCOUNT . ':user/swmuser', 'user');
    use_db($m);
    same(stats()['sts_caller'] ?? 0, 1, 'GetCallerIdentity calls');
});
$t('AWS: session token in authMechanismProperties', function () use ($role) {
    $m = new Manager(uri('AKIDSWMTEMP:swmtempsecret@', 'authMechanism=MONGODB-AWS&authMechanismProperties=AWS_SESSION_TOKEN:swm-session-token'));
    same(whoami($m), $role, 'user');
});
$t('AWS: wrong secret -> AuthenticationException', function () {
    throws(AuthenticationException::class, fn () => whoami(new Manager(uri('AKIDSWMUSER:wrong@', 'authMechanism=MONGODB-AWS'))), 'bad secret');
});
$t('AWS: missing session token -> AuthenticationException', function () {
    throws(AuthenticationException::class, fn () => whoami(new Manager(uri('AKIDSWMTEMP:swmtempsecret@', 'authMechanism=MONGODB-AWS'))), 'no token');
});
$t('AWS: credentials from the environment', function () {
    putenv('AWS_ACCESS_KEY_ID=AKIDSWMUSER');
    putenv('AWS_SECRET_ACCESS_KEY=swmusersecret');
    same(whoami(new Manager(uri('', 'authMechanism=MONGODB-AWS'))), 'arn:aws:iam::' . ACCOUNT . ':user/swmuser', 'user');
});
$t('AWS: environment with a session token, preferred over ECS', function () use ($role) {
    reset_mock();
    putenv('AWS_ACCESS_KEY_ID=AKIDSWMTEMP');
    putenv('AWS_SECRET_ACCESS_KEY=swmtempsecret');
    putenv('AWS_SESSION_TOKEN=swm-session-token');
    putenv('AWS_CONTAINER_CREDENTIALS_RELATIVE_URI=/v2/credentials/swm');
    same(whoami(new Manager(uri('', 'authMechanism=MONGODB-AWS'))), $role, 'user');
    same(stats()['ecs_creds'] ?? 0, 0, 'ECS calls');
});
$t('AWS: URI credentials preferred over the environment', function () {
    putenv('AWS_ACCESS_KEY_ID=AKIDSWMTEMP');
    putenv('AWS_SECRET_ACCESS_KEY=wrong');
    same(whoami(new Manager(uri('AKIDSWMUSER:swmusersecret@', 'authMechanism=MONGODB-AWS'))), 'arn:aws:iam::' . ACCOUNT . ':user/swmuser', 'user');
});
$t('AWS: ECS task credentials (AWS_CONTAINER_CREDENTIALS_RELATIVE_URI)', function () use ($role) {
    reset_mock();
    putenv('AWS_CONTAINER_CREDENTIALS_RELATIVE_URI=/v2/credentials/swm');
    $u = uri('', 'authMechanism=MONGODB-AWS');
    $m = new Manager($u);
    same(whoami($m), $role, 'user');
    use_db($m);
    reconnect($m, $u);
    same(stats()['ecs_creds'] ?? 0, 1, 'ECS calls (cached for the new connection)');
});
$t('AWS: EC2 instance credentials (IMDSv2), cached for new connections', function () use ($role) {
    reset_mock();
    $u = uri('', 'authMechanism=MONGODB-AWS');
    $m = new Manager($u);
    same(whoami($m), $role, 'user');
    reconnect($m, $u);
    use_db($m);
    $s = stats();
    same($s['ec2_creds'] ?? 0, 1, 'IMDS credential requests');
    same($s['ec2_token'] ?? 0, 1, 'IMDS token requests');
    same($s['sts_caller'] ?? 0, 2, 'GetCallerIdentity calls (one per connection)');
});
$t('AWS: EC2 credentials about to expire are fetched again', function () use ($role) {
    reset_mock(['expiration_s' => 120]);   // within the 5 minute refresh window
    $u = uri('', 'authMechanism=MONGODB-AWS');
    $m = new Manager($u);
    same(whoami($m), $role, 'user');
    reconnect($m, $u);
    same(stats()['ec2_creds'] ?? 0, 2, 'IMDS credential requests');
});
$t('AWS: AssumeRoleWithWebIdentity (AWS_WEB_IDENTITY_TOKEN_FILE, AWS_ROLE_ARN)', function () {
    reset_mock();
    $f = sys_get_temp_dir() . '/swm-web-identity';
    file_put_contents($f, 'swm-web-identity-token');
    putenv("AWS_WEB_IDENTITY_TOKEN_FILE=$f");
    putenv('AWS_ROLE_ARN=arn:aws:iam::' . ACCOUNT . ':role/swmwebrole');
    putenv('AWS_ROLE_SESSION_NAME=swm-web');
    $u = uri('', 'authMechanism=MONGODB-AWS');
    $m = new Manager($u);
    same(whoami($m), 'arn:aws:sts::' . ACCOUNT . ':assumed-role/swmwebrole/*', 'user');
    reconnect($m, $u);
    same(stats()['sts_assume'] ?? 0, 1, 'AssumeRoleWithWebIdentity calls');
});
$t('AWS: a web identity token the STS rejects -> AuthenticationException', function () {
    $f = sys_get_temp_dir() . '/swm-web-identity-bad';
    file_put_contents($f, 'not-the-token');
    putenv("AWS_WEB_IDENTITY_TOKEN_FILE=$f");
    putenv('AWS_ROLE_ARN=arn:aws:iam::' . ACCOUNT . ':role/swmwebrole');
    throws(AuthenticationException::class, fn () => whoami(new Manager(uri('', 'authMechanism=MONGODB-AWS'))), 'rejected token');
});

// ---------------------------------------------------------------- MONGODB-OIDC
$t('OIDC: callback, token cached for new connections', function () {
    $calls = [];
    $tok = token();
    $u = uri('', 'authMechanism=MONGODB-OIDC');
    $m = new Manager($u, [], ['oidcCallback' => function (array $p) use (&$calls, $tok) { $calls[] = $p; return ['accessToken' => $tok]; }]);
    same(whoami($m), 'swmidp/swmuser', 'user');
    use_db($m);
    reconnect($m, $u);
    same(count($calls), 1, 'callback calls');
    same($calls[0]['version'] ?? null, 1, 'callback version');
    if (!is_int($calls[0]['timeoutMS'] ?? null)) throw new RuntimeException('callback timeoutMS missing');
});
$t('OIDC: error 391 -> callback called again, command retried', function () {
    $n = 0;
    $u = uri('', 'authMechanism=MONGODB-OIDC');
    $m = new Manager($u, [], ['oidcCallback' => function () use (&$n) { $n++; return ['accessToken' => token()]; }]);
    same(whoami($m), 'swmidp/swmuser', 'user');
    fail_point(app($u), ['failCommands' => ['find'], 'errorCode' => 391]);
    $m->executeQuery('swm_eauth.c', new Query([], ['limit' => 1]))->toArray();
    same($n, 2, 'callback calls');
});
$t('OIDC: cached token rejected on a new connection -> new token, one retry', function () {
    $tokens = [token('swmuser', 'swm-audience', 3), token()];   // the first one expires in 3 s
    $n = 0;
    $u = uri('', 'authMechanism=MONGODB-OIDC');
    $m = new Manager($u, [], ['oidcCallback' => function () use (&$n, $tokens) { return ['accessToken' => $tokens[min($n++, 1)]]; }]);
    same(whoami($m), 'swmidp/swmuser', 'user');
    sleep(4);
    reconnect($m, $u);
    same($n, 2, 'callback calls');
});
$t('OIDC: token signed by an unknown key -> AuthenticationException', function () {
    $m = new Manager(uri('', 'authMechanism=MONGODB-OIDC'), [], ['oidcCallback' => fn () => ['accessToken' => token('swmuser', 'swm-audience', 3600, 2)]]);
    throws(AuthenticationException::class, fn () => whoami($m), 'unknown key');
});
$t('OIDC: expired token -> AuthenticationException', function () {
    $m = new Manager(uri('', 'authMechanism=MONGODB-OIDC'), [], ['oidcCallback' => fn () => ['accessToken' => token('swmuser', 'swm-audience', -60)]]);
    throws(AuthenticationException::class, fn () => whoami($m), 'expired');
});
$t('OIDC: an exception in the callback reaches the caller', function () {
    $m = new Manager(uri('', 'authMechanism=MONGODB-OIDC'), [], ['oidcCallback' => fn () => throw new DomainException('idp down')]);
    try {
        whoami($m);
        throw new RuntimeException('no exception');
    } catch (Throwable $e) {
        for ($x = $e; $x && !$x instanceof DomainException; $x = $x->getPrevious());
        if (!$x) throw new RuntimeException('expected the DomainException, got ' . get_class($e) . ': ' . $e->getMessage());
    }
});
$t('OIDC: ENVIRONMENT:test (OIDC_TOKEN_FILE)', function () {
    $f = sys_get_temp_dir() . '/swm-oidc-token';
    file_put_contents($f, token());
    putenv("OIDC_TOKEN_FILE=$f");
    same(whoami(new Manager(uri('', 'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:test'))), 'swmidp/swmuser', 'user');
});
$t('OIDC: ENVIRONMENT:k8s (AZURE_FEDERATED_TOKEN_FILE)', function () {
    $f = sys_get_temp_dir() . '/swm-k8s-token';
    file_put_contents($f, token());
    putenv("AZURE_FEDERATED_TOKEN_FILE=$f");
    same(whoami(new Manager(uri('', 'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:k8s'))), 'swmidp/swmuser', 'user');
});
$t('OIDC: ENVIRONMENT:azure, the username is the managed identity client id', function () {
    reset_mock();
    $u = uri('azureuser@', 'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:azure,TOKEN_RESOURCE:swm-audience');
    $m = new Manager($u);
    same(whoami($m), 'swmidp/azureuser', 'user');
    use_db($m);
    reconnect($m, $u);
    same(stats()['azure'] ?? 0, 1, 'IMDS calls (token cached)');
});
$t('OIDC: ENVIRONMENT:azure, wrong TOKEN_RESOURCE -> AuthenticationException', function () {
    throws(AuthenticationException::class, fn () => whoami(new Manager(uri('azureuser@',
        'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:azure,TOKEN_RESOURCE:other-audience'))), 'wrong audience');
});
$t('OIDC: ENVIRONMENT:gcp', function () {
    reset_mock();
    $m = new Manager(uri('', 'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:gcp,TOKEN_RESOURCE:swm-audience'));
    same(whoami($m), 'swmidp/gcpuser', 'user');
    same(stats()['gcp'] ?? 0, 1, 'metadata calls');
});
$t('OIDC: option validation -> InvalidArgumentException', function () {
    throws(InvalidArgumentException::class, fn () => new Manager(uri('u:p@', 'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:test')), 'password');
    throws(InvalidArgumentException::class, fn () => new Manager(uri('', 'authMechanism=MONGODB-OIDC&authMechanismProperties=ENVIRONMENT:azure')), 'TOKEN_RESOURCE');
    throws(InvalidArgumentException::class, fn () => new Manager(uri('', 'authMechanism=MONGODB-OIDC')), 'no token source');
    throws(InvalidArgumentException::class, fn () => new Manager(uri('', 'authMechanism=MONGODB-OIDC'), [], ['oidcCallback' => 'nope']), 'callable');
});

function run_all(string $label, array $tests): void
{
    global $passed, $failed;
    echo "$label\n";
    foreach ($tests as $name => $fn) {
        clear_env();
        try {
            $fn();
            echo "  \e[32m✓\e[0m $name\n";
            $passed++;
        } catch (Throwable $e) {
            echo "  \e[31m✗ $name\e[0m\n    " . get_class($e) . ': ' . $e->getMessage() . ' @ ' . basename($e->getFile()) . ':' . $e->getLine() . "\n";
            $failed++;
        }
    }
}

run_all('blocking', $tests);
if (extension_loaded('swoole') || extension_loaded('openswoole')) {
    $run = function_exists('Swoole\Coroutine\run') ? 'Swoole\Coroutine\run' : 'OpenSwoole\Coroutine::run';
    $run(function () use ($tests) {
        if (class_exists('Swoole\Runtime')) Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL);
        run_all('swoole (coroutines)', $tests);
    });
}
echo "\n$passed passed, $failed failed\n";
exit($failed ? 1 : 0);
