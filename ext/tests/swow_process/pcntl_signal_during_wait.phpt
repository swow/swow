--TEST--
swow_process: pcntl_signal(SIGCHLD) of another coroutine keeps a wait for a child working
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

/* While a coroutine waits for a child on the event loop, libuv holds SIGCHLD to wake that
 * wait. Another coroutine may change the disposition at that time:
 *
 * | pcntl_signal(SIGCHLD, ...) during the wait | the wait             | the handler        |
 * | a handler                                  | returns the child    | runs for the child |
 * | SIG_DFL                                    | returns the child    | none               |
 * | a handler, then SIG_DFL                    | returns the child    | does not run       |
 *
 * and a handler installed during a wait is still installed after the wait has ended. */

pcntl_async_signals(true);

$handled = 0;
$handler = static function () use (&$handled): void {
    $handled++;
};

/** A handled signal ends usleep() early, so wait for the clock instead */
function pause(int $milliseconds): void
{
    $deadline = microtime(true) + $milliseconds / 1000;
    while (microtime(true) < $deadline) {
        usleep(5_000);
    }
}

/** Wait until the condition holds; a loaded machine may run the children late */
function wait_until(callable $condition): void
{
    $deadline = microtime(true) + 10;
    while (!$condition() && microtime(true) < $deadline) {
        usleep(5_000);
    }
}

function child(int $milliseconds, int $code): int
{
    $pid = pcntl_fork();
    if ($pid === 0) {
        usleep($milliseconds * 1000);
        exit($code);
    }
    return $pid;
}

/** Wait for the child in another coroutine, the exit code arrives in $codes */
function wait_in_coroutine(int $pid, array &$codes): void
{
    Coroutine::run(static function () use ($pid, &$codes): void {
        $codes[] = pcntl_waitpid($pid, $status) === $pid ? pcntl_wexitstatus($status) : false;
    });
}

$codes = [];
wait_in_coroutine(child(300, 7), $codes);
pause(100);
Assert::true(pcntl_signal(SIGCHLD, $handler));
wait_until(static function () use (&$codes, &$handled): bool {
    return $codes !== [] && $handled === 1;
});
Assert::same($codes, [7]);
Assert::same($handled, 1);

/* the handler outlives the wait that libuv had the signal for */
$pid = child(50, 8);
wait_until(static function () use (&$handled): bool {
    return $handled === 2;
});
Assert::same($handled, 2);
Assert::same(pcntl_waitpid($pid, $status), $pid);
Assert::same(pcntl_wexitstatus($status), 8);

pcntl_signal(SIGCHLD, SIG_DFL);
$handled = 0;

$codes = [];
wait_in_coroutine(child(300, 9), $codes);
pause(100);
Assert::true(pcntl_signal(SIGCHLD, SIG_DFL));
wait_until(static function () use (&$codes): bool {
    return $codes !== [];
});
Assert::same($codes, [9]);
Assert::same($handled, 0);

$codes = [];
wait_in_coroutine(child(400, 10), $codes);
pause(100);
Assert::true(pcntl_signal(SIGCHLD, $handler));
pause(100);
Assert::true(pcntl_signal(SIGCHLD, SIG_DFL));
wait_until(static function () use (&$codes): bool {
    return $codes !== [];
});
Assert::same($codes, [10]);
Assert::same($handled, 0);

/* two waits share the signal with the handler */
$codes = [];
wait_in_coroutine(child(300, 11), $codes);
wait_in_coroutine(child(500, 12), $codes);
pause(100);
Assert::true(pcntl_signal(SIGCHLD, $handler));
wait_until(static function () use (&$codes, &$handled): bool {
    return count($codes) === 2 && $handled === 2;
});
Assert::same($codes, [11, 12]);
Assert::same($handled, 2);

echo "Done\n";
?>
--EXPECT--
Done
