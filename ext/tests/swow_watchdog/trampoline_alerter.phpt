--TEST--
swow_watchdog: trampoline (__call) alerter must survive intervening __call and fire repeatedly
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_in_valgrind();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Watchdog;

$beforeCount = 0;
$alertsAfterIntervening = 0;
$interveningDone = false;
$magic = new class($beforeCount, $alertsAfterIntervening, $interveningDone) {
    public function __construct(
        private int &$beforeCount,
        private int &$alertsAfterIntervening,
        private bool &$interveningDone,
    ) {
    }

    public function __call(string $name, array $args): void
    {
        if ($name === 'beforeAlert') {
            $this->beforeCount++;
            return;
        }
        if ($name === 'onAlert' && $this->interveningDone) {
            $this->alertsAfterIntervening++;
            if ($this->alertsAfterIntervening >= 2) {
                Watchdog::stop();
            }
        }
    }
};

// Starting and stopping an unconsumed trampoline alerter must not leak
Watchdog::run(5_000_000, -1, [$magic, 'unusedAlert']);
Watchdog::stop();

$bg = Coroutine::run(static function (): void {
    Coroutine::yield();
});

Watchdog::run(5_000_000, -1, [$magic, 'onAlert']);

// Intervening magic calls and is_callable checks overwrite EG(trampoline)
Assert::true(is_callable([$magic, 'probe']));
$magic->beforeAlert();
$interveningDone = true;

$deadline = microtime(true) + 2.0;
while (Watchdog::isRunning() && microtime(true) < $deadline) {
    // Busy loop to trigger at least two watchdog alerts after EG(trampoline) was overwritten
}
if (Watchdog::isRunning()) {
    Watchdog::stop();
}
if ($bg->isAlive()) {
    $bg->kill();
}

Assert::same($beforeCount, 1);
Assert::greaterThanEq($alertsAfterIntervening, 2);
echo "Done\n";
?>
--EXPECT--
Done
