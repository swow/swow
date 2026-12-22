--TEST--
swow_sockets: a waiting call gives the blocking mode of the socket back, and does not depend on it
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_extension_not_exist('sockets');
skip_if_extension_not_exist('pcntl');
skip_if_function_not_exist('proc_open');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

/* A program that is started with the descriptor reads it natively: in non-blocking mode the
 * read fails with EAGAIN instead of waiting for the message, which comes later. */
function readByProgram($stream, $peer): string
{
    $process = proc_open(['dd', 'bs=1024', 'count=1'], [$stream, ['pipe', 'w'], ['pipe', 'w']], $pipes);
    usleep(100 * 1000);
    fwrite($peer, 'late');
    $output = stream_get_contents($pipes[1]);
    proc_close($process);
    return $output;
}

$buffer = ['buffer_size' => 16, 'controllen' => 64];
$calls = [
    // no address like that and no listening socket: the mode has to come back after a failure too
    'socket_sendto' => [false, static fn(Socket $socket) => @socket_sendto($socket, 'x', 1, 0, '/nonexistent')],
    'socket_connect' => [false, static fn(Socket $socket) => @socket_connect($socket, '/nonexistent')],
    'socket_accept' => [false, static fn(Socket $socket) => @socket_accept($socket)],
    'socket_sendmsg' => [1, static fn(Socket $socket) => socket_sendmsg($socket, ['iov' => ['x']], 0)],
    'socket_sendmsg without flags' => [1, static fn(Socket $socket) => socket_sendmsg($socket, ['iov' => ['x']])],
    'socket_recvfrom' => [4, static fn(Socket $socket) => socket_recvfrom($socket, $data, 16, 0, $from)],
    'socket_recvmsg' => [4, static function (Socket $socket) use ($buffer) {
        return @socket_recvmsg($socket, $buffer, 0);
    }],
    'socket_recvmsg without flags' => [4, static function (Socket $socket) use ($buffer) {
        $result = @socket_recvmsg($socket, $buffer);
        Assert::same($buffer['iov'], ['ping']);
        return $result;
    }],
];
foreach ($calls as $name => [$expected, $call]) {
    // the data is there at once, or comes while the call waits for it
    foreach ([false, true] as $wait) {
        [$stream, $peer] = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_DGRAM, 0);
        $socket = socket_import_stream($stream);
        if ($expected === 4) {
            Coroutine::run(static function () use ($wait, $peer): void {
                if ($wait) {
                    usleep(10 * 1000);
                }
                fwrite($peer, 'ping');
            });
        }
        Assert::same($call($socket), $expected, $name);
        Assert::same(readByProgram($stream, $peer), 'late', $name . ($wait ? ' after a wait' : ''));
    }
}
echo "mode: kept\n";

/* Another process that shares the socket clears O_NONBLOCK all the time: the receiving calls
 * must still never block this process, whose ticker sends the messages. */
$socket = socket_create(AF_INET, SOCK_DGRAM, SOL_UDP);
Assert::true(socket_bind($socket, '127.0.0.1', 0));
socket_getsockname($socket, $address, $port);
$peer = socket_create(AF_INET, SOCK_DGRAM, SOL_UDP);
$parent = getmypid();
$child = pcntl_fork();
if ($child === 0) {
    while (posix_getppid() === $parent) {
        socket_set_block($socket);
    }
    Swow\Process\kill(getmypid(), SIGKILL);
}
$receivers = [
    static fn() => socket_recvfrom($socket, $data, 16, 0, $from, $fromPort),
    static function () use ($socket, $buffer) {
        return @socket_recvmsg($socket, $buffer, 0);
    },
    static function () use ($socket, $buffer) {
        return @socket_recvmsg($socket, $buffer);
    },
];
for ($i = 0; $i < 300; $i++) {
    Coroutine::run(static function () use ($peer, $port): void {
        usleep(1000);
        socket_sendto($peer, 'ping', 4, 0, '127.0.0.1', $port);
    });
    Assert::same($receivers[$i % 3](), 4);
}
Swow\Process\kill($child, SIGKILL);
pcntl_waitpid($child, $status);
echo "shared: never blocked\n";
?>
--EXPECT--
mode: kept
shared: never blocked
