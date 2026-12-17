--TEST--
swow_coroutine: exit() with by-reference return value must not corrupt refcount
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$s = str_repeat('R', 32);
$refFn = static function &() use (&$s): string {
    return $s;
};

Coroutine::run(static function () use ($refFn): void {
    exit($refFn());
});

Assert::same($s, str_repeat('R', 32));
echo "Done\n";
?>
--EXPECT--
RRRRRRRRRRRRRRRRRRRRRRRRRRRRRRRRDone
