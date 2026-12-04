<?php
/**
 * Mutation fuzzer for the BSON / Extended JSON codecs. Run it under ASan (docker: SANITIZE=asan) to catch memory errors;
 * without ASan it still catches crashes, PHP errors and broken invariants.
 *
 * Seeds are the spec corpus (testsuite/spec/bson-corpus) plus a few generated documents. Every mutated input must either
 * throw a driver exception or decode into something that encodes, prints and re-parses consistently.
 *
 * Usage: php testsuite/fuzz_bson.php [iterations]   (env FUZZ_ITER, FUZZ_SEED)
 */
declare(strict_types=1);

use SwooleMongo\BSON\Document;
use SwooleMongo\BSON\PackedArray;
use SwooleMongo\Driver\Exception\Exception as DriverException;

$iter = (int) ($argv[1] ?? getenv('FUZZ_ITER') ?: 20000);
$seed = (int) (getenv('FUZZ_SEED') ?: 20261204);
mt_srand($seed);

$bsonSeeds = $jsonSeeds = [];
foreach (glob(__DIR__ . '/spec/bson-corpus/*.json') as $f) {
    $spec = json_decode(file_get_contents($f), true);
    foreach ($spec['valid'] ?? [] as $c) {
        $bsonSeeds[] = hex2bin($c['canonical_bson']);
        $jsonSeeds[] = $c['canonical_extjson'];
        if (isset($c['relaxed_extjson'])) $jsonSeeds[] = $c['relaxed_extjson'];
    }
    foreach ($spec['decodeErrors'] ?? [] as $c) $bsonSeeds[] = hex2bin($c['bson']);
    foreach ($spec['parseErrors'] ?? [] as $c) $jsonSeeds[] = $c['string'];
}
$deep = ['a' => ['b' => ['c' => [1, 2, ['d' => 'x']]]], 's' => str_repeat('é', 40), 'n' => null, 'f' => 1.5, 't' => true];
$bsonSeeds[] = (string) Document::fromPHP($deep);
$bsonSeeds[] = (string) Document::fromPHP(['arr' => range(0, 40), 'o' => new SwooleMongo\BSON\ObjectId()]);
$jsonSeeds[] = Document::fromPHP($deep)->toCanonicalExtendedJSON();

$typeMaps = [
    [],
    ['root' => 'array', 'document' => 'array', 'array' => 'array'],
    ['root' => 'object', 'document' => 'object', 'array' => 'array'],
    ['root' => 'bson', 'document' => 'bson', 'array' => 'bson'],
];

function mutate(string $s): string
{
    $n = strlen($s);
    switch (mt_rand(0, 9)) {
        case 0: /* flip random bits */
            for ($k = mt_rand(1, 4); $k > 0 && $n; $k--) { $i = mt_rand(0, $n - 1); $s[$i] = chr(ord($s[$i]) ^ (1 << mt_rand(0, 7))); }
            return $s;
        case 1: /* random byte */
            if ($n) $s[mt_rand(0, $n - 1)] = chr(mt_rand(0, 255));
            return $s;
        case 2: /* truncate */
            return substr($s, 0, mt_rand(0, $n));
        case 3: /* insert random bytes */
            $i = mt_rand(0, $n);
            return substr($s, 0, $i) . random_bytes(mt_rand(1, 8)) . substr($s, $i);
        case 4: /* delete a range */
            $i = mt_rand(0, $n); return substr($s, 0, $i) . substr($s, $i + mt_rand(1, 8));
        case 5: /* overwrite an int32 with an interesting value (lengths are the usual bug) */
            if ($n < 4) return $s;
            $v = [0, 1, 4, 5, -1, 0x7fffffff, -0x80000000, $n, $n - 4, $n + 1, mt_rand(0, 300)][mt_rand(0, 10)];
            $i = mt_rand(0, $n - 4);
            return substr_replace($s, pack('V', $v & 0xffffffff), $i, 4);
        case 6: /* set a byte to an interesting BSON type / boundary */
            if ($n) $s[mt_rand(0, $n - 1)] = chr([0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0B, 0x0C, 0x0F, 0x13, 0x7F, 0xFF, 0x80, 0xC0][mt_rand(0, 14)]);
            return $s;
        case 7: /* duplicate a chunk */
            if (!$n) return $s;
            $i = mt_rand(0, $n - 1); $len = mt_rand(1, min(16, $n - $i));
            return substr($s, 0, $i) . substr($s, $i, $len) . substr($s, $i);
        case 8: /* fix the outer length after mutating the body: reaches deeper code */
            if ($n < 5) return $s;
            $s[mt_rand(4, $n - 1)] = chr(mt_rand(0, 255));
            return substr_replace($s, pack('V', $n), 0, 4);
        default: /* splice with another seed */
            global $bsonSeeds;
            $o = $bsonSeeds[mt_rand(0, count($bsonSeeds) - 1)];
            return substr($s, 0, mt_rand(0, $n)) . substr($o, mt_rand(0, strlen($o)));
    }
}

