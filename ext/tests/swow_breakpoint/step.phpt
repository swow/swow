--TEST--
swow_breakpoint: step into, over and out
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
    $hits[] = $hit['reason'] . ':' . $hit['function'] . ':' . $hit['line'];
});
$where = static fn (Coroutine $co): string => $co->getExecutedFunctionName() . ':' . $co->getExecutedLineno();

$bp = Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 14]);
$co = Coroutine::run(static fn () => bp_outer(2));
Assert::same($where($co), 'bp_outer:14');
Breakpoints::remove($bp['id']);

Assert::true(Breakpoints::step($co, 'into'));
Assert::same($where($co), 'bp_sum:5');
Breakpoints::step($co, 'over');
Assert::same($where($co), 'bp_sum:6');
Breakpoints::step($co, 'over');
Assert::same($where($co), 'bp_sum:7');
Breakpoints::step($co, 'over');
Assert::same($where($co), 'bp_sum:6'); // loop header again
Breakpoints::step($co, 'out');
Assert::same($where($co), 'bp_outer:14');
Breakpoints::step($co, 'over');
Assert::same($where($co), 'bp_outer:15');
// step over a call does not stop inside it
Breakpoints::step($co, 'over');
Assert::same($where($co), 'bp_outer:16');
// out of bp_outer stops in its caller, the arrow function
Breakpoints::step($co, 'out');
Assert::true(Breakpoints::isPaused($co));
Assert::startsWith($co->getExecutedFunctionName(), '{closure');
Breakpoints::step($co, 'out'); // no PHP caller left: runs to the end
Assert::false(Breakpoints::isPaused($co));
Assert::false($co->isAvailable());
Assert::same(array_slice($hits, 0, 8), ['breakpoint:bp_outer:14', 'step:bp_sum:5', 'step:bp_sum:6', 'step:bp_sum:7', 'step:bp_sum:6', 'step:bp_outer:14', 'step:bp_outer:15', 'step:bp_outer:16']);
Assert::false(Breakpoints::step($co, 'over'));
Assert::throws(static fn () => Breakpoints::step(Coroutine::getCurrent(), 'sideways'), ValueError::class);

// stepping a coroutine across a coroutine switch: others pass the temporary traps
$log = [];
$co1 = Coroutine::run(static function () use (&$log): void {
    Coroutine::yield();
    bp_sleepy(1, $log);
});
$bp = Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 34, 'coroutineIds' => [$co1->getId()]]);
$co1->resume();
Assert::same($where($co1), 'bp_sleepy:34');
Breakpoints::remove($bp['id']);
$co2 = Coroutine::run(static function () use (&$log): void {
    bp_sleepy(2, $log);
});
Breakpoints::step($co1, 'over'); // co1 sleeps, co2 runs through line 35
usleep(20000);
Assert::same($where($co1), 'bp_sleepy:35');
Assert::false(Breakpoints::isPaused($co2));
Assert::false($co2->isAvailable());
Breakpoints::resume($co1);
Assert::same($log, ['start 1', 'start 2', 'end 2', 'end 1']);

// stepping over a yield continues in the consumer
$bp = Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 21]);
$consumerLine = __LINE__ + 3;
$co = Coroutine::run(static function (): void {
    $generator = bp_gen();
    $first = $generator->current();
    $generator->send($first);
});
Assert::same($where($co), 'bp_gen:21');
Breakpoints::remove($bp['id']);
Breakpoints::step($co, 'over');
Assert::same($co->getExecutedLineno(), $consumerLine);
Breakpoints::resume($co);
Assert::false($co->isAvailable());

echo "Done\n";
?>
--EXPECT--
Done
