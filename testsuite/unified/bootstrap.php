<?php
/* Runs the official mongodb/mongodb test suite against async-mongo: every MongoDB\X resolves to AsyncMongo\X,
 * and the library's own src/ is never loaded (a missing class is a gap in async-mongo, not silently filled). */
if (!extension_loaded('async_mongo')) { fwrite(STDERR, "load async_mongo\n"); exit(1); }
spl_autoload_register(function (string $class): void {
    if (!str_starts_with($class, 'MongoDB\\') || str_starts_with($class, 'MongoDB\\Tests\\')) return;
    $swm = 'AsyncMongo\\' . substr($class, 8);
    if (class_exists($swm) || interface_exists($swm) || enum_exists($swm)) class_alias($swm, $class);
}, true, true);
/* instanceof does not autoload: alias every class up front */
foreach (array_merge(get_declared_classes(), get_declared_interfaces()) as $c) {
    if (str_starts_with($c, 'AsyncMongo\\') && !class_exists('MongoDB\\' . substr($c, 11), false) && !interface_exists('MongoDB\\' . substr($c, 11), false)) {
        class_alias($c, 'MongoDB\\' . substr($c, 11));
    }
}
/* the harness compares class name strings ($object::class) */
function swm_class(object $o): string
{
    $c = $o::class;
    return str_starts_with($c, 'AsyncMongo\\') ? 'MongoDB\\' . substr($c, 11) : $c;
}
/* namespaced functions (MongoDB\Driver\Monitoring\addSubscriber, MongoDB\BSON\fromJSON, ...) */
$fns = get_defined_functions();
foreach (array_merge($fns['internal'], $fns['user']) as $f) {
    if (!str_starts_with($f, 'asyncmongo\\')) continue;
    $rf = new ReflectionFunction($f);
    $name = $rf->getName();
    $target = 'MongoDB\\' . substr($name, 11);
    if (function_exists($target)) continue;
    $ns = substr($target, 0, strrpos($target, '\\'));
    $short = substr($target, strrpos($target, '\\') + 1);
    eval("namespace $ns; function $short(...\$a) { return \\$name(...\$a); }");
}
/* amp / react runtimes (SWM_UNIFIED_RUNTIME): their composer autoloader */
if (getenv('SWM_VENDOR')) require getenv('SWM_VENDOR');
$loader = require __DIR__ . '/vendor/autoload.php';
$loader->setPsr4('MongoDB\\', []);
$loader->setPsr4('MongoDB\\Tests\\', [__DIR__ . '/tests/']);
require __DIR__ . '/tests/bootstrap.php';
