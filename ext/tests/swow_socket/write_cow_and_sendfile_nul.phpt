--TEST--
swow_socket: write() must preserve COW array elements and sendFile() must reject NUL bytes
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Socket;

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
$client = new Socket(Socket::TYPE_TCP);
$client->connect('127.0.0.1', $server->getSockPort());
$conn = $server->accept();

// 1. Socket::write must not mutate COW/immutable array elements in place
$a = [123];
$b = $a;
$client->write($a);
Assert::same($b[0], 123);
Assert::same($conn->recvString(3), '123');

// 2. Socket::sendFile must reject embedded NUL bytes
$tmp = tempnam(sys_get_temp_dir(), 'swow_sf_');
file_put_contents($tmp, 'secret');
Assert::throws(static function () use ($client, $tmp): void {
    $client->sendFile($tmp . "\0.txt");
}, ValueError::class);
@unlink($tmp);

$conn->close();
$client->close();
$server->close();

echo "Done\n";
?>
--EXPECT--
Done
