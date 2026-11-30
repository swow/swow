--TEST--
swow_breakpoint: KIND_*, ACTION_* and STEP_* constants are accepted like their names
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

Assert::same([Breakpoints::KIND_LINE, Breakpoints::KIND_FUNCTION_ENTRY, Breakpoints::KIND_FUNCTION_EXIT, Breakpoints::KIND_EXCEPTION], [1, 2, 3, 4]);
Assert::same([Breakpoints::ACTION_PAUSE, Breakpoints::ACTION_LOG], [1, 2]);
Assert::same([Breakpoints::STEP_INTO, Breakpoints::STEP_OVER, Breakpoints::STEP_OUT], [1, 2, 3]);

$file = __DIR__ . '/target.inc';
$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = ($hit['kind'] ?? '-') . ':' . $hit['reason'] . ':' . $hit['line'];
});

$line = Breakpoints::add(['kind' => Breakpoints::KIND_LINE, 'file' => $file, 'line' => 9, 'action' => Breakpoints::ACTION_LOG, 'logMessage' => 'x']);
$entry = Breakpoints::add(['kind' => Breakpoints::KIND_FUNCTION_ENTRY, 'function' => 'bp_sum', 'action' => Breakpoints::ACTION_LOG, 'logMessage' => 'x']);
$exit = Breakpoints::add(['kind' => Breakpoints::KIND_FUNCTION_EXIT, 'function' => 'bp_sum', 'action' => Breakpoints::ACTION_LOG, 'logMessage' => 'x']);
Assert::true($line['verified'] && $entry['verified'] && $exit['verified']);
Assert::same(bp_sum(1), 0);
Assert::same($hits, ['function:log:5', 'line:log:9', 'functionExit:log:9']);
Assert::same(array_column(Breakpoints::list(), 'kind'), ['line', 'function', 'functionExit']);
Breakpoints::clear();

// a pause breakpoint given as constants, then stepping with STEP_* constants
$hits = [];
Breakpoints::add(['kind' => Breakpoints::KIND_EXCEPTION, 'exception' => UnexpectedValueException::class, 'action' => Breakpoints::ACTION_PAUSE]);
$bp = Breakpoints::add(['file' => $file, 'line' => 14, 'action' => Breakpoints::ACTION_PAUSE]);
$co = Coroutine::run(static fn() => bp_outer(1));
Assert::same($co->getExecutedFunctionName() . ':' . $co->getExecutedLineno(), 'bp_outer:14');
Breakpoints::remove($bp['id']);
Assert::true(Breakpoints::step($co, Breakpoints::STEP_INTO));
Assert::same($co->getExecutedFunctionName() . ':' . $co->getExecutedLineno(), 'bp_sum:5');
Assert::true(Breakpoints::step($co, Breakpoints::STEP_OUT));
Assert::same($co->getExecutedFunctionName() . ':' . $co->getExecutedLineno(), 'bp_outer:14');
Assert::true(Breakpoints::step($co, Breakpoints::STEP_OVER));
Assert::same($co->getExecutedLineno(), 15);
Breakpoints::resume($co);
Assert::same($hits, ['line:breakpoint:14', '-:step:5', '-:step:14', '-:step:15']);
$co = Coroutine::run(static fn() => bp_throw('boom'));
Assert::same(end($hits), 'exception:exception:28');
$co->kill();
Breakpoints::clear();

// invalid values
foreach ([['kind' => 0], ['kind' => 5], ['kind' => 'entry'], ['action' => 3], ['action' => 'stop'], ['kind' => 1.0]] as $spec) {
    Assert::throws(static fn() => Breakpoints::add($spec + ['file' => $file, 'line' => 5]), ValueError::class);
}
foreach ([0, 4, 'in'] as $mode) {
    Assert::throws(static fn() => Breakpoints::step(Coroutine::getCurrent(), $mode), ValueError::class);
}

echo "Done\n";
?>
--EXPECT--
Done
