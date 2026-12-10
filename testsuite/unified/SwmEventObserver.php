<?php

namespace MongoDB\Tests\UnifiedSpecTests;

use MongoDB\Driver\Monitoring\CommandFailedEvent;
use MongoDB\Driver\Monitoring\CommandStartedEvent;
use MongoDB\Driver\Monitoring\CommandSubscriber;
use MongoDB\Driver\Monitoring\CommandSucceededEvent;
use MongoDB\Driver\Monitoring\ConnectionPoolSubscriber;
use MongoDB\Driver\Monitoring\SDAMSubscriber;
use MongoDB\Tests\UnifiedSpecTests\Constraint\Matches;
use PHPUnit\Framework\Assert;
use stdClass;

use function PHPUnit\Framework\assertArrayHasKey;
use function PHPUnit\Framework\assertCount;
use function PHPUnit\Framework\assertGreaterThanOrEqual;
use function PHPUnit\Framework\assertIsObject;
use function PHPUnit\Framework\assertSame;
use function PHPUnit\Framework\assertThat;

/**
 * async-mongo addition: CMAP and SDAM events for the unified test runner (eventType "cmap" / "sdam", waitForEvent,
 * assertEventCount). Attached to one client's Manager, so it only sees that client's events.
 * Command events are recorded too, for waitForEvent / assertEventCount on command events; the stock EventObserver
 * keeps asserting expectEvents of type "command".
 */
final class SwmEventObserver implements CommandSubscriber, ConnectionPoolSubscriber, SDAMSubscriber
{
    public const CMAP = [
        'poolCreatedEvent' => 'ConnectionPoolCreatedEvent',
        'poolReadyEvent' => 'ConnectionPoolReadyEvent',
        'poolClearedEvent' => 'ConnectionPoolClearedEvent',
        'poolClosedEvent' => 'ConnectionPoolClosedEvent',
        'connectionCreatedEvent' => 'ConnectionCreatedEvent',
        'connectionReadyEvent' => 'ConnectionReadyEvent',
        'connectionClosedEvent' => 'ConnectionClosedEvent',
        'connectionCheckOutStartedEvent' => 'ConnectionCheckOutStartedEvent',
        'connectionCheckOutFailedEvent' => 'ConnectionCheckOutFailedEvent',
        'connectionCheckedOutEvent' => 'ConnectionCheckedOutEvent',
        'connectionCheckedInEvent' => 'ConnectionCheckedInEvent',
    ];
    public const SDAM = [
        'serverDescriptionChangedEvent' => 'ServerChangedEvent',
        'serverHeartbeatStartedEvent' => 'ServerHeartbeatStartedEvent',
        'serverHeartbeatSucceededEvent' => 'ServerHeartbeatSucceededEvent',
        'serverHeartbeatFailedEvent' => 'ServerHeartbeatFailedEvent',
        'topologyDescriptionChangedEvent' => 'TopologyChangedEvent',
        'topologyOpeningEvent' => 'TopologyOpeningEvent',
        'topologyClosedEvent' => 'TopologyClosedEvent',
        'serverOpeningEvent' => 'ServerOpeningEvent',
        'serverClosedEvent' => 'ServerClosedEvent',
    ];
    public const COMMAND = [
        'commandStartedEvent' => 'CommandStartedEvent',
        'commandSucceededEvent' => 'CommandSucceededEvent',
        'commandFailedEvent' => 'CommandFailedEvent',
    ];

    /** @var list<array{0: string, 1: object}> [spec name, event] of every event of an observed type, in order */
    private array $events = [];
    /** @var array<string, true> */
    private array $observe = [];
    /** @var array<string, string> class short name => spec name */
    private static array $byClass = [];
    /** like the stock EventObserver: only events of the test's operations, not those of setting up the entities */
    private bool $started = false;

    public function start(): void
    {
        $this->started = true;
    }

    public function __construct(array $observeEvents, private array $ignoreCommands, private Context $context)
    {
        if (!self::$byClass) {
            foreach (self::CMAP + self::SDAM + self::COMMAND as $name => $cls) self::$byClass[$cls] = $name;
        }
        foreach ($observeEvents as $e) $this->observe[$e] = true;
        $this->ignoreCommands['configureFailPoint'] = 1;
    }

    public static function wants(array $observeEvents): bool
    {
        foreach ($observeEvents as $e) {
            if (isset(self::CMAP[$e]) || isset(self::SDAM[$e])) return true;
        }
        return false;
    }

    public static function observesCmap(array $observeEvents): bool
    {
        foreach ($observeEvents as $e) {
            if (isset(self::CMAP[$e])) return true;
        }
        return false;
    }

    private function record(object $event): void
    {
        if (!$this->started) return;
        $short = substr(strrchr(swm_class($event), '\\'), 1);
        $name = self::$byClass[$short] ?? null;
        if ($name === null) return;
        if (isset(self::COMMAND[$name]) && isset($this->ignoreCommands[$event->getCommandName()])) return;
        if (isset($this->observe[$name])) $this->events[] = [$name, $event];
    }

