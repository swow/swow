--TEST--
swow_sync/wait_group: WaitGroup::add must reject signed integer overflow without UB
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Sync\WaitGroup;

$wg = new WaitGroup();
$wg->add(PHP_INT_MAX);
// a misuse error is reported as Error, which is how swow maps CAT_EMISUSE
Assert::throws(static function () use ($wg): void {
    $wg->add(1);
}, Error::class);

echo "Done\n";
?>
--EXPECT--
Done
