<?php
/**
 * Atlas Search and Vector Search against mongodb/mongodb-atlas-local (mongod + mongot, no Atlas account):
 * search index management through the library, then $search, $searchMeta and $vectorSearch queries, in blocking mode
 * and inside Swoole (several coroutines querying at once). Env: SWM_ATLAS_URI
 */
declare(strict_types=1);

use AsyncMongo\Client;

$uri = getenv('SWM_ATLAS_URI') ?: 'mongodb://127.0.0.1:27300/?directConnection=true';
$passed = $failed = 0;

function same(mixed $a, mixed $b, string $what): void
{
    if ($a !== $b) throw new RuntimeException("$what: expected " . var_export($b, true) . ', got ' . var_export($a, true));
}
function check(string $name, callable $fn): void
{
    global $passed, $failed;
    try {
        $fn();
        echo "  \e[32m✓\e[0m $name\n";
        $passed++;
    } catch (Throwable $e) {
        echo "  \e[31m✗ $name\e[0m\n    " . get_class($e) . ': ' . $e->getMessage() . ' @ ' . basename($e->getFile()) . ':' . $e->getLine() . "\n";
        $failed++;
    }
}
/** search indexes build asynchronously: wait until every one is queryable */
function wait_queryable($coll, int $n): array
{
    $deadline = microtime(true) + 180;
    while (microtime(true) < $deadline) {
        $ix = iterator_to_array($coll->listSearchIndexes(['typeMap' => ['root' => 'array', 'document' => 'array']]));
        if (count($ix) === $n && !array_filter($ix, fn ($i) => !($i['queryable'] ?? false))) return $ix;
        usleep(500000);
    }
    throw new RuntimeException('search indexes not queryable after 180 s');
}

$client = new Client($uri);
$coll = $client->selectCollection('swm_search', 'movies');
$coll->drop();
$movies = [
    ['_id' => 1, 'title' => 'The Quiet Harbor', 'plot' => 'A fisherman finds a message in a bottle', 'year' => 1999, 'v' => [1.0, 0.0, 0.0]],
    ['_id' => 2, 'title' => 'Harbor Lights', 'plot' => 'Two sailors race across the ocean', 'year' => 2004, 'v' => [0.9, 0.1, 0.0]],
    ['_id' => 3, 'title' => 'Mountain Echo', 'plot' => 'A climber hears voices in the snow', 'year' => 2011, 'v' => [0.0, 1.0, 0.0]],
    ['_id' => 4, 'title' => 'Desert Song', 'plot' => 'A caravan crosses the sand at night', 'year' => 2015, 'v' => [0.0, 0.0, 1.0]],
    ['_id' => 5, 'title' => 'Ocean Deep', 'plot' => 'Divers explore a sunken ship in the ocean', 'year' => 2020, 'v' => [0.8, 0.0, 0.2]],
];
$coll->insertMany($movies);

echo "index management\n";
check('createSearchIndexes: a search index and a vectorSearch index', function () use ($coll) {
    $names = $coll->createSearchIndexes([
        ['name' => 'text', 'definition' => ['mappings' => ['dynamic' => false, 'fields' => [
            'title' => ['type' => 'string'], 'plot' => ['type' => 'string'], 'year' => ['type' => 'number']]]]],
        ['name' => 'vec', 'type' => 'vectorSearch', 'definition' => ['fields' => [
            ['type' => 'vector', 'path' => 'v', 'numDimensions' => 3, 'similarity' => 'cosine'],
            ['type' => 'filter', 'path' => 'year']]]],
    ]);
    same($names, ['text', 'vec'], 'names');
    $ix = wait_queryable($coll, 2);
    same(array_column($ix, 'type', 'name'), ['text' => 'search', 'vec' => 'vectorSearch'], 'types');
});
check('listSearchIndexes: by name, CachingIterator (count, iterate twice)', function () use ($coll) {
    $it = $coll->listSearchIndexes(['name' => 'vec']);
    if (!$it instanceof AsyncMongo\Model\CachingIterator) throw new RuntimeException('not a CachingIterator: ' . get_class($it));
    same(count($it), 1, 'count');
    same(count(iterator_to_array($it)), 1, 'second iteration');
});

