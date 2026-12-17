--TEST--
swow_watchdog: calling Watchdog::stop() inside alerter must not UAF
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

$bg = Coroutine::run(static function (): void {
    Coroutine::yield();
});

$called = false;
Watchdog::run(5_000_000, -1, static function () use (&$called): void {
    $called = true;
    Watchdog::stop();
});

$deadline = microtime(true) + 2.0;
while (Watchdog::isRunning() && microtime(true) < $deadline) {
    // Busy loop to trigger watchdog quantum
}
if (Watchdog::isRunning()) {
    Watchdog::stop();
}
if ($bg->isAlive()) {
    $bg->kill();
}

Assert::true($called);
echo "Done\n";
?>
--EXPECT--
Done
