--TEST--
swow_ssl: enableCrypto with non-existent ca_file must fail immediately instead of continuing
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

Assert::throws(static function () use ($client): void {
    @$client->enableCrypto([
        'verify_peer' => true,
        'verify_peer_name' => false,
        'ca_file' => '/nonexistent/swow_audit_ca.pem',
        'allow_self_signed' => true,
    ]);
}, SocketException::class, expectMessage: '/SSL_CTX_load_verify_locations/');

$conn->close();
$client->close();
$server->close();

echo "Done\n";
?>
--EXPECT--
Done
