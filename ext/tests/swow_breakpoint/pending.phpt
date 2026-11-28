--TEST--
swow_breakpoint: breakpoints on code that is loaded later
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Debug\Breakpoints;

$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit['logMessage'] ?? $hit['reason'];
});

$line = Breakpoints::add(['file' => __DIR__ . '/pending.inc', 'line' => 5, 'action' => 'log', 'logMessage' => 'x={$x}']);
Assert::false($line['verified']);
$function = Breakpoints::add(['kind' => 'functionExit', 'function' => 'bp_pending', 'action' => 'log', 'logMessage' => 'y={$y}']);
Assert::false($function['verified']);

require __DIR__ . '/pending.inc';
$list = Breakpoints::list();
Assert::true($list[0]['verified']);
Assert::same($list[0]['line'], 5);
Assert::true($list[1]['verified']);

Assert::same(bp_pending(2), 6);
Assert::same($hits, ['x=2', 'y=6']);

Breakpoints::clear();
Assert::same(bp_pending(2), 6);
Assert::count($hits, 2);

echo "Done\n";
?>
--EXPECT--
Done
