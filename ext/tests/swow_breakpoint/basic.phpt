--TEST--
swow_breakpoint: line breakpoint pauses only the hitting coroutine
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

$file = __DIR__ . '/target.inc';
$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit;
});

$bp = Breakpoints::add(['file' => $file, 'line' => 7]);
Assert::same($bp['verified'], true);
Assert::same($bp['line'], 7);

// the opening brace resolves to the first executable line after it
$brace = Breakpoints::add(['file' => $file, 'line' => 4]);
Assert::same($brace['line'], 5);
Assert::true(Breakpoints::remove($brace['id']));

// a line outside of any loaded function stays pending
$outside = Breakpoints::add(['file' => $file, 'line' => 2]);
Assert::same($outside['verified'], false);
Assert::notNull($outside['message']);
Assert::true(Breakpoints::remove($outside['id']));

$result = null;
$co = Coroutine::run(static function () use (&$result): void {
    $result = bp_sum(4);
});
Assert::true(Breakpoints::isPaused($co));
Assert::count($hits, 1);
Assert::same($hits[0]['reason'], 'breakpoint');
Assert::same($hits[0]['id'], $bp['id']);
Assert::same($hits[0]['coroutineId'], $co->getId());
Assert::same($hits[0]['file'], $file);
Assert::same($hits[0]['line'], 7);
Assert::same($hits[0]['function'], 'bp_sum');

// level 0 is the business frame, not an engine frame
Assert::same($co->getExecutedLineno(), 7);
Assert::same($co->getExecutedFunctionName(), 'bp_sum');
$vars = $co->getDefinedVars();
Assert::same($vars['i'], 0);
Assert::same($vars['sum'], 0);

// other coroutines keep running while it is paused
$ticks = 0;
Coroutine::run(static function () use (&$ticks): void {
    for ($k = 0; $k < 3; $k++) {
        usleep(1000);
        $ticks++;
    }
});
usleep(20000);
Assert::same($ticks, 3);
Assert::true(Breakpoints::isPaused($co));

Assert::true(Breakpoints::resume($co));
Assert::true(Breakpoints::isPaused($co));
Assert::count($hits, 2);
Assert::same($co->getDefinedVars()['i'], 1);

Assert::true(Breakpoints::remove($bp['id']));
Assert::false(Breakpoints::remove($bp['id']));
Assert::true(Breakpoints::resume($co));
Assert::false(Breakpoints::isPaused($co));
Assert::same($result, 6);
Assert::count($hits, 2);
Assert::same(Breakpoints::list(), []);
Assert::false(Breakpoints::resume($co));

// the code runs normally after the trap was removed
Assert::same(bp_sum(4), 6);

echo "Done\n";
?>
--EXPECT--
Done
