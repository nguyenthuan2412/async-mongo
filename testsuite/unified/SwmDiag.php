<?php

namespace MongoDB\Tests\UnifiedSpecTests;

use MongoDB\Driver\Monitoring\CommandFailedEvent;
use MongoDB\Driver\Monitoring\CommandStartedEvent;
use MongoDB\Driver\Monitoring\CommandSubscriber;
use MongoDB\Driver\Monitoring\CommandSucceededEvent;
use MongoDB\Driver\Monitoring\SDAMSubscriber;
use MongoDB\Driver\Server;

use function AsyncMongo\Driver\Monitoring\addSubscriber;

/**
 * async-mongo addition: a per-test trace of every command (with the server it went to), fail point and server
 * selection, printed when a test that expects an error gets none. Meant for failures that only show up in CI.
 */
final class SwmDiag implements CommandSubscriber, SDAMSubscriber
{
    /** @var list<string> */
    private static array $lines = [];
    private static ?self $instance = null;
    private static float $t0 = 0.0;

    public static function reset(): void
    {
        if (!self::$instance) {
            self::$instance = new self();
            addSubscriber(self::$instance);
        }
        self::$lines = [];
        self::$t0 = microtime(true);
    }

    public static function note(string $line): void
    {
        if (count(self::$lines) < 400) self::$lines[] = sprintf('%7.3f %s', microtime(true) - self::$t0, $line);
    }

    public static function failPoint(object $failPoint, Server $server): void
    {
        self::note(sprintf('failPoint %s on %s:%d (%s)', json_encode($failPoint), $server->getHost(), $server->getPort(), self::type($server)));
    }

    public static function dump(): string
    {
        return "\n--- async-mongo trace (time, event) ---\n" . implode("\n", self::$lines) . "\n---";
    }

    private static function type(Server $s): string
    {
        return [
            Server::TYPE_RS_PRIMARY => 'RSPrimary', Server::TYPE_RS_SECONDARY => 'RSSecondary', Server::TYPE_UNKNOWN => 'Unknown',
            Server::TYPE_STANDALONE => 'Standalone', Server::TYPE_MONGOS => 'Mongos',
        ][$s->getType()] ?? (string) $s->getType();
    }

    private static function cmd(object $e): string
    {
        return sprintf('%s %s:%d req=%d', $e->getCommandName(), $e->getHost(), $e->getPort(), $e->getRequestId());
    }

    public function commandStarted(CommandStartedEvent $event): void
    {
        $c = $event->getCommand();
        $extra = '';
        foreach (['lsid', 'txnNumber'] as $k) if (isset($c->$k)) $extra .= " $k";
        self::note('started   ' . self::cmd($event) . $extra . ' conn=' . ($event->getServerConnectionId() ?? '-'));
    }

    public function commandSucceeded(CommandSucceededEvent $event): void
    {
        self::note('succeeded ' . self::cmd($event));
    }

    public function commandFailed(CommandFailedEvent $event): void
    {
        self::note('failed    ' . self::cmd($event) . ' ' . $event->getError()->getMessage());
    }

    public function serverChanged($event): void
    {
        $prev = $event->getPreviousDescription()->getType();
        $new = $event->getNewDescription()->getType();
        self::note(sprintf('server    %s:%d %s -> %s', $event->getHost(), $event->getPort(), $prev, $new));
    }

    public function serverClosed($event): void {}
    public function serverOpening($event): void {}
    public function serverHeartbeatStarted($event): void {}
    public function serverHeartbeatSucceeded($event): void {}
    public function serverHeartbeatFailed($event): void {}
    public function topologyChanged($event): void {}
    public function topologyClosed($event): void {}
    public function topologyOpening($event): void {}
}
