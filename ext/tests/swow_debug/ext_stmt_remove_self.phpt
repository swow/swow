--TEST--
swow_debug: removing extended statement handler inside itself must not UAF or loop forever
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$hits = 0;
$h = null;
$h = Swow\Debug\registerExtendedStatementHandler(static function () use (&$h, &$hits): void {
    $hits++;
    $tmp = $h;
    $h = null;
    $tmp->remove();
}, force: true);

$x = 0;
$deadline = microtime(true) + 2.0;
while ($hits === 0 && microtime(true) < $deadline) {
    for ($i = 0; $i < 10000; $i++) {
        $x += $i;
    }
}
for ($i = 0; $i < 10000; $i++) {
    $x += $i;
}

Assert::same($hits, 1);
echo "Done\n";
?>
--EXPECT--
Done
