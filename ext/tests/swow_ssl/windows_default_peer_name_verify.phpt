--TEST--
swow_ssl: Windows default TLS must enforce peer_name
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(PHP_OS_FAMILY !== 'Windows', 'Windows only');
skip_if(!Swow\Extension::isBuiltWith('openssl'), 'extension must be built with ssl');
skip_if_offline();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Socket;
use Swow\SocketException;

$client = new Socket(Socket::TYPE_TCP);
$client->connect('www.example.com', 443);
Assert::throws(static function () use ($client): void {
    $client->enableCrypto([
        'verify_peer' => true,
        'verify_peer_name' => true,
        'peer_name' => 'mismatched.invalid.example',
    ]);
}, SocketException::class);
$client->close();

echo "Done\n";
?>
--EXPECT--
Done
