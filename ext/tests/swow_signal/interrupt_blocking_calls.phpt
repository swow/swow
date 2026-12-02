--TEST--
swow_signal: a pcntl handler does not fail the blocking calls it interrupts
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_extension_not_exist('pcntl');
skip_if_extension_not_exist('posix');
skip_if_extension_not_exist('sockets');
skip_if_function_not_exist('proc_open');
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

/* pcntl_signal() installs its handlers with SA_RESTART by default, so the kernel resumes a
 * read, a write or an accept after the handler and PHP never sees EINTR. Only select() is
 * never restarted. The hooked calls have to behave in the same way:
 *
 * | call interrupted 100 ms in, data ready 300 ms in | result                       |
 * | socket_read, socket_recv, socket_recvfrom        | the data                     |
 * | socket_accept                                    | the connection               |
 * | fread on a socket pair, on a command pipe        | the data                     |
 * | socket_select                                    | false with an EINTR warning  |
 */

/** The signal arrives 100 ms into the wait of the caller, $ready runs 300 ms in */
function interrupt(callable $ready): void
{
    Coroutine::run(static function (): void {
        usleep(100_000);
        posix_kill(posix_getpid(), SIGUSR1);
    });
    Coroutine::run(static function () use ($ready): void {
        /* a handled signal ends usleep() early, so wait for the clock instead */
        $deadline = microtime(true) + 0.3;
        while (microtime(true) < $deadline) {
            usleep(10_000);
        }
        $ready();
    });
}

function elapsed(float $started): float
{
    return microtime(true) - $started;
}

socket_create_pair(AF_UNIX, SOCK_STREAM, 0, $pair);
interrupt(static fn() => socket_write($pair[1], 'hello'));
$started = microtime(true);
Assert::same(socket_read($pair[0], 5), 'hello');
Assert::greaterThan(elapsed($started), 0.25);
Assert::same(socket_last_error($pair[0]), 0);
Assert::same($handled, 1);

interrupt(static fn() => socket_write($pair[1], 'world'));
Assert::same(socket_recv($pair[0], $buffer, 5, MSG_WAITALL), 5);
Assert::same($buffer, 'world');
Assert::same($handled, 2);

socket_create_pair(AF_UNIX, SOCK_DGRAM, 0, $datagram);
interrupt(static fn() => socket_write($datagram[1], 'dgram'));
Assert::same(socket_recvfrom($datagram[0], $buffer, 16, 0, $from), 5);
Assert::same($buffer, 'dgram');
Assert::same(socket_last_error($datagram[0]), 0);
Assert::same($handled, 3);

$server = socket_create(AF_INET, SOCK_STREAM, SOL_TCP);
socket_bind($server, '127.0.0.1', 0);
socket_listen($server);
socket_getsockname($server, $address, $port);
$client = socket_create(AF_INET, SOCK_STREAM, SOL_TCP);
interrupt(static fn() => socket_connect($client, '127.0.0.1', $port));
$started = microtime(true);
Assert::isInstanceOf(socket_accept($server), Socket::class);
Assert::greaterThan(elapsed($started), 0.25);
Assert::same($handled, 4);

$streams = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
interrupt(static fn() => fwrite($streams[1], 'pair'));
Assert::same(fread($streams[0], 4), 'pair');
Assert::same($handled, 5);

$process = proc_open(
    [PHP_BINARY, '-n', '-r', 'usleep(300000); echo "pipe";'],
    [1 => ['pipe', 'w']],
    $pipes
);
interrupt(static fn() => null);
Assert::same(fread($pipes[1], 4), 'pipe');
Assert::same($handled, 6);
proc_close($process);

/* select() ends with EINTR, and leaves the arrays as they were */
interrupt(static fn() => null);
$started = microtime(true);
$read = [$pair[0]];
$write = $except = null;
Assert::false(@socket_select($read, $write, $except, 3));
Assert::lessThan(elapsed($started), 1.0);
Assert::same(socket_last_error(), SOCKET_EINTR);
Assert::contains(error_get_last()['message'] ?? '', 'Interrupted system call');
Assert::count($read, 1);
Assert::same($handled, 7);

/* let the coroutines of the last interrupt() finish */
usleep(400_000);

echo "Done\n";
?>
--EXPECT--
Done
