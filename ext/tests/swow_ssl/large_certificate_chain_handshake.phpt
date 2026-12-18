--TEST--
swow_ssl: TLS handshake with certificate chain exceeding CAT_SSL_BUFFER_SIZE (>24KB) must not deadlock
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!Swow\Extension::isBuiltWith('openssl'), 'extension must be built with ssl');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Socket;

use function Swow\Sync\waitAll;

$pems = testX509PEMs();
$certPem = $pems['selfsigned']['cert'];
$keyPem = $pems['selfsigned']['key'];

// Repeat extra certs in the chain so the Server Certificate flight exceeds 24KB (> CAT_SSL_BUFFER_SIZE)
$chainFile = tempnam(sys_get_temp_dir(), 'swow_bigchain_');
$keyFile = tempnam(sys_get_temp_dir(), 'swow_bigkey_');
file_put_contents($chainFile, str_repeat($certPem, 40));
file_put_contents($keyFile, $keyPem);

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();

Coroutine::run(static function () use ($server, $chainFile, $keyFile): void {
    $conn = $server->accept();
    $conn->setReadTimeout(2000);
    $conn->setWriteTimeout(2000);
    $conn->enableCrypto([
        'certificate' => $chainFile,
        'certificate_key' => $keyFile,
        'verify_peer' => false,
    ]);
    $conn->send('ok');
    $conn->close();
});

$client = new Socket(Socket::TYPE_TCP);
$client->setReadTimeout(2000);
$client->setWriteTimeout(2000);
$client->connect('127.0.0.1', $server->getSockPort());
$client->enableCrypto(['verify_peer' => false, 'verify_peer_name' => false]);
Assert::same($client->recvString(2), 'ok');
waitAll();

$client->close();
$server->close();
@unlink($chainFile);
@unlink($keyFile);

echo "Done\n";
?>
--EXPECT--
Done
