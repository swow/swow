--TEST--
swow_thread: Semaphore::release waking a same-thread waiter that calls __unserialize must reject re-entrant unserialize
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!PHP_ZTS, 'ZTS only');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Semaphore;
use Swow\SyncException;
use Swow\Thannel;

$sem = new Semaphore(0);
$donor = new Semaphore(3);
$replacement = $donor->__serialize();
$caught = false;

$w1 = Coroutine::run(static function () use ($sem, $replacement, &$caught): void {
    $sem->acquire();
    try {
        $sem->__unserialize($replacement);
    } catch (SyncException|Error $e) {
        $caught = str_contains($e->getMessage(), 'Cannot unserialize');
    }
});

// Waking $w1 synchronously on iteration 0 of release(2) must keep $sem marked pending across iteration 1 of cat_sem_release
$sem->release(2);
Assert::true($caught);
Assert::false($w1->isAlive());

$thannel = new Thannel(1);
Assert::same($thannel->getWakeCount(), 0);
Assert::same($thannel->getParkCount(), 0);

echo "Done\n";
?>
--EXPECT--
Done
