--TEST--
swow_ssl: TLS send whose ciphertext equals exact encrypted_buffer_size (20480) must not abort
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
$cert = tempnam(sys_get_temp_dir(), 'swow_cert_');
$key = tempnam(sys_get_temp_dir(), 'swow_key_');
file_put_contents($cert, $pems['selfsigned']['cert']);
file_put_contents($key, $pems['selfsigned']['key']);

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();

// Test both TLS 1.3 (20436B -> 16406 + 4074 = 20480B) and TLS 1.2 GCM (20422B -> 20480B)
$sizes = [20422, 20436];
Coroutine::run(static function () use ($server, $cert, $key, $sizes): void {
    $conn = $server->accept();
    $conn->enableCrypto([
        'certificate' => $cert,
        'certificate_key' => $key,
        'verify_peer' => false,
    ]);
    foreach ($sizes as $sz) {
        $received = $conn->readString($sz);
        Assert::same(strlen($received), $sz);
    }
    $conn->close();
});

$client = new Socket(Socket::TYPE_TCP);
$client->connect('127.0.0.1', $server->getSockPort());
$client->enableCrypto(['verify_peer' => false, 'verify_peer_name' => false]);
foreach ($sizes as $sz) {
    $client->send(str_repeat('S', $sz));
}
waitAll();
$client->close();
$server->close();
@unlink($cert);
@unlink($key);

echo "Done\n";
?>
--EXPECT--
Done