function queries($coll): void
{
    check('$search text query, score ordered', function () use ($coll) {
        $r = $coll->aggregate([
            ['$search' => ['index' => 'text', 'text' => ['query' => 'ocean', 'path' => ['title', 'plot']]]],
            ['$project' => ['title' => 1, 'score' => ['$meta' => 'searchScore']]],
        ])->toArray();
        $ids = array_map(fn ($d) => $d->_id, $r);
        sort($ids);
        same($ids, [2, 5], 'matches');
        if ($r[0]->_id !== 5) throw new RuntimeException('"Ocean Deep" should score highest');
    });
    check('$search compound with a range filter', function () use ($coll) {
        $r = $coll->aggregate([
            ['$search' => ['index' => 'text', 'compound' => [
                'must' => [['text' => ['query' => 'harbor', 'path' => 'title']]],
                'filter' => [['range' => ['path' => 'year', 'gte' => 2000]]]]]],
        ])->toArray();
        same(array_map(fn ($d) => $d->_id, $r), [2], 'matches');
    });
    check('$searchMeta count', function () use ($coll) {
        $r = $coll->aggregate([['$searchMeta' => ['index' => 'text', 'range' => ['path' => 'year', 'gte' => 2000],
                                                  'count' => ['type' => 'total']]]])->toArray();
        same($r[0]->count->total, 4, 'total');
    });
    check('$vectorSearch nearest neighbours, with a filter', function () use ($coll) {
        $r = $coll->aggregate([
            ['$vectorSearch' => ['index' => 'vec', 'path' => 'v', 'queryVector' => [1.0, 0.0, 0.0], 'numCandidates' => 10, 'limit' => 3]],
            ['$project' => ['score' => ['$meta' => 'vectorSearchScore']]],
        ])->toArray();
        same(array_map(fn ($d) => $d->_id, $r), [1, 2, 5], 'nearest');
        $r = $coll->aggregate([
            ['$vectorSearch' => ['index' => 'vec', 'path' => 'v', 'queryVector' => [1.0, 0.0, 0.0], 'numCandidates' => 10, 'limit' => 2,
                                 'filter' => ['year' => ['$gte' => 2004]]]],
        ])->toArray();
        same(array_map(fn ($d) => $d->_id, $r), [2, 5], 'nearest after 2004');
    });
}

echo "queries (blocking)\n";
queries($coll);

if (extension_loaded('swoole')) {
    echo "queries (swoole, 20 coroutines at once)\n";
    Swoole\Coroutine\run(function () use ($uri) {
        $coll = (new Client($uri))->selectCollection('swm_search', 'movies');
        check('$search and $vectorSearch from 20 coroutines', function () use ($coll) {
            $wg = new Swoole\Coroutine\WaitGroup();
            $errors = [];
            for ($i = 0; $i < 20; $i++) {
                $wg->add();
                go(function () use ($coll, $i, $wg, &$errors) {
                    try {
                        $n = $i % 2
                            ? count($coll->aggregate([['$search' => ['index' => 'text', 'text' => ['query' => 'ocean', 'path' => 'plot']]]])->toArray())
                            : count($coll->aggregate([['$vectorSearch' => ['index' => 'vec', 'path' => 'v', 'queryVector' => [0.0, 1.0, 0.0],
                                                                           'numCandidates' => 10, 'limit' => 2]]])->toArray());
                        if ($n !== 2) $errors[] = "coroutine $i: $n results";
                    } catch (Throwable $e) {
                        $errors[] = "coroutine $i: " . $e->getMessage();
                    } finally {
                        $wg->done();
                    }
                });
            }
            $wg->wait();
            if ($errors) throw new RuntimeException(implode('; ', $errors));
        });
        queries($coll);
    });
}

echo "index management\n";
check('updateSearchIndex, then dropSearchIndex', function () use ($coll) {
    $coll->updateSearchIndex('text', ['mappings' => ['dynamic' => true]]);
    $deadline = microtime(true) + 180;
    do {
        $ix = iterator_to_array($coll->listSearchIndexes(['name' => 'text', 'typeMap' => ['root' => 'array', 'document' => 'array']]));
        $def = $ix[0]['latestDefinition']['mappings']['dynamic'] ?? null;
        if ($def === true && ($ix[0]['queryable'] ?? false) && ($ix[0]['status'] ?? '') === 'READY') break;
        usleep(500000);
    } while (microtime(true) < $deadline);
    same($def, true, 'updated definition');
    $coll->dropSearchIndex('text');
    $coll->dropSearchIndex('vec');
    $deadline = microtime(true) + 180;
    while (count(iterator_to_array($coll->listSearchIndexes())) > 0 && microtime(true) < $deadline) usleep(500000);
    same(count(iterator_to_array($coll->listSearchIndexes())), 0, 'indexes left');
});
check('dropSearchIndex on a missing collection is not an error (namespace not found)', function () use ($client) {
    $client->selectCollection('swm_search', 'missing_' . bin2hex(random_bytes(4)))->dropSearchIndex('nope');
});
$coll->drop();

echo "\n$passed passed, $failed failed\n";
exit($failed ? 1 : 0);
