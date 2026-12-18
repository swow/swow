--TEST--
swow_process: ChildProcess::fork isolates child signal interrupt pair from parent
--SKIPIF--
<?php
if (getenv('SWOW_TSAN') !== false) {
    exit('skip TSan cannot handle non-exec fork after fiber creation');
}
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_extension_not_exist('pcntl');
skip_if_extension_not_exist('posix');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Process\ChildProcess;

pcntl_async_signals(true);

$parentHandled = 0;
pcntl_signal(SIGUSR1, static function () use (&$parentHandled): void {
    $parentHandled++;
});

$child = ChildProcess::fork(static function (): int {
    $childHandled = 0;
    pcntl_signal(SIGUSR1, static function () use (&$childHandled): void {
        $childHandled++;
    });

    Coroutine::run(static function (): void {
        usleep(50_000);
        posix_kill(posix_getpid(), SIGUSR1);
    });

    $remaining = msleep(500);
    if ($remaining <= 0 || $childHandled !== 1) {
        return 1;
    }

    return 0;
});

$started = microtime(true);
$parentRemaining = msleep(250);
$elapsed = microtime(true) - $started;

Assert::same($parentRemaining, 0);
Assert::greaterThan($elapsed, 0.18);
Assert::same($parentHandled, 0);
Assert::same($child->wait(2000)->getExitCode(), 0);

echo "Done\n";
?>
--EXPECT--
Done
