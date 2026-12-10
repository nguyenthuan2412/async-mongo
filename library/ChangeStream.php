<?php
declare(strict_types=1);

namespace AsyncMongo;

use AsyncMongo\BSON\Document;
use AsyncMongo\BSON\Int64;
use AsyncMongo\Driver\Command;
use AsyncMongo\Driver\Cursor;
use AsyncMongo\Driver\Exception\ConnectionException;
use AsyncMongo\Driver\Exception\ConnectionTimeoutException;
use AsyncMongo\Driver\Exception\ExecutionTimeoutException;
use AsyncMongo\Driver\Exception\RuntimeException as DriverRuntimeException;
use AsyncMongo\Driver\Exception\ServerException;
use AsyncMongo\Driver\Manager;
use AsyncMongo\Driver\Server;
use AsyncMongo\Exception\ResumeTokenException;

/**
 * Iterator over a change stream (mirrors MongoDB\ChangeStream).
 *
 *   $stream = $collection->watch();
 *   for ($stream->rewind(); true; $stream->next()) {
 *       if (!$stream->valid()) continue;          // nothing within maxAwaitTimeMS
 *       $event = $stream->current();
 *   }
 *
 * Resumes automatically after network errors and resumable server errors.
 */
class ChangeStream implements \Iterator
{
    public const CURSOR_NOT_FOUND = 43;

    private const RESUMABLE_CODES = [6, 7, 63, 89, 91, 133, 150, 189, 234, 262, 9001, 10107, 11600, 11602, 13388, 13435, 13436];

    private ?Cursor $cursor = null;
    private array|object|null $resumeToken = null;
    private array|object|null $current = null;
    private ?int $key = null;
    private int $counter = 0;
    private bool $hasAdvanced = false;
    private bool $returnedAny = false;
    private ?string $serverAddress = null;
    private array $typeMap;
    private bool $firstBatchEmpty = false;
    private ?object $operationTime = null;
    private int $maxWireVersion = 0;
    private bool $resumeNext = false;

    /** @internal use Collection::watch(), Database::watch() or Client::watch() */
    public function __construct(
        private Manager $manager,
        private ?string $databaseName,
        private ?string $collectionName,
        private array $pipeline,
        private array $options,
        Server $server,
    ) {
        $this->typeMap = $options['typeMap'] ?? ['root' => 'array', 'document' => 'array', 'array' => 'array'];
        if (isset($options['startAfter'])) $this->resumeToken = $options['startAfter'];
        elseif (isset($options['resumeAfter'])) $this->resumeToken = $options['resumeAfter'];
        $this->createCursor($server);
    }

    private function createCursor(?Server $server = null): void
    {
        $stage = [];
        foreach (['fullDocument', 'fullDocumentBeforeChange', 'showExpandedEvents'] as $k) {
            if (isset($this->options[$k])) $stage[$k] = $this->options[$k];
        }
        if ($this->databaseName === null) $stage['allChangesForCluster'] = true;
        if ($this->resumeToken !== null) {
            if (isset($this->options['startAfter']) && !$this->returnedAny) $stage['startAfter'] = $this->resumeToken;
            else $stage['resumeAfter'] = $this->resumeToken;
        } elseif (isset($this->options['startAtOperationTime'])) {
            $stage['startAtOperationTime'] = $this->options['startAtOperationTime'];
        } elseif ($this->operationTime !== null) {
            $stage['startAtOperationTime'] = $this->operationTime;
        }
        $cmd = [
            'aggregate' => $this->collectionName ?? 1,
            'pipeline' => array_merge([['$changeStream' => (object) $stage]], $this->pipeline),
            'cursor' => isset($this->options['batchSize']) ? ['batchSize' => $this->options['batchSize']] : new \stdClass(),
        ];
        foreach (['collation', 'comment'] as $k) {
            if (isset($this->options[$k])) $cmd[$k] = $this->options[$k];
        }
        $execOptions = [];
        foreach (['readConcern', 'readPreference', 'session', 'timeoutMS'] as $k) {
            if (isset($this->options[$k])) $execOptions[$k] = $this->options[$k];
        }
        if (isset($execOptions['readConcern']) && $execOptions['readConcern']->isDefault()) unset($execOptions['readConcern']);
        $server ??= Functions::selectServer($this->manager, $execOptions);
        // without maxAwaitTimeMS, the server waits up to a second for new events
        $command = new Command($cmd, isset($this->options['maxAwaitTimeMS']) ? ['maxAwaitTimeMS' => $this->options['maxAwaitTimeMS']] : []);
        $this->cursor = $server->executeReadCommand($this->databaseName ?? 'admin', $command, $execOptions);
        $this->cursor->setTypeMap($this->typeMap);
        $this->serverAddress = $server->getHost() . ':' . $server->getPort();
        $this->maxWireVersion = (int) ($server->getInfo()['maxWireVersion'] ?? 0);
        $this->hasAdvanced = false;
        $this->current = null;
        // change streams spec: an empty first batch caches its postBatchResumeToken; without any token, resume at the
        // operationTime of the aggregate
        $this->firstBatchEmpty = $this->cursor->bufferedCount() === 0;
        if ($this->firstBatchEmpty && ($pbrt = $this->cursor->getPostBatchResumeToken()) !== null) {
            $this->resumeToken = $pbrt;
        }
        if ($this->resumeToken === null && !isset($this->options['startAtOperationTime']) && $this->operationTime === null
            && $this->firstBatchEmpty && $this->maxWireVersion >= 7) {
            $this->operationTime = $this->cursor->__swmOperationTime();
        }
    }

