<?php
/**
 * php report.php <results dir> <driver>...  ->  markdown: median ops/s per workload and driver, with the min–max
 * of the rounds underneath. A row's best median is bold only when its worst round beats every other driver's best
 * round; otherwise the leaders overlap and nobody is marked.
 */
[$dir, $drivers] = [$argv[1], array_slice($argv, 2)];
$label = ['swoole' => 'Swoole', 'openswoole' => 'OpenSwoole', 'swow' => 'Swow', 'amp' => 'AMPHP', 'react' => 'ReactPHP',
    'blocking' => 'blocking', 'node' => 'Node.js', 'java' => 'Java VT', 'javapt' => 'Java PT'];
$runs = [];   // workload => column => [ops/s per round]
$order = [];
foreach ($drivers as $d) {
    foreach (glob("$dir/$d.[0-9]*.json") as $f) {
        foreach (json_decode(file_get_contents($f), true) as $r) {
            $name = $r['name'];
            $col = $d;
            if (str_ends_with($name, ' (platform threads)')) { $name = substr($name, 0, -strlen(' (platform threads)')); $col = 'javapt'; }
            $order[$name] = true;
            $runs[$name][$col][] = $r['opsSec'];
        }
    }
}
$cols = $drivers;
if (in_array('java', $drivers, true)) $cols[] = 'javapt';
$med = function (array $v) { sort($v); $n = count($v); return $n % 2 ? $v[intdiv($n, 2)] : ($v[$n / 2 - 1] + $v[$n / 2]) / 2; };
$fmt = fn (float $v) => $v >= 1000 ? number_format($v / 1000, 1) . 'k' : number_format($v);
$rounds = max(array_map(fn ($c) => max(array_map('count', $c)), $runs));
echo "Median of $rounds rounds, ops/s (min–max of the rounds below each median):\n\n";
echo '| Workload | ' . implode(' | ', array_map(fn ($c) => $label[$c] ?? $c, $cols)) . " |\n";
echo '|---|' . str_repeat('---:|', count($cols)) . "\n";
foreach (array_keys($order) as $name) {
    $row = $runs[$name];
    $meds = array_map($med, $row);
    arsort($meds);
    $top = array_key_first($meds);
    $clear = true;
    foreach ($row as $c => $v) if ($c !== $top && max($v) >= min($row[$top])) $clear = false;
    $cells = [];
    foreach ($cols as $c) {
        if (!isset($row[$c])) { $cells[] = ''; continue; }
        $m = number_format($meds[$c]);
        if ($c === $top && $clear && count($row) > 1) $m = "**$m**";
        $cells[] = "$m<br><sub>" . $fmt(min($row[$c])) . '–' . $fmt(max($row[$c])) . '</sub>';
    }
    echo "| $name | " . implode(' | ', $cells) . " |\n";
}
