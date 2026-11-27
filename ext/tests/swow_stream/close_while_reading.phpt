--TEST--
swow_stream: closing a stream while another coroutine reads it
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Channel;
use Swow\Coroutine;
use Swow\Socket;
use Swow\Sync\WaitReference;

$wr = new WaitReference();
$release = new Channel();

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
$port = $server->getSockPort();

Coroutine::run(static function () use ($server, $wr, $release): void {
    $connection = $server->accept();
    /* keep the peer open until the stream is closed below, so that the reader
     * stays blocked and the close cancels it instead of the peer ending it */
    $release->pop();
    $connection->close();
    $server->close();
});

$stream = stream_socket_client("tcp://127.0.0.1:{$port}", $errno, $errstr, 5);
Assert::notSame($stream, false);

$readResult = 'pending';
Coroutine::run(static function () use ($stream, $wr, &$readResult): void {
    /* the cancellation must not touch the stream storage after it is freed */
    $readResult = fread($stream, 8192);
});

usleep(200000);
fclose($stream);
unset($stream);
$release->push(true);

$wr::wait($wr);

/* the cancelled read reports failure instead of data */
Assert::same($readResult, false);

echo "Done\n";

?>
--EXPECT--
Done
