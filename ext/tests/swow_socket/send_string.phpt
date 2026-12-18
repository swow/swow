--TEST--
swow_socket: send string
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_offline();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$socket = new Swow\Socket(Swow\Socket::TYPE_TCP);
$host = 'www4.bing.com';
$request =
    "GET / HTTP/1.1\r\n" .
    "Host: {$host}\n" .
    "\rFOO";
$socket->connect($host, 80)
    ->send($request, length: strlen($request) - 3, timeout: $socket->getWriteTimeout())
    ->send("\n");
$result = $socket->recvString();
phpt_var_dump($result);
Assert::contains($result, 'HTTP/1.1');

echo "Done\n";
?>
--EXPECT--
Done
