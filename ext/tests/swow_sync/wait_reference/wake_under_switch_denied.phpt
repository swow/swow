--TEST--
swow_sync/wait_reference: releasing WaitReference while coroutine switching is denied must not abort process
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Sync\WaitReference;

$wr = new WaitReference();
$holder = $wr;
$completed = false;

$waiter = Coroutine::run(static function () use (&$wr, &$completed): void {
    WaitReference::wait($wr, 1000);
    $completed = true;
});

$target = Coroutine::run(static function (): void {
    Coroutine::yield();
});

// Cross-coroutine call sets cat_coroutine_switch_denied(); dropping the last WaitReference inside it must defer wakeup safely
$target->call(static function () use (&$holder): void {
    $holder = null;
});

$target->resume();
msleep(10);
Assert::true($completed);
Assert::false($waiter->isAlive());

echo "Done\n";
?>
--EXPECT--
Done
