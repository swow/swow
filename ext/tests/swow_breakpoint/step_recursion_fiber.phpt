--TEST--
swow_breakpoint: stepping in recursion and inside a Fiber; the paused frame is level 0
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/resolve.inc';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

$file = __DIR__ . '/resolve.inc';
$where = static fn(Coroutine $co): string => $co->getExecutedFunctionName() . ':' . $co->getExecutedLineno();
Breakpoints::setHitHandler(static function (array $hit): void { });

// stop in the outermost call only, then step over the recursive call
$bp = Breakpoints::add(['file' => $file, 'line' => 48, 'condition' => '$n === 3']);
$co = Coroutine::run(static fn() => bp_fact(3));
Assert::same($where($co), 'bp_fact:48');
// neither the hit handler nor the engine shows up in the trace of the paused coroutine
$trace = $co->getTrace();
Assert::same($trace[0]['function'], 'bp_fact');
Assert::same($trace[0]['args'] ?? [3], [3]);
Assert::count($trace, 2);
Breakpoints::remove($bp['id']);
Breakpoints::step($co, 'over');
// still the outermost frame: the recursion ran without stopping
Assert::same($where($co), 'bp_fact:49');
Assert::count($co->getTrace(), 2);
// step into the recursion from the start of the outermost call
Breakpoints::resume($co);
Assert::false($co->isAvailable());

$bp = Breakpoints::add(['file' => $file, 'line' => 48, 'condition' => '$n === 3']);
$co = Coroutine::run(static fn() => bp_fact(3));
Breakpoints::remove($bp['id']);
Breakpoints::step($co, 'into');
Assert::same($where($co), 'bp_fact:45');
Assert::count($co->getTrace(), 3);
Breakpoints::step($co, 'out');
Assert::same($where($co), 'bp_fact:48');
Assert::count($co->getTrace(), 2);
Breakpoints::resume($co);
Assert::false($co->isAvailable());

// a Fiber running inside a coroutine
$bp = Breakpoints::add(['file' => $file, 'line' => 7]);
$fiberLine = __LINE__ + 2;
$co = Coroutine::run(static function (): int {
    $fiber = new Fiber(static fn(): int => (new BpChild())->traitMethod(3));
    $fiber->start();
    return $fiber->getReturn();
});
Assert::same($where($co), 'BpChild::traitMethod:7');
Breakpoints::remove($bp['id']);
Breakpoints::step($co, 'over');
Assert::same($where($co), 'BpChild::traitMethod:8');
Breakpoints::step($co, 'out');
Assert::true(Breakpoints::isPaused($co));
Assert::same($co->getExecutedLineno(), $fiberLine);
Breakpoints::resume($co);
Assert::false($co->isAvailable());

echo "Done\n";
?>
--EXPECT--
Done
