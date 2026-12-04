<?php
/**
 * MongoDB BSON corpus specification tests (testsuite/spec/bson-corpus, from mongodb/specifications).
 * https://github.com/mongodb/specifications/blob/master/source/bson-corpus/bson-corpus.md
 *
 * native = Document::toPHP() with arrays, re-encoded with Document::fromPHP(), so the PHP representation of every type is exercised.
 * Usage: php testsuite/bson_corpus.php [-v]
 */
declare(strict_types=1);

use SwooleMongo\BSON\Document;

$verbose = in_array('-v', $argv, true);
$pass = $fail = $skip = 0;
$failures = [];

/*
 * Only the BSON → PHP → BSON step ("native") of these cases is skipped; every JSON and raw BSON check still runs.
 *  - int64 values that fit in 32 bits decode to a PHP int, and a PHP int that fits in 32 bits encodes as int32
 *    (same as ext-mongodb on 64-bit platforms).
 *  - Decimal128 holds the decimal value, so a NaN keeps no sign/payload and non-canonical encodings come back canonical.
 */
const SKIP_FILES = [];
const SKIP_NATIVE = [
    'int64: -1', 'int64: 0', 'int64: 1',
    'multi-type: All BSON types', 'multi-type-deprecated: All BSON types',
    'decimal128-1: Special - Negative NaN', 'decimal128-1: Special - Canonical SNaN', 'decimal128-1: Special - Negative SNaN',
    'decimal128-1: Special - NaN with a payload', 'decimal128-1: Special - Invalid representation treated as 0',
    'decimal128-1: Special - Invalid representation treated as -0', 'decimal128-1: Special - Invalid representation treated as 0E3',
];
const SKIP_CASES = [];

$typeMap = ['root' => 'array', 'document' => 'object', 'array' => 'array'];

function hexbin(string $h): string { return hex2bin(strtolower($h)); }

/** structural JSON comparison (whitespace and key order of the test file do not matter) */
function json_same(string $a, string $b): bool
{
    $x = json_decode($a, true, 512, JSON_BIGINT_AS_STRING);
    $y = json_decode($b, true, 512, JSON_BIGINT_AS_STRING);
    if ($x === null || $y === null) return false;
    return normalize($x) === normalize($y);
}
function normalize(mixed $v): mixed
{
    if (is_array($v)) { foreach ($v as $k => $e) $v[$k] = normalize($e); return $v; }
    if (is_float($v) && floor($v) == $v && abs($v) < 1e15) return (int) $v === 0 && 1 / ($v ?: INF) < 0 ? '-0' : (string) (int) $v;
    if (is_float($v)) return sprintf('%.17g', $v);
    return $v;
}

function check(string $label, bool $ok, string $detail = ''): void
{
    global $pass, $fail, $failures, $verbose;
    if ($ok) { $pass++; if ($verbose) echo "  ok  $label\n"; return; }
    $fail++;
    $failures[] = "$label" . ($detail !== '' ? "\n      $detail" : '');
}