    /** Change streams spec: network errors, CursorNotFound, then the ResumableChangeStreamError label (4.4+) or codes */
    private function isResumable(\Throwable $e): bool
    {
        if ($e instanceof ConnectionException) return true;
        if ($e instanceof ServerException) {
            if ($e->getCode() === self::CURSOR_NOT_FOUND) return true;
            if ($this->maxWireVersion >= 9) return $e->hasErrorLabel('ResumableChangeStreamError');
            return in_array($e->getCode(), self::RESUMABLE_CODES, true);
        }
        return false;
    }

    private function extractResumeToken(array|object $document): array|object
    {
        if ($document instanceof Document) {
            $token = $document->has('_id') ? $document->get('_id') : null;
        } elseif (is_array($document) || $document instanceof \ArrayAccess) {
            $token = $document['_id'] ?? null;
        } else {
            $token = $document->_id ?? null;
        }
        if ($token === null) throw ResumeTokenException::notFound();
        if (!is_array($token) && !is_object($token)) throw ResumeTokenException::invalidType($token);
        return $token;
    }

    private function onIteration(bool $incrementKey): void
    {
        if (!$this->cursor->valid()) {
            $this->current = null;
            $pbrt = $this->cursor->getPostBatchResumeToken();
            if ($pbrt !== null) $this->resumeToken = $pbrt;
            return;
        }
        $this->current = $this->cursor->current();
        $this->resumeToken = $this->extractResumeToken($this->current);
        if ($this->cursor->bufferedCount() <= 1 && ($pbrt = $this->cursor->getPostBatchResumeToken()) !== null) {
            $this->resumeToken = $pbrt;
        }
        if ($this->returnedAny) $this->counter++;
        $this->key = $this->counter;
        $this->returnedAny = true;
    }

    private function withResume(callable $step): void
    {
        if ($this->resumeNext) {
            // the previous iteration ran out of timeoutMS: this one starts with the resume
            $this->resumeNext = false;
            try { $this->cursor?->kill(); } catch (\Throwable) {}
            $this->createCursor();
        }
        for ($attempt = 0; ; $attempt++) {
            try {
                $step();
                return;
            } catch (DriverRuntimeException $e) {
                // CSOT: a timeout ends the iteration; the next one resumes the change stream
                if (($this->options['timeoutMS'] ?? 0) > 0 && ($e instanceof ExecutionTimeoutException || $e instanceof ConnectionTimeoutException)) {
                    $this->resumeNext = true;
                    throw $e;
                }
                if ($attempt > 0 || !$this->isResumable($e)) throw $e;
                try { $this->cursor?->kill(); } catch (\Throwable) {}
                $this->createCursor();
                if ($this->firstBatchEmpty) return; // the next getMore happens on the next iteration
                $this->cursor->rewind();
                $this->onIteration($this->returnedAny);
                if ($this->cursor->valid()) return;
                $step = fn () => null;
            }
        }
    }

    public function rewind(): void
    {
        $this->withResume(function () {
            if ($this->hasAdvanced || $this->firstBatchEmpty) return; // no getMore on rewind
            $this->cursor->rewind();
            $this->onIteration(false);
        });
    }

    public function next(): void
    {
        $this->withResume(function () {
            $this->hasAdvanced = true;
            $wasValid = $this->cursor->valid();
            $this->cursor->next();
            $this->onIteration($wasValid);
        });
    }

    public function valid(): bool
    {
        return $this->current !== null;
    }

    public function current(): array|object|null
    {
        return $this->current;
    }

    public function key(): ?int
    {
        return $this->current !== null ? $this->key : null;
    }

    public function getCursorId(): Int64
    {
        return $this->cursor->getId();
    }

    public function getResumeToken(): array|object|null
    {
        return $this->resumeToken;
    }
}
