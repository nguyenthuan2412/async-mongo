<?php

namespace MongoDB\Tests\UnifiedSpecTests;

use MongoDB\Client;
use MongoDB\Driver\Exception\Exception as DriverException;
use MongoDB\Driver\ReadPreference;
use MongoDB\Driver\Server;
use PHPUnit\Framework\Assert;
use Throwable;

/**
 * async-mongo addition: runs every unified test inside one async runtime, and implements the "thread" entities of
 * the unified test format on top of it.
 *
 *   SWM_UNIFIED_RUNTIME = swoole | openswoole | swow | amp | react | blocking (default)
 *
 * swoole / openswoole: each test runs in Coroutine\run(), threads are coroutines.
 * swow:                the main program is a coroutine already, threads are Swow coroutines.
 * amp / react:         each test runs in a fiber (Amp\async / React\Async\async) on the Revolt / React loop, threads
 *                      are fibers too. The composer autoloader with amphp/amp or react/async comes from SWM_VENDOR.
 * blocking:            no scheduler; runOnThread runs the operation right away.
 *
 * Threads take their operations from a queue, so operations of one thread stay in order while threads overlap.
 */
final class SwmThread
{
    /** @var list<Operation> */
    private array $queue = [];
    private bool $closing = false;
    private bool $done = false;
    private ?Throwable $error = null;

    public static function runtime(): string
    {
        return getenv('SWM_UNIFIED_RUNTIME') ?: 'blocking';
    }

    public static function concurrent(): bool
    {
        return self::runtime() !== 'blocking';
    }

    public static function create(): self
    {
        $t = new self();
        if (self::concurrent()) {
            self::spawn(function () use ($t) {
                try {
                    while (true) {
                        if ($t->queue) {
                            $op = array_shift($t->queue);
                            if ($t->error) continue;
                            try {
                                $op->assert();
                            } catch (Throwable $e) {
                                $t->error = $e;
                            }

                            continue;
                        }

                        if ($t->closing) break;
                        self::sleep(0.001);
                    }
                } finally {
                    $t->done = true;
                }
            });
        }

        return $t;
    }

    public function run(Operation $op): void
    {
        if (self::concurrent()) {
            $this->queue[] = $op;

            return;
        }

        try {
            $op->assert();
        } catch (Throwable $e) {
            $this->error ??= $e;
        }
    }

    public function wait(): void
    {
        if (self::concurrent()) {
            $this->closing = true;
            $deadline = microtime(true) + 30;
            while (! $this->done) {
                if (microtime(true) > $deadline) Assert::fail('Timed out waiting for thread');
                self::sleep(0.002);
            }
        }

        if ($this->error) {
            $e = $this->error;
            $this->error = null;
            throw $e;
        }
    }

    private static function spawn(callable $fn): void
    {
        match (self::runtime()) {
            'swoole' => \Swoole\Coroutine::create($fn),
            'openswoole' => \OpenSwoole\Coroutine::create($fn),
            'swow' => \Swow\Coroutine::run($fn),
            'amp' => \Amp\async($fn),
            'react' => \React\Async\async($fn)(),
        };
    }

    /**
     * Sleeps without blocking the other threads. The driver monitors servers when it selects one (there is no
     * background monitor), so poke server selection to let the topology move forward.
     */
    public static function sleep(float $seconds, ?Client $client = null): void
    {
        switch (self::runtime()) {
            case 'swoole':
                \Swoole\Coroutine::sleep($seconds);
                break;
            case 'openswoole':
                \OpenSwoole\Coroutine::usleep((int) ($seconds * 1e6));
                break;
            case 'amp':
                \Amp\delay($seconds);
                break;
            case 'react':
                \React\Async\delay($seconds);
                break;
            default: // swow hooks usleep(); blocking really sleeps
                usleep((int) ($seconds * 1e6));
        }

        if ($client) {
            try {
                $client->getManager()->selectServer(new ReadPreference(ReadPreference::PRIMARY_PREFERRED));
            } catch (DriverException) {
            }
        }
    }

    /** @return array{type: string, primary: ?string} */
    public static function topology(Client $client): array
    {
        $types = [];
        $primary = null;
        foreach ($client->getManager()->getServers() as $s) {
            $types[$s->getType()] = true;
            if ($s->getType() === Server::TYPE_RS_PRIMARY) $primary = $s->getHost() . ':' . $s->getPort();
        }

        $type = match (true) {
            $primary !== null => 'ReplicaSetWithPrimary',
            isset($types[Server::TYPE_RS_SECONDARY]) || isset($types[Server::TYPE_RS_ARBITER])
                || isset($types[Server::TYPE_RS_OTHER]) || isset($types[Server::TYPE_RS_GHOST]) => 'ReplicaSetNoPrimary',
            isset($types[Server::TYPE_MONGOS]) => 'Sharded',
            isset($types[Server::TYPE_LOAD_BALANCER]) => 'LoadBalanced',
            isset($types[Server::TYPE_STANDALONE]) => 'Single',
            default => 'Unknown',
        };

        return ['type' => $type, 'primary' => $primary];
    }

    /** Runs one test inside the scheduler of SWM_UNIFIED_RUNTIME; exceptions are carried out and rethrown. */
    public static function runTest(callable $fn): void
    {
        SwmDiag::reset();
        $error = null;
        $wrapped = function () use ($fn, &$error) {
            try {
                $fn();
            } catch (Throwable $e) {
                $error = $e;
            }
        };
        switch (self::runtime()) {
            case 'swoole':
                \Swoole\Coroutine\run($wrapped);
                break;
            case 'openswoole':
                \OpenSwoole\Coroutine::run($wrapped);
                break;
            case 'amp':
                \Amp\async($wrapped)->await();
                break;
            case 'react':
                \React\Async\await(\React\Async\async($wrapped)());
                break;
            default: // blocking; swow: the main program is a coroutine
                $wrapped();
        }

        if (getenv('SWM_FD_TRACE')) {
            gc_collect_cycles();
            file_put_contents('/tmp/fdtrace.log', count(scandir('/dev/fd')) . ' ' . ($GLOBALS['swm_last'] ?? '') . "\n", FILE_APPEND);
        }

        if ($error) throw $error;
    }
}
