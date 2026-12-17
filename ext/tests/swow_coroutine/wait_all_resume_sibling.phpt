--TEST--
swow_coroutine: resuming another waitAll() waiter from a woken waiter must not segfault
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\SyncException;

use function Swow\Sync\waitAll;

$cancelled = false;
$w2 = null;
Coroutine::run(static function () use (&$w2): void {
    waitAll();
    if ($w2 !== null && $w2->isAvailable()) {
        $w2->resume();
    }
});
$w2 = Coroutine::run(static function () use (&$cancelled): void {
    /* a manual resume is not the scheduler finishing the wait, so waitAll
     * reports the wait as cancelled instead of reporting completion */
    try {
        waitAll();
    } catch (SyncException) {
        $cancelled = true;
    }
});
Coroutine::run(static function (): void {
    msleep(5);
});

waitAll();
Assert::true($cancelled);
echo "Done\n";
?>
--EXPECT--
Done
