<?php
// Empties the list of client-side encryption tests mongo-php-library marks incomplete because ext-mongodb cannot run
// them (Decimal128 range, named KMS providers, compact, ...): async-mongo runs them. Tests that need real cloud
// credentials still skip themselves.
$f = $argv[1];
$s = file_get_contents($f);
if (!str_contains($s, 'private static array $incompleteTests = [];')) {
    $s = preg_replace('/private static array \$incompleteTests = \[.*?\n    \];/s', 'private static array $incompleteTests = [];', $s, 1, $n);
    if ($n !== 1) {
        fwrite(STDERR, "cse-incomplete.php: \$incompleteTests not found in $f\n");
        exit(1);
    }
    file_put_contents($f, $s);
}
