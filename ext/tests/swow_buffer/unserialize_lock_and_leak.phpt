--TEST--
swow_buffer: __unserialize must respect lock and release previous storage
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\Coroutine;
use Swow\Socket;

use function Swow\Sync\waitAll;

// 1. Must not leak previous allocation
$buf = new Buffer(128);
$buf->write(0, str_repeat('A', 64));
$buf->__unserialize(['value' => 'ok']);
Assert::same($buf->toString(), 'ok');

// 2. Must reject __unserialize while locked by in-flight socket read
$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
$client = new Socket(Socket::TYPE_TCP);
$client->connect('127.0.0.1', $server->getSockPort());
$conn = $server->accept();

$ioBuf = new Buffer(1024);
Coroutine::run(static function () use ($conn, $ioBuf): void {
    $n = $conn->recv($ioBuf);
    Assert::same($n, 500);
});

Assert::throws(static function () use ($ioBuf): void {
    $ioBuf->__unserialize(['value' => 'x']);
}, Error::class);

$client->send(str_repeat('B', 500));
waitAll();
Assert::same(strlen($ioBuf->toString()), 500);

$conn->close();
$client->close();
$server->close();

echo "Done\n";
?>
--EXPECT--
Done
