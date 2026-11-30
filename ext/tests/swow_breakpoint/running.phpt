--TEST--
swow_breakpoint: closures declared in running top-level code
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit['line'];
});

// the closure below is in no function table: it is found through the stack
// of the main coroutine, which is not the coroutine adding the breakpoint
$line = __LINE__ + 7;
Coroutine::run(static function () use ($line, &$bp): void {
    $bp = Breakpoints::add(['file' => __FILE__, 'line' => $line]);
});
Assert::true($bp['verified']);
$worker = Coroutine::run(static function (): void {
    $entry = 'entry';
    $next = 'next';
});
Assert::true(Breakpoints::isPaused($worker));
Assert::same($hits, [$line]);
Assert::same($worker->getExecutedLineno(), $line);
// the entry frame of the coroutine has its variables, although it was called dynamically
Assert::same($worker->getDefinedVars(), ['entry' => 'entry']);
Breakpoints::clear();
Breakpoints::resume($worker);
Assert::false($worker->isAvailable());

echo "Done\n";
?>
--EXPECT--
Done
