--TEST--
swow_sync/wait_reference: subclassing WaitReference and overriding __destruct must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Sync\WaitReference;

class CustomWR extends WaitReference
{
    public function __destruct()
    {
        // Intentionally omit parent::__destruct()
    }
}

$wr = new CustomWR();
Coroutine::run(static function () use ($wr): void {
    msleep(5);
    unset($wr);
});

WaitReference::wait($wr, 1000);

echo "Done\n";
?>
--EXPECT--
Done
