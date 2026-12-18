--TEST--
swow_stream: socket_export_stream failure during libcat open must not cache a broken stream on the Socket
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_extension_not_exist('sockets');
skip_if_extension_not_exist('FFI');
?>
--INI--
ffi.enable=1
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Socket as SwowSocket;

use function Swow\Sync\waitAll;

// Warm up libuv's spare emfile_fd before probing descriptor allocation
(new SwowSocket(SwowSocket::TYPE_TCP))->bind('127.0.0.1', 0)->listen()->close();

$ffi = FFI::cdef('int dup(int oldfd); int dup2(int oldfd, int newfd); int close(int fd);');
$probeFd = $ffi->dup(0);
$ffi->close($probeFd);

$pair = [];
Assert::true(socket_create_pair(AF_UNIX, SOCK_STREAM, 0, $pair));
[$sock, $peer] = $pair;
$savedFd = $ffi->dup($probeFd);

try {
    // Occupy $probeFd on the event loop so cat_socket_open_os_fd fails with EEXIST after php_stream_xport_create
    $ffi->close($probeFd);
    $srv = (new SwowSocket(SwowSocket::TYPE_TCP))->bind('127.0.0.1', 0)->listen();
    Coroutine::run(static function () use ($srv): void {
        try {
            $srv->accept();
        } catch (Throwable) {
        }
    });

    $exported = @socket_export_stream($sock);
    Assert::false($exported);

    $srv->close();
    waitAll();
    Assert::same($ffi->dup2($savedFd, $probeFd), $probeFd);
    $ffi->close($savedFd);
    $savedFd = -1;

    // Once the conflicting watcher is closed and the original fd is restored, exporting must yield a working stream
    $stream = socket_export_stream($sock);
    Assert::true(is_resource($stream));
    Assert::same(socket_write($peer, 'x'), 1);
    Assert::same(fread($stream, 1), 'x');
    fclose($stream);
} finally {
    if ($savedFd >= 0) {
        $ffi->dup2($savedFd, $probeFd);
        $ffi->close($savedFd);
    }
    try {
        socket_close($peer);
    } catch (Throwable) {
    }
    try {
        socket_close($sock);
    } catch (Throwable) {
    }
}

echo "Done\n";
?>
--EXPECT--
Done
