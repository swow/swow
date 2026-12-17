--TEST--
swow_buffer: start + length signed overflow in readable space check must reject without UB
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\Socket;
use Swow\WebSocket\WebSocket;

$buf = new Buffer(16);
$buf->write(0, 'abcd');

Assert::throws(static function () use ($buf): void {
    $buf->read(1, PHP_INT_MAX);
}, ValueError::class);

Assert::throws(static function (): void {
    WebSocket::mask('abcd', 1, PHP_INT_MAX, '1234');
}, ValueError::class);

$udp = new Socket(Socket::TYPE_UDP);
$udp->bind('127.0.0.1', 0);
try {
    Assert::throws(static function () use ($udp, $buf): void {
        $udp->recv($buf, 1, PHP_INT_MAX);
    }, ValueError::class);
} finally {
    $udp->close();
}

echo "Done\n";
?>
--EXPECT--
Done
