<?php
/**
 * MongoDB connection string specification tests (testsuite/spec/connection-string, from mongodb/specifications).
 * https://github.com/mongodb/specifications/blob/master/source/connection-string/connection-string-spec.md
 *
 * Parses each URI without connecting (Manager::__swmParseUri) and checks hosts, credentials and options.
 * Invalid URIs must throw InvalidArgumentException, and the message must never contain the password.
 * Usage: php testsuite/uri_spec.php [-v]
 */
declare(strict_types=1);

use SwooleMongo\Driver\Exception\InvalidArgumentException;
use SwooleMongo\Driver\Manager;

$verbose = in_array('-v', $argv, true);
$pass = $fail = 0;
$failures = [];

function check(string $label, bool $ok, string $detail = ''): void
{
    global $pass, $fail, $failures, $verbose;
    if ($ok) { $pass++; if ($verbose) echo "  ok  $label\n"; return; }
    $fail++;
    $failures[] = $label . ($detail !== '' ? "\n      $detail" : '');
}

/** URI option values are strings; compare them to the spec's typed JSON values */
function same_value(mixed $want, mixed $got): bool
{
    if (is_bool($want)) return is_bool($got) ? $got === $want : in_array(strtolower((string) $got), $want ? ['true'] : ['false'], true);
    if (is_int($want)) return is_numeric($got) && (int) $got === $want && (string) (int) $got === (string) $got;
    if (is_array($want)) {
        if (!is_array($got) || count($want) !== count($got)) return false;
        foreach ($want as $k => $v) {
            if (!array_key_exists($k, $got) || !same_value($v, $got[$k])) return false;
        }
        return true;
    }
    return (string) $want === (string) $got;
}

const SENTINELS = ['sentinelpassword1234', '%53%45%4e%54%49%4e%45%4c%70%61%73%73%77%6f%72%64%31%32%33%34'];
function discloses(string $msg): bool
{
    foreach (SENTINELS as $s) if (str_contains(strtolower($msg), $s)) return true;
    return false;
}

/* Accepting or rejecting is both fine here; no error, warning or debug output may contain the sentinel credential. */
function disclosure_case(string $label, string $uri): void
{
    $out = [];
    set_error_handler(function (int $no, string $msg) use (&$out) { $out[] = $msg; return true; });
    try {
        Manager::__swmParseUri($uri);
        $m = new Manager($uri);
        $out[] = print_r($m, true);
        $out[] = var_export($m, true);
        $out[] = (string) json_encode((array) $m);
    } catch (Throwable $e) {
        for ($x = $e; $x; $x = $x->getPrevious()) { $out[] = $x->getMessage(); $out[] = (string) $x; }
    } finally {
        restore_error_handler();
    }
    $leak = array_values(array_filter($out, 'discloses'));
    check($label, !$leak, $leak ? 'discloses the credential: ' . substr($leak[0], 0, 300) : '');
}

/* Prose test 1: string, debug and serialized representations of a client built from a URI with credentials */
function redaction_prose(): void
{
    $uri = 'mongodb://SENTINELuser5678:SENTINELpassword1234@localhost:27017/db';
    $reps = [];
    $m = new Manager($uri);
    $reps[] = print_r($m, true);
    $reps[] = var_export($m, true);
    ob_start(); var_dump($m); $reps[] = ob_get_clean();
    if (class_exists(SwooleMongo\Client::class)) {
        $c = new SwooleMongo\Client($uri);
        $reps[] = print_r($c, true);
        ob_start(); var_dump($c); $reps[] = ob_get_clean();
        $reps[] = var_export($c->__debugInfo(), true);
    }
    $leak = array_values(array_filter($reps, fn ($r) => stripos($r, 'SENTINELuser5678') !== false || discloses($r)));
    check('prose: client representations are redacted', !$leak, $leak ? substr($leak[0], 0, 400) : '');
}
redaction_prose();

foreach (glob(__DIR__ . '/spec/connection-string/*.json') as $file) {
    $name = basename($file, '.json');
    foreach (json_decode(file_get_contents($file), true)['tests'] as $t) {
        $label = "$name: {$t['description']}";
        if ($name === 'credential-disclosure') { disclosure_case($label, $t['uri']); continue; }
        $valid = $t['valid'] ?? false;
        try {
            $info = Manager::__swmParseUri($t['uri']);
        } catch (InvalidArgumentException $e) {
            if ($valid) { check($label, false, "unexpected error: {$e->getMessage()}"); continue; }
            check($label, true);
            continue;
        } catch (Throwable $e) {
            check($label, false, 'wrong exception ' . get_class($e) . ": {$e->getMessage()}");
            continue;
        }
        if (!$valid) { check($label, false, "accepted invalid URI {$t['uri']}"); continue; }

        $errs = [];
        if (isset($t['hosts'])) {
            $got = array_map(fn ($h) => $h['host'] . ':' . ($h['port'] ?? '-'), $info['hosts']);
            $want = array_map(fn ($h) => ($h['type'] === 'unix' ? $h['host'] : strtolower($h['host'])) . ':' . ($h['type'] === 'unix' ? '-' : ($h['port'] ?? 27017)), $t['hosts']);
            if ($got !== $want) $errs[] = 'hosts ' . json_encode($got) . ' want ' . json_encode($want);
        }
        if (isset($t['auth'])) {
            foreach (['username' => 'username', 'password' => 'password', 'db' => 'db'] as $k => $ik) {
                if (array_key_exists($k, $t['auth']) && $t['auth'][$k] !== $info[$ik]) {
                    $errs[] = "auth.$k " . json_encode($info[$ik]) . ' want ' . json_encode($t['auth'][$k]);
                }
            }
        }
        foreach ($t['options'] ?? [] as $k => $want) {
            $lk = strtolower($k);
            $got = $lk === 'authmechanismproperties' ? ($info['authMechanismProperties'] ?? null) : ($info['options'][$lk] ?? null);
            if ($got === null || !same_value($want, $got)) $errs[] = "option $k " . json_encode($got) . ' want ' . json_encode($want);
        }
        check($label, !$errs, implode("\n      ", $errs) . "\n      uri: {$t['uri']}");
    }
}

foreach ($failures as $f) echo "  \033[31m✗\033[0m $f\n";
echo "\nConnection string spec: $pass passed, $fail failed\n";
exit($fail ? 1 : 0);
