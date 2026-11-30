--TEST--
swow_coroutine: getDefinedVars and setLocalVar on frames entered by a dynamic call
--SKIPIF--
<?php require __DIR__ . '/../include/skipif.php'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$stop = false;
$result = null;
// the entry closure of a coroutine is called through zend_call_function()
$coroutine = Coroutine::run(static function () use (&$stop, &$result): void {
    $entry = 'entry';
    while (!$stop) {
        usleep(1000);
    }
    $result = $entry;
});
usleep(3000);
// level 0 is the usleep() call, level 1 the entry closure itself
Assert::same($coroutine->getExecutedFunctionName(0), 'usleep');
Assert::same($coroutine->getDefinedVars(0)['entry'], 'entry');
Assert::same($coroutine->getDefinedVars(1)['entry'], 'entry');
$coroutine->setLocalVar('entry', 'changed', 1);
Assert::same($coroutine->getDefinedVars(1)['entry'], 'changed');
$stop = true;
usleep(3000);
Assert::same($result, 'changed');

// a callback that an internal function calls back into
$coroutine = Coroutine::run(static function (): void {
    array_map(static function (int $item): void {
        $callback = $item;
        Coroutine::yield();
    }, [42]);
});
Assert::startsWith($coroutine->getExecutedFunctionName(1), '{closure');
Assert::same($coroutine->getDefinedVars(1), ['item' => 42, 'callback' => 42]);
$coroutine->resume();

// the methods themselves still refuse dynamic calls on the running coroutine
(static function (): void {
    $local = 1;
    Assert::same(Coroutine::getCurrent()->getDefinedVars(), ['local' => 1]);
    Assert::same(call_user_func([Coroutine::getCurrent(), 'getDefinedVars']), []);
})();

echo "Done\n";
?>
--EXPECT--
Done
