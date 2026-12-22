--TEST--
swow_sockets: socket_close must take effect before it wakes the coroutines that wait for the socket
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_extension_not_exist('sockets');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

function closeWhileReading(Socket $socket, callable $close): void
{
    $reader = Coroutine::run(static function () use ($socket): void {
        Assert::false(@socket_recv($socket, $data, 16, 0));
        Assert::same(socket_last_error(), SOCKET_EBADF);
        // the socket is closed already, as it is after a native socket_close()
        try {
            socket_close($socket);
            echo "Never here\n";
        } catch (Error $error) {
            echo 'reader: ', $error->getMessage(), "\n";
        }
        try {
            socket_recv($socket, $data, 16, 0);
            echo "Never here\n";
        } catch (Error $error) {
            echo 'reader: ', $error->getMessage(), "\n";
        }
    });
    $close();
    Assert::false($reader->isAlive());
    try {
        socket_close($socket);
        echo "Never here\n";
    } catch (Error $error) {
        echo 'closer: ', $error->getMessage(), "\n";
    }
}

Assert::true(socket_create_pair(AF_UNIX, SOCK_STREAM, 0, $pair));
closeWhileReading($pair[0], static fn() => socket_close($pair[0]));
// the descriptor is really closed
Assert::same(socket_read($pair[1], 16), '');

// a socket that belongs to a stream, which the reader closes meanwhile
Assert::true(socket_create_pair(AF_UNIX, SOCK_STREAM, 0, $pair));
$stream = socket_export_stream($pair[0]);
Coroutine::run(static function () use ($pair, $stream): void {
    Assert::false(@socket_recv($pair[0], $data, 16, 0));
    fclose($stream);
});
socket_close($pair[0]);
Assert::false(is_resource($stream));
Assert::same(socket_read($pair[1], 16), '');

echo "Done\n";
?>
--EXPECT--
reader: socket_close(): Argument #1 ($socket) has already been closed
reader: socket_recv(): Argument #1 ($socket) has already been closed
closer: socket_close(): Argument #1 ($socket) has already been closed
Done
