--TEST--
swow_socket: failed recvFrom and peekFrom must not write uninitialized stack memory into address or port
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\Socket;
use Swow\SocketException;

$udp = new Socket(Socket::TYPE_UDP);
$udp->bind('127.0.0.1', 0);

try {
    $buf = new Buffer(32);
    $address = 'sentinel_addr';
    $port = 42424;

    Assert::throws(static function () use ($udp, $buf, &$address, &$port): void {
        $udp->recvFrom($buf, 0, 16, $address, $port, 5);
    }, SocketException::class);
    Assert::same($address, 'sentinel_addr');
    Assert::same($port, 42424);

    Assert::throws(static function () use ($udp, &$address, &$port): void {
        $udp->recvStringFrom(16, $address, $port, 5);
    }, SocketException::class);
    Assert::same($address, 'sentinel_addr');
    Assert::same($port, 42424);
} finally {
    $udp->close();
}

$closed = new Socket(Socket::TYPE_UDP);
$address2 = 'untouched';
$port2 = 7777;
Assert::throws(static function () use ($closed, &$address2, &$port2): void {
    $closed->peekStringFrom(16, $address2, $port2);
}, SocketException::class);
Assert::same($address2, 'untouched');
Assert::same($port2, 7777);

echo "Done\n";
?>
--EXPECT--
Done
