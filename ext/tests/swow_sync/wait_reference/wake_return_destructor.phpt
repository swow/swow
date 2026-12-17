--TEST--
swow_sync/wait_reference: deferred wakeup does not run waiter return-value destructor on scheduler
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Sync\WaitReference;

$dtorRan = false;
$dtorInWaiter = false;

$wr = new WaitReference();
$keep = $wr;
$waiter = Coroutine::run(static function () use (&$wr, &$dtorRan, &$dtorInWaiter) {
    $self = Coroutine::getCurrent();
    WaitReference::wait($wr, 2000);
    return new class($self, $dtorRan, $dtorInWaiter) {
        public function __construct(
            private Coroutine $expected,
            private bool &$ran,
            private bool &$inWaiter,
        ) {
        }

        public function __destruct()
        {
            $this->ran = true;
            $this->inWaiter = (Coroutine::getCurrent() === $this->expected);
            msleep(1);
        }
    };
});
unset($wr);

// Trigger deferred wakeup while coroutine switching is denied via Coroutine::call
$holder = Coroutine::run(static function (): void {
    msleep(50);
});
$holder->call(static function () use (&$keep): void {
    $keep = null;
});

while ($waiter->isAlive()) {
    msleep(1);
}
if ($holder->isAlive()) {
    $holder->kill();
}

Assert::true($dtorRan);
Assert::true($dtorInWaiter);

// Also verify synchronous wakeup does not shift return-value destructor to caller
$syncRan = false;
$syncInWaiter = false;
$wr2 = new WaitReference();
$keep2 = $wr2;
$waiter2 = Coroutine::run(static function () use (&$wr2, &$syncRan, &$syncInWaiter) {
    $self = Coroutine::getCurrent();
    WaitReference::wait($wr2, 2000);
    return new class($self, $syncRan, $syncInWaiter) {
        public function __construct(
            private Coroutine $expected,
            private bool &$ran,
            private bool &$inWaiter,
        ) {
        }

        public function __destruct()
        {
            $this->ran = true;
            $this->inWaiter = (Coroutine::getCurrent() === $this->expected);
        }
    };
});
unset($wr2, $keep2);

while ($waiter2->isAlive()) {
    msleep(1);
}
Assert::true($syncRan);
Assert::true($syncInWaiter);

echo "Done\n";
?>
--EXPECT--
Done
