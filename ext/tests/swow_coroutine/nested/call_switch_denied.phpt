--TEST--
swow_coroutine/nested: nested Coroutine::call must preserve switch_denied
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;

$other = Coroutine::run(static function (): void {
    Coroutine::yield();
});

$other->call(static function () use ($other): void {
    Coroutine::getCurrent()->call(static function (): void {});
    // a misuse error is reported as Error, which is how swow maps CAT_EMISUSE
    Assert::throws(static function () use ($other): void {
        $other->kill();
    }, Error::class);
    $bt = debug_backtrace(DEBUG_BACKTRACE_IGNORE_ARGS);
    Assert::greaterThan(count($bt), 0);
});

$other->kill();
echo "Done\n";
?>
--EXPECT--
Done