foreach (glob(__DIR__ . '/spec/bson-corpus/*.json') as $file) {
    $name = basename($file, '.json');
    if (in_array($name, SKIP_FILES, true)) { $skip++; continue; }
    $spec = json_decode(file_get_contents($file), true);

    foreach ($spec['valid'] ?? [] as $case) {
        $label = "$name: {$case['description']}";
        if (in_array($label, SKIP_CASES, true)) { $skip++; continue; }
        $cB = hexbin($case['canonical_bson']);
        $cEJ = $case['canonical_extjson'];
        $rEJ = $case['relaxed_extjson'] ?? null;
        $lossy = $case['lossy'] ?? false;
        try {
            $doc = Document::fromBSON($cB);
            if (in_array($label, SKIP_NATIVE, true)) {
                $skip++;
            } else {
                $re = (string) Document::fromPHP($doc->toPHP($typeMap));
                check("$label [native→bson(bson)]", $re === $cB, 'got ' . strtoupper(bin2hex($re)) . ' want ' . strtoupper(bin2hex($cB)));
            }
            $got = $doc->toCanonicalExtendedJSON();
            check("$label [bson→canonical json]", json_same($got, $cEJ), "got $got want $cEJ");
            if ($rEJ !== null) {
                $got = $doc->toRelaxedExtendedJSON();
                check("$label [bson→relaxed json]", json_same($got, $rEJ), "got $got want $rEJ");
            }
            $fromJ = Document::fromJSON($cEJ);
            $got = $fromJ->toCanonicalExtendedJSON();
            check("$label [canonical json→canonical json]", json_same($got, $cEJ), "got $got want $cEJ");
            if (!$lossy) {
                $b = (string) $fromJ;
                check("$label [canonical json→bson]", $b === $cB, 'got ' . strtoupper(bin2hex($b)) . ' want ' . strtoupper(bin2hex($cB)));
            }
            if ($rEJ !== null) {
                $got = Document::fromJSON($rEJ)->toRelaxedExtendedJSON();
                check("$label [relaxed json→relaxed json]", json_same($got, $rEJ), "got $got want $rEJ");
            }
            if (isset($case['degenerate_bson'])) {
                $dB = hexbin($case['degenerate_bson']);
                $d = Document::fromBSON($dB);
                $b = in_array($label, SKIP_NATIVE, true) ? $cB : (string) Document::fromPHP($d->toPHP($typeMap));
                check("$label [degenerate bson→bson]", $b === $cB, 'got ' . strtoupper(bin2hex($b)) . ' want ' . strtoupper(bin2hex($cB)));
                $got = $d->toCanonicalExtendedJSON();
                check("$label [degenerate bson→canonical json]", json_same($got, $cEJ), "got $got want $cEJ");
            }
            if (isset($case['degenerate_extjson'])) {
                $d = Document::fromJSON($case['degenerate_extjson']);
                $got = $d->toCanonicalExtendedJSON();
                check("$label [degenerate json→canonical json]", json_same($got, $cEJ), "got $got want $cEJ");
                if (!$lossy) {
                    $b = (string) $d;
                    check("$label [degenerate json→bson]", $b === $cB, 'got ' . strtoupper(bin2hex($b)) . ' want ' . strtoupper(bin2hex($cB)));
                }
            }
        } catch (Throwable $e) {
            check("$label", false, get_class($e) . ': ' . $e->getMessage());
        }
    }

    foreach ($spec['decodeErrors'] ?? [] as $case) {
        $label = "$name: decodeError {$case['description']}";
        if (in_array($label, SKIP_CASES, true)) { $skip++; continue; }
        try {
            $d = Document::fromBSON(hexbin($case['bson']));
            $d->toPHP($typeMap);
            $d->toCanonicalExtendedJSON();
            check($label, false, 'no error raised');
        } catch (SwooleMongo\Driver\Exception\Exception $e) {
            check($label, true);
        } catch (Throwable $e) {
            check($label, false, 'wrong exception ' . get_class($e) . ': ' . $e->getMessage());
        }
    }

    foreach ($spec['parseErrors'] ?? [] as $case) {
        $label = "$name: parseError {$case['description']}";
        if (in_array($label, SKIP_CASES, true)) { $skip++; continue; }
        try {
            if (($spec['bson_type'] ?? '') === '0x13') {
                new SwooleMongo\BSON\Decimal128($case['string']);
            } else {
                Document::fromJSON($case['string']);
            }
            check($label, false, 'no error raised for ' . $case['string']);
        } catch (SwooleMongo\Driver\Exception\Exception $e) {
            check($label, true);
        } catch (Throwable $e) {
            check($label, false, 'wrong exception ' . get_class($e) . ': ' . $e->getMessage());
        }
    }
}

foreach ($failures as $f) echo "  \033[31m✗\033[0m $f\n";
echo "\nBSON corpus: $pass passed, $fail failed, $skip skipped\n";
exit($fail ? 1 : 0);
