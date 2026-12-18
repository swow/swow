--TEST--
swow_ssl: non-string SNI_server_certs certificate/key must throw instead of crashing
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!Swow\Extension::isBuiltWith('openssl'), 'extension must be built with ssl');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Socket;
use Swow\SocketException;

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
$client = new Socket(Socket::TYPE_TCP);
$client->connect('127.0.0.1', $server->getSockPort());
$conn = $server->accept();

Assert::throws(static function () use ($conn): void {
    $conn->enableCrypto([
        'SNI_server_certs' => [
            'example.com' => ['certificate' => 1, 'certificate_key' => 1],
        ],
    ]);
}, SocketException::class);

$conn->close();
$client->close();
$server->close();

echo "Done\n";
?>
--EXPECT--
Done
