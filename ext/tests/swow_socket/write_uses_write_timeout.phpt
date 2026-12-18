--TEST--
swow_socket: send and write without explicit timeout must use writeTimeout rather than readTimeout
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\Errno;
use Swow\Socket;
use Swow\SocketException;

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
$client = new Socket(Socket::TYPE_TCP);
$conn = null;

try {
    $client->connect('127.0.0.1', $server->getSockPort());
    $conn = $server->accept();
    $client->setSendBufferSize(4096);
    $conn->setRecvBufferSize(4096);

    /* 1. recv / recvString without explicit timeout must use readTimeout, not writeTimeout */
    $conn->setReadTimeout(30);
    $conn->setWriteTimeout(1500);
    $buf = new Buffer(64);

    $start = hrtime(true);
    $readTimedOut = false;
    try {
        $conn->recv($buf);
    } catch (SocketException $e) {
        Assert::same($e->getCode(), Errno::ETIMEDOUT);
        $readTimedOut = true;
    }
    Assert::true($readTimedOut);
    Assert::lessThan((hrtime(true) - $start) / 1e6, USE_VALGRIND ? 1100.0 : 600.0);

    $start = hrtime(true);
    $readStringTimedOut = false;
    try {
        $conn->recvString(64);
    } catch (SocketException $e) {
        Assert::same($e->getCode(), Errno::ETIMEDOUT);
        $readStringTimedOut = true;
    }
    Assert::true($readStringTimedOut);
    Assert::lessThan((hrtime(true) - $start) / 1e6, USE_VALGRIND ? 1100.0 : 600.0);

    /* 2. send without explicit timeout must use writeTimeout, not readTimeout */
    $client->setReadTimeout(1200);
    $client->setWriteTimeout(30);

    $chunk = str_repeat('W', 1024 * 1024);
    $start = hrtime(true);
    $timedOut = false;
    try {
        for ($i = 0; $i < 32; $i++) {
            $client->send($chunk);
        }
    } catch (SocketException $e) {
        Assert::same($e->getCode(), Errno::ETIMEDOUT);
        $timedOut = true;
    }
    $elapsedMs = (hrtime(true) - $start) / 1e6;

    Assert::true($timedOut);
    Assert::lessThan($elapsedMs, USE_VALGRIND ? 1100.0 : 600.0);
} finally {
    $conn?->close();
    $client->close();
    $server->close();
}

echo "Done\n";
?>
--EXPECT--
Done
