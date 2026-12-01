--TEST--
swow_breakpoint: pause requests stop a coroutine when it runs again
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit;
});

$ticks = 0;
$stop = false;
$sleepLine = __LINE__ + 3;
$worker = Coroutine::run(static function () use (&$ticks, &$stop): void {
    while (!$stop) {
        usleep(1000);
        $ticks++;
    }
});
Assert::false(Breakpoints::pause(Coroutine::getCurrent()));
Assert::true(Breakpoints::pause($worker));
Assert::true(Breakpoints::isPausePending($worker));
Assert::false(Breakpoints::isPaused($worker));
usleep(20000);
Assert::true(Breakpoints::isPaused($worker));
Assert::false(Breakpoints::isPausePending($worker));
Assert::same($hits[0]['reason'], 'pause');
Assert::same($hits[0]['coroutineId'], $worker->getId());
// the request arrived while usleep() waited; wherever the pause happens,
// level 0 is the PHP frame that the hit reports
$function = $hits[0]['function'];
Assert::same($worker->getTrace()[0]['function'], $function);
Assert::same($worker->getExecutedFunctionName(), $function);
Assert::same($worker->getExecutedLineno(), $hits[0]['line']);
if (PHP_VERSION_ID >= 80400) {
    // PHP 8.4 checks interrupts right after an internal call, with its frame
    // still on the stack (php-src 6435bb5a, GH-14627): the pause is at the
    // usleep() line. Older versions stop at the next check, the loop jump.
    Assert::same($hits[0]['line'], $sleepLine);
}
// stepping from there continues in the same frame
Assert::true(Breakpoints::step($worker, 'over'));
Assert::true(Breakpoints::isPaused($worker));
Assert::same($worker->getExecutedFunctionName(), $function);
if (PHP_VERSION_ID >= 80400) {
    Assert::same($worker->getExecutedLineno(), $sleepLine + 1);
}
$frozen = $ticks;
usleep(10000);
Assert::same($ticks, $frozen);

// the debugger coroutine can be excluded from breakpoints
Breakpoints::ignore(Coroutine::getCurrent());
$bp = Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 7]);
Assert::true($bp['verified']);
Assert::same(bp_sum(3), 3);
Breakpoints::remove($bp['id']);
Breakpoints::ignore(Coroutine::getCurrent(), false);
Assert::count($hits, 2);

$stop = true;
Assert::true(Breakpoints::resume($worker));
usleep(5000);
Assert::false($worker->isAvailable());
Assert::greaterThan($ticks, $frozen);

// cancelling a pending request
$sleeper = Coroutine::run(static fn() => usleep(5000));
Breakpoints::pause($sleeper);
Assert::true(Breakpoints::resume($sleeper));
Assert::false(Breakpoints::isPausePending($sleeper));
usleep(10000);
Assert::false($sleeper->isAvailable());

echo "Done\n";
?>
--EXPECT--
Done
