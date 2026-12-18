--TEST--
swow_signal: a pcntl handler ends the waits of its signal
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if(!extension_loaded('pcntl'), 'pcntl extension is required');
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

pcntl_async_signals(true);

$handled = 0;
pcntl_signal(SIGUSR1, static function () use (&$handled): void {
    $handled++;
});

/* the signal arrives 100 ms into each wait below */

[$read, $write] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
stream_set_blocking($read, false);

$context = new Io\Poll\Context();
$context->add(new StreamPollHandle($read), [Io\Poll\Event::Read]);

Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
Assert::throws(static function () use ($context): void {
    $context->wait(Time\Duration::fromMilliseconds(3000));
}, Io\Poll\FailedPollWaitException::class, Io\Poll\FailedPollOperationException::ERROR_INTERRUPTED);
Assert::lessThan(microtime(true) - $started, 1.0);
Assert::same($handled, 1);

/* a signal interrupts stream_select the way it does without swow: false and an
 * EINTR warning */
Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
$r = [$read];
$w = $e = null;
$result = @stream_select($r, $w, $e, 3, 0);
$error = error_get_last();
Assert::false($result);
Assert::lessThan(microtime(true) - $started, 1.0);
Assert::contains($error['message'] ?? '', 'Interrupted system call');
Assert::same($handled, 2);

/* msleep reports the milliseconds that are left */
Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
$left = msleep(3000);
Assert::lessThan(microtime(true) - $started, 1.0);
Assert::greaterThan($left, 2000);
Assert::same($handled, 3);

/* sleep reports the seconds that are left. The rounding differs between libcs,
 * so only the elapsed time and the range are fixed here */
Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
$left = sleep(3);
Assert::greaterThanEq($left, 2);
Assert::lessThanEq($left, 3);
Assert::lessThan(microtime(true) - $started, 1.0);
Assert::same($handled, 4);

/* time_nanosleep reports the rest as an array, and usleep reports nothing */
Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
$left = time_nanosleep(3, 0);
Assert::isArray($left);
Assert::greaterThanEq($left['seconds'], 2);
Assert::lessThan($left['seconds'], 3);
Assert::greaterThanEq($left['nanoseconds'], 0);
Assert::lessThan($left['nanoseconds'], 1_000_000_000);
Assert::lessThan(microtime(true) - $started, 1.0);
Assert::same($handled, 5);

Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
Assert::null(usleep(3_000_000));
Assert::lessThan(microtime(true) - $started, 1.0);
Assert::same($handled, 6);

/* An uninterrupted sleep still reports the full time, and true */
$started = microtime(true);
Assert::true(time_nanosleep(0, 200_000_000));
Assert::greaterThan(microtime(true) - $started, 0.1);
Assert::same($handled, 6);

/* A signal handled outside a wait leaves nothing behind: the notification byte
 * is drained when it arrives, so the next wait is not cut short */
posix_kill(posix_getpid(), SIGUSR1);
usleep(20_000);
Assert::same($handled, 7);
$started = microtime(true);
Assert::same(msleep(200), 0);
Assert::greaterThan(microtime(true) - $started, 0.15);

/* SIG_IGN does not end a wait */
pcntl_signal(SIGUSR1, SIG_IGN);
Coroutine::run(static function (): void {
    usleep(100_000);
    posix_kill(posix_getpid(), SIGUSR1);
});
$started = microtime(true);
$left = msleep(400);
Assert::same($left, 0);
Assert::greaterThan(microtime(true) - $started, 0.3);
/* the handler was unset, so the count does not move */
Assert::same($handled, 7);

/* TSan counts pre-fork fibers as live threads and sets ignore_interceptors in forked children */
if (getenv('SWOW_TSAN') === false) {
    /* Setting SIG_IGN or SIG_DFL must keep the disposition that pcntl just installed
     * instead of restoring the handler that the wrapper replaced */
    $childRaising = static function (int $signo): bool {
        $pid = pcntl_fork();
        if ($pid === 0) {
            posix_kill(posix_getpid(), $signo);
            usleep(50_000);
            exit(0);
        }
        pcntl_waitpid($pid, $status);
        return pcntl_wifsignaled($status) === false;
    };

    pcntl_signal(SIGUSR2, static function (): void {});
    pcntl_signal(SIGUSR2, SIG_IGN);
    Assert::true($childRaising(SIGUSR2), 'SIG_IGN must keep the signal ignored');

    pcntl_signal(SIGUSR2, static function (): void {});
    pcntl_signal(SIGUSR2, SIG_DFL);
    Assert::false($childRaising(SIGUSR2), 'SIG_DFL must restore the default action');

    /* Forking must not end the waits of the process that forked */
    pcntl_signal(SIGUSR2, static function (): void {});
    $pid = pcntl_fork();
    if ($pid === 0) {
        usleep(100_000);
        exit(0);
    }
    $started = microtime(true);
    Assert::same(msleep(400), 0);
    Assert::greaterThan(microtime(true) - $started, 0.3);
    pcntl_waitpid($pid, $status);
}

echo "Done\n";
?>
--EXPECT--
Done
