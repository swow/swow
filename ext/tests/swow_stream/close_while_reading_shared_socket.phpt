--TEST--
swow_stream: closing a stream shared with a Swow\Socket while a read is pending
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Socket as SwowSocket;
use Swow\Sync\WaitReference;

/*
 * Swow\Socket::open() adopts the stream's internal socket, which raises its
 * reference count, so closing the stream only drops one reference and the
 * pending read is not cancelled. The stream storage used to be freed at that
 * point while another coroutine was still suspended inside the read.
 *
 * The peer closes instead of sending, so the reader is woken by EOF: no data
 * is written into the stream buffer and the only freed memory it can touch is
 * the stream storage itself.
 */

$wr = new WaitReference();

$listener = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$name = stream_socket_get_name($listener, false);
$port = (int) substr($name, strrpos($name, ':') + 1);

Coroutine::run(static function () use ($listener, $wr): void {
    $peer = stream_socket_accept($listener, 5);
    // the client closes the stream below while its reader is suspended
    usleep(500000);
    @fclose($peer);
    @fclose($listener);
});

$stream = stream_socket_client("tcp://127.0.0.1:{$port}", $errno, $errstr, 5);
Assert::notSame($stream, false);

// share the internal socket, so closing the stream keeps it alive
$socket = new SwowSocket(SwowSocket::TYPE_TCP);
$socket->open($stream);

$readerDone = false;
Coroutine::run(static function () use ($stream, &$readerDone): void {
    try {
        fread($stream, 8192);
    } catch (Throwable $exception) {
        // any exception is fine, the point is not to touch freed memory
    }
    $readerDone = true;
});

// let the reader suspend inside the socket recv
usleep(200000);
Assert::false($readerDone);

// closing the stream must not free the storage under the suspended reader
fclose($stream);
unset($stream);

for ($i = 0; $i < 200 && !$readerDone; $i++) {
    usleep(10000);
}
Assert::true($readerDone);

$socket->close();
$wr::wait($wr);

echo "Done\n";

?>
--EXPECT--
Done