    /* every type of event goes through record() */
    public function commandStarted(CommandStartedEvent $event): void { $this->record($event); }
    public function commandSucceeded(CommandSucceededEvent $event): void { $this->record($event); }
    public function commandFailed(CommandFailedEvent $event): void { $this->record($event); }
    public function connectionPoolCreated($event): void { $this->record($event); }
    public function connectionPoolReady($event): void { $this->record($event); }
    public function connectionPoolCleared($event): void { $this->record($event); }
    public function connectionPoolClosed($event): void { $this->record($event); }
    public function connectionCreated($event): void { $this->record($event); }
    public function connectionReady($event): void { $this->record($event); }
    public function connectionClosed($event): void { $this->record($event); }
    public function connectionCheckOutStarted($event): void { $this->record($event); }
    public function connectionCheckOutFailed($event): void { $this->record($event); }
    public function connectionCheckedOut($event): void { $this->record($event); }
    public function connectionCheckedIn($event): void { $this->record($event); }
    public function serverChanged($event): void { $this->record($event); }
    public function serverClosed($event): void { $this->record($event); }
    public function serverOpening($event): void { $this->record($event); }
    public function serverHeartbeatStarted($event): void { $this->record($event); }
    public function serverHeartbeatSucceeded($event): void { $this->record($event); }
    public function serverHeartbeatFailed($event): void { $this->record($event); }
    public function topologyChanged($event): void { $this->record($event); }
    public function topologyClosed($event): void { $this->record($event); }
    public function topologyOpening($event): void { $this->record($event); }

    /** expectEvents with eventType cmap / sdam */
    public function assert(string $eventType, array $expected, bool $ignoreExtraEvents, string $clientId): void
    {
        $types = $eventType === 'cmap' ? self::CMAP : self::SDAM;
        $actual = array_values(array_filter($this->events, fn ($e) => isset($types[$e[0]])));
        if ($ignoreExtraEvents) {
            assertGreaterThanOrEqual(count($expected), count($actual), "$clientId $eventType events: " . $this->describe($actual));
        } else {
            assertCount(count($expected), $actual, "$clientId $eventType events: " . $this->describe($actual));
        }
        foreach ($expected as $i => $exp) {
            assertIsObject($exp);
            $message = sprintf('%s %s event[%d] (actual: %s)', $clientId, $eventType, $i, $this->describe($actual));
            $exp = (array) $exp;
            assertCount(1, $exp);
            $name = array_key_first($exp);
            assertArrayHasKey($name, $types, $message);
            assertSame($name, $actual[$i][0], $message . ': type matches');
            Assert::assertTrue($this->matches($name, $actual[$i][1], $exp[$name], $message), $message);
        }
    }

    /** waitForEvent / assertEventCount: number of observed events matching {name: {fields}} */
    public function count(stdClass $spec): int
    {
        $spec = (array) $spec;
        assertCount(1, $spec);
        $name = array_key_first($spec);
        $n = 0;
        foreach ($this->events as [$en, $e]) {
            if ($en === $name && $this->matches($name, $e, $spec[$name], '', false)) $n++;
        }
        return $n;
    }

    private function describe(array $events): string
    {
        return implode(', ', array_map(fn ($e) => $e[0] . (method_exists($e[1], 'getReason') ? '(' . $e[1]->getReason() . ')' : ''), $events));
    }

    private function matches(string $name, object $e, stdClass $exp, string $message, bool $assert = true): bool
    {
        $ok = true;
        $check = function (bool $cond, string $what) use (&$ok, $assert, $message) {
            if (!$cond) {
                $ok = false;
                if ($assert) Assert::fail("$message: $what");
            }
        };
        foreach ((array) $exp as $field => $value) {
            switch ($field) {
                case 'reason':
                    $check($e->getReason() === $value, "reason: expected $value, got " . $e->getReason());
                    break;
                case 'hasServiceId':
                    $check(($e->getServiceId() !== null) === $value, 'hasServiceId');
                    break;
                case 'interruptInUseConnections':
                    $check($e->getInterruptInUseConnections() === $value, 'interruptInUseConnections');
                    break;
                case 'awaited':
                    $check($e->isAwaited() === $value, 'awaited');
                    break;
                case 'previousDescription':
                case 'newDescription':
                    $desc = $field === 'newDescription' ? $e->getNewDescription() : $e->getPreviousDescription();
                    foreach ((array) $value as $k => $v) {
                        if ($k === 'type') $check($desc->getType() === $v, "$field.type: expected $v, got " . $desc->getType());
                        else Assert::fail("$message: unsupported $field field $k");
                    }
                    break;
                case 'commandName':
                    $check($e->getCommandName() === $value, 'commandName');
                    break;
                case 'databaseName':
                    $check($e->getDatabaseName() === $value, 'databaseName');
                    break;
                case 'command':
                case 'reply':
                    $doc = $field === 'command' ? $e->getCommand() : $e->getReply();
                    if ($assert) {
                        assertThat($doc, new Matches($value, $this->context->getEntityMap()), "$message: $field matches");
                    } else {
                        try {
                            assertThat($doc, new Matches($value, $this->context->getEntityMap()));
                        } catch (\PHPUnit\Framework\ExpectationFailedException) {
                            $ok = false;
                        }
                    }
                    break;
                case 'hasServerConnectionId':
                    $check(($e->getServerConnectionId() !== null) === $value, 'hasServerConnectionId');
                    break;
                default:
                    Assert::fail("$message: unsupported $name field $field");
            }
        }
        return $ok;
    }
}
