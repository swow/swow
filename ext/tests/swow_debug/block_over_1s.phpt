--TEST--
swow_debug: block(1050) must block for at least ~1s without usleep EINVAL
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_function_not_exist('Swow\Debug\block');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$start = hrtime(true);
Swow\Debug\block(1050);
$elapsedMs = (hrtime(true) - $start) / 1e6;
Assert::greaterThanEq($elapsedMs, 950.0);

echo "Done\n";
?>
--EXPECT--
Done
