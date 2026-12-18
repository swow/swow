--TEST--
swow_stream: stream_select_unlimited with >16 streams and concurrent array mutation must not UAF/crash
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_function_not_exist('stream_select_unlimited');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

use function Swow\Sync\waitAll;

// 1. >16 distinct streams triggers both stack->heap and erealloc transitions
$pairs = [];
$read = [];
$write = [];
for ($i = 0; $i < 24; $i++) {
    $p = createSocketPair();
    $pairs[] = $p;
    $read[] = $p[0];
    $write[] = $p[0]; // also hits existing-bucket branch on indices 8..15
}
fwrite($pairs[0][1], 'a');
fwrite($pairs[10][1], 'b');

$r = $read;
$w = $write;
$e = null;
$n = stream_select_unlimited($r, $w, $e, 1);
Assert::greaterThan($n, 0);
Assert::true(in_array($pairs[0][0], $r, true));
Assert::true(in_array($pairs[10][0], $r, true));

// 2. Concurrent append to &$r2 while suspended in cat_poll
$pA = createSocketPair();
$pB = createSocketPair();
$r2 = [$pA[0]];
Coroutine::run(static function () use (&$r2): void {
    $w2 = $e2 = null;
    stream_select_unlimited($r2, $w2, $e2, 1);
});
$r2[] = $pB[0];
fwrite($pA[1], 'x');
waitAll();

foreach ($pairs as $p) {
    fclose($p[0]);
    fclose($p[1]);
}
fclose($pA[0]);
fclose($pA[1]);
fclose($pB[0]);
fclose($pB[1]);

echo "Done\n";
?>
--EXPECT--
Done
