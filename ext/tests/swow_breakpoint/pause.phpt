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
// the request arrived while usleep() waited: the pause happens right after the
// internal call returns, and level 0 is still the PHP frame that the hit reports
Assert::same($hits[0]['line'], $sleepLine);
Assert::same($worker->getTrace()[0]['function'], $hits[0]['function']);
Assert::same($worker->getExecutedFunctionName(), $hits[0]['function']);
Assert::same($worker->getExecutedLineno(), $sleepLine);
// stepping from there continues in the same frame
Assert::true(Breakpoints::step($worker, 'over'));
Assert::same($worker->getExecutedLineno(), $sleepLine + 1);
Assert::true(Breakpoints::isPaused($worker));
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
