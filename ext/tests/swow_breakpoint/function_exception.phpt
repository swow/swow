--TEST--
swow_breakpoint: function entry/exit and exception breakpoints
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

// function entry stops before the first statement, after the arguments
$entry = Breakpoints::add(['kind' => 'function', 'function' => '\\bp_sum']);
Assert::true($entry['verified']);
$exit = Breakpoints::add(['kind' => 'functionExit', 'function' => 'BP_SUM']);
Assert::true($exit['verified']);
$co = Coroutine::run(static fn () => bp_sum(3));
Assert::same($hits[0]['line'], 5);
Assert::same($co->getDefinedVars(), ['n' => 3]);
Breakpoints::resume($co);
Assert::same($hits[1]['line'], 9);
Assert::same($hits[1]['id'], $exit['id']);
Assert::same($co->getDefinedVars()['sum'], 3);
Breakpoints::resume($co);
Assert::false($co->isAvailable());
Breakpoints::clear();

// methods, including a class loaded after the breakpoint was set
$hits = [];
$method = Breakpoints::add(['kind' => 'function', 'function' => 'BpService::handle', 'action' => 'log', 'logMessage' => 'x={$x}']);
Assert::true($method['verified']);
Assert::same((new BpService())->handle(1), 2);
Assert::same($hits[0]['logMessage'], 'x=1');
Assert::same($hits[0]['function'], 'BpService->handle');
$late = Breakpoints::add(['kind' => 'function', 'function' => 'BpLate::run', 'action' => 'log', 'logMessage' => 'late']);
Assert::false($late['verified']);
eval('class BpLate { public static function run() { return 1; } }');
// eval()'d code is not resolved (no file), the breakpoint stays pending
Assert::false(Breakpoints::list()[1]['verified']);
Breakpoints::clear();

// exception breakpoints match subclasses and stop at the throw site
$hits = [];
Breakpoints::add(['exception' => 'RuntimeException']);
$caught = null;
$co = Coroutine::run(static function () use (&$caught): void {
    try {
        bp_throw('boom');
    } catch (RuntimeException $exception) {
        $caught = $exception->getMessage();
    }
});
Assert::true(Breakpoints::isPaused($co));
Assert::same($hits[0]['reason'], 'exception');
Assert::same($hits[0]['line'], 28);
Assert::same($hits[0]['exception'], ['class' => 'UnexpectedValueException', 'message' => 'boom']);
Assert::same($co->getExecutedFunctionName(), 'bp_throw');
Breakpoints::resume($co);
Assert::same($caught, 'boom');

// an exception that does not match does not stop
$hits = [];
try {
    throw new LogicException('no');
} catch (LogicException) {
}
Assert::count($hits, 0);

// killing a coroutine paused at an exception or a line breakpoint
$co = Coroutine::run(static fn () => bp_throw('kill me'));
Assert::true(Breakpoints::isPaused($co));
$co->kill();
Assert::false($co->isAvailable());
Breakpoints::clear();
Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 7]);
$co = Coroutine::run(static fn () => bp_sum(3));
Assert::true(Breakpoints::isPaused($co));
$co->kill();
Assert::false($co->isAvailable());
Assert::false(Breakpoints::isPaused($co));
Breakpoints::clear();
Assert::same(bp_sum(3), 3);

echo "Done\n";
?>
--EXPECT--
Done
