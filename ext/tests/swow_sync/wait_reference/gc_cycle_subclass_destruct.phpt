--TEST--
swow_sync/wait_reference: cyclic WaitReference subclass collected by GC must not resume coroutine inside free_obj
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Sync\WaitReference;

class CyclicWaitReference extends WaitReference
{
    public mixed $self = null;

    public function __destruct()
    {
        // Intentionally omit parent::__destruct() so the C handler releases the waiter
    }
}

$wr = new CyclicWaitReference();
$wr->self = $wr;
$holder = $wr;

$gcFinished = false;
Coroutine::run(static function () use (&$holder, &$gcFinished): void {
    msleep(5);
    $holder = null;
    gc_collect_cycles();
    $gcFinished = true;
});

WaitReference::wait($wr, 1000);

// Re-entering GC immediately on wakeup fails if the waiter was resumed mid-GC inside free_obj
Assert::true($gcFinished);
if (PHP_VERSION_ID >= 80300) {
    Assert::false(gc_status()['running']);
}
$cycle = new stdClass();
$cycle->self = $cycle;
unset($cycle);
Assert::same(gc_collect_cycles(), 1);

echo "Done\n";
?>
--EXPECT--
Done