function mutateJson(string $s): string
{
    $n = strlen($s);
    $tokens = ['{', '}', '[', ']', ':', ',', '"', '\\', '$oid', '$date', '$numberLong', '$binary', '$regularExpression',
               '$code', '$scope', '$dbPointer', '$timestamp', '$numberDecimal', '"\u0000"', '1e400', '-0', 'null', 'true',
               '"' . str_repeat('9', 30) . '"', '{"$numberLong":"9223372036854775808"}', "\xff", "\xc3"];
    switch (mt_rand(0, 4)) {
        case 0: if ($n) $s[mt_rand(0, $n - 1)] = chr(mt_rand(32, 126)); return $s;
        case 1: $i = mt_rand(0, $n); return substr($s, 0, $i) . $tokens[mt_rand(0, count($tokens) - 1)] . substr($s, $i);
        case 2: $i = mt_rand(0, $n); return substr($s, 0, $i) . substr($s, $i + mt_rand(1, 6));
        case 3: return substr($s, 0, mt_rand(0, $n));
        default: return str_repeat('{"a":', mt_rand(1, 120)) . '1' . str_repeat('}', mt_rand(1, 120));
    }
}

$stats = ['bson_ok' => 0, 'bson_err' => 0, 'json_ok' => 0, 'json_err' => 0];
$fail = static function (string $what, string $input, Throwable|string $e) use ($seed): never {
    fwrite(STDERR, "FUZZ FAILURE ($what) seed=$seed\ninput hex: " . bin2hex($input) . "\n"
        . ($e instanceof Throwable ? get_class($e) . ': ' . $e->getMessage() . "\n" . $e->getTraceAsString() : $e) . "\n");
    exit(1);
};

/** exercise every reader on a document that decoded */
function exercise(Document|PackedArray $d, array $typeMaps, bool $checkStable = false): void
{
    foreach ($typeMaps as $tm) $d->toPHP($tm);
    $c = $d->toCanonicalExtendedJSON();
    $r = $d->toRelaxedExtendedJSON();
    foreach ($d as $k => $v) { $d->has($k); $d->get($k); if ($v instanceof Document || $v instanceof PackedArray) exercise($v, $typeMaps); }
    /* invariant: canonical Extended JSON re-parses and prints the same (only for JSON input: BSON may repeat keys, JSON objects cannot) */
    if (!$checkStable) return;
    $again = Document::fromJSON($d instanceof Document ? $c : '{"a":' . $c . '}');
    if ($d instanceof Document && $again->toCanonicalExtendedJSON() !== $c) {
        throw new LogicException("canonical JSON is not stable:\n  $c\n  " . $again->toCanonicalExtendedJSON());
    }
    unset($r);
}

$t0 = microtime(true);
for ($i = 0; $i < $iter; $i++) {
    $in = mutate($bsonSeeds[mt_rand(0, count($bsonSeeds) - 1)]);
    if (mt_rand(0, 3) === 0) $in = mutate($in);
    try {
        $d = Document::fromBSON($in);
        exercise($d, $typeMaps);
        $stats['bson_ok']++;
    } catch (DriverException $e) {
        $stats['bson_err']++;
    } catch (Throwable $e) {
        $fail('bson', $in, $e);
    }

    $j = mutateJson($jsonSeeds[mt_rand(0, count($jsonSeeds) - 1)]);
    try {
        $d = Document::fromJSON($j);
        exercise($d, $typeMaps, true);
        $stats['json_ok']++;
    } catch (DriverException $e) {
        $stats['json_err']++;
    } catch (Throwable $e) {
        $fail('json', $j, $e);
    }
}
printf("fuzz_bson: %d iterations in %.1fs (seed %d): BSON %d decoded / %d rejected, JSON %d parsed / %d rejected\n",
    $iter, microtime(true) - $t0, $seed, $stats['bson_ok'], $stats['bson_err'], $stats['json_ok'], $stats['json_err']);
echo "OK\n";
