<?php
/**
 * The runtimes of the test suites (runtimes.php, soak.php), included at file scope: reads $name (swoole, openswoole,
 * swow, amp, react or blocking), loads the event loop library when needed (SWM_VENDOR: a composer autoload.php with
 * amphp/amp and / or react/async) and sets $rt, an Rt for that runtime.
 */
declare(strict_types=1);

if (in_array($name, ['amp', 'react'], true)) {
    $vendor = getenv('SWM_VENDOR') ?: '';
    if (!is_file($vendor)) { echo "$name: set SWM_VENDOR to a composer autoload.php with amphp/amp or react/async\n"; exit(1); }
    require $vendor;
} elseif ($name === 'blocking' && is_file((string) getenv('SWM_VENDOR'))) {
    require getenv('SWM_VENDOR'); // blocking code with an event loop library installed, loaded, not running
    class_exists('Revolt\\EventLoop');
}

interface Rt
{
    /** runs fns concurrently, returns their results in order */
    public function parallel(array $fns): array;
    public function sleep(float $s): void;
    public function main(callable $fn): void;
    public function expected(): string;
}

$rt = match ($name) {
    'swoole', 'openswoole' => new class ($name) implements Rt {
        private string $ns;
        public function __construct(private string $n) { $this->ns = $n === 'openswoole' ? 'OpenSwoole' : 'Swoole'; }
        public function parallel(array $fns): array
        {
            $co = "$this->ns\\Coroutine";
            $ch = new ("$this->ns\\Coroutine\\Channel")(count($fns));
            foreach ($fns as $i => $fn) {
                $co::create(function () use ($fn, $i, $ch) {
                    try { $ch->push([$i, $fn(), null]); } catch (Throwable $e) { $ch->push([$i, null, $e]); }
                });
            }
            $out = [];
            for ($k = count($fns); $k > 0; $k--) {
                [$i, $r, $e] = $ch->pop();
                if ($e) throw $e;
                $out[$i] = $r;
            }
            ksort($out);
            return $out;
        }
        public function sleep(float $s): void { $this->ns === "OpenSwoole" ? OpenSwoole\Coroutine::usleep((int) ($s * 1e6)) : ("$this->ns\\Coroutine")::sleep($s); }
        public function main(callable $fn): void
        {
            if ($this->n === 'openswoole') { OpenSwoole\Runtime::enableCoroutine(OpenSwoole\Runtime::HOOK_ALL); OpenSwoole\Coroutine::run($fn); }
            else { Swoole\Runtime::enableCoroutine(SWOOLE_HOOK_ALL); Swoole\Coroutine\run($fn); }
        }
        public function expected(): string { return $this->n; }
    },
    'swow' => new class implements Rt {
        public function parallel(array $fns): array
        {
            $out = [];
            $wg = new Swow\Sync\WaitGroup();
            foreach ($fns as $i => $fn) {
                $wg->add();
                Swow\Coroutine::run(function () use ($fn, $i, &$out, $wg) { try { $out[$i] = $fn(); } finally { $wg->done(); } });
            }
            $wg->wait();
            ksort($out);
            return $out;
        }
        public function sleep(float $s): void { usleep((int) ($s * 1e6)); }
        public function main(callable $fn): void { $fn(); }
        public function expected(): string { return 'swow'; }
    },
    'amp' => new class implements Rt {
        public function parallel(array $fns): array { $r = Amp\Future\await(array_map(fn ($f) => Amp\async($f), $fns)); ksort($r); return $r; }
        public function sleep(float $s): void { Amp\delay($s); }
        public function main(callable $fn): void { Amp\async($fn)->await(); }
        public function expected(): string { return 'revolt'; }
    },
    'react' => new class implements Rt {
        public function parallel(array $fns): array { return React\Async\await(React\Promise\all(array_map(fn ($f) => React\Async\async($f)(), $fns))); }
        public function sleep(float $s): void { React\Async\delay($s); }
        public function main(callable $fn): void { React\Async\await(React\Async\async($fn)()); }
        public function expected(): string { return 'react'; }
    },
    default => new class implements Rt {
        public function parallel(array $fns): array { return array_map(fn ($f) => $f(), $fns); }
        public function sleep(float $s): void { usleep((int) ($s * 1e6)); }
        public function main(callable $fn): void { $fn(); }
        public function expected(): string { return 'blocking'; }
    },
};
