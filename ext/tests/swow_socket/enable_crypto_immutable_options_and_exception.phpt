--TEST--
swow_socket: Socket::enableCrypto must not mutate shared options array in place, must stop on conversion exception, and must reject NUL paths
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!Swow\Extension::isBuiltWith('openssl'), 'extension must be built with openssl');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Socket;

function makeCryptoSocketPair(): array
{
    $server = new Socket(Socket::TYPE_TCP);
    $server->bind('127.0.0.1', 0)->listen();
    $client = new Socket(Socket::TYPE_TCP);
    $accepted = null;
    $wr = new Swow\Sync\WaitReference();
    Coroutine::run(static function () use ($server, &$accepted, $wr): void {
        $accepted = $server->accept(1000);
    });
    $client->connect('127.0.0.1', $server->getSockPort());
    Swow\Sync\WaitReference::wait($wr);
    return [$server, $client, $accepted];
}

// 1. Passing a shared/COW array with a non-string scalar option must not mutate the caller's array element in place
[$s1, $c1, $a1] = makeCryptoSocketPair();
try {
    $sharedOpts = [
        'peer_name' => 12345,
        'verify_peer' => false,
    ];
    $copyOpts = $sharedOpts;
    $a1?->close();
    try {
        $c1->enableCrypto($sharedOpts);
    } catch (Throwable) {
    }
    Assert::same($copyOpts['peer_name'], 12345);
    Assert::same($sharedOpts['peer_name'], 12345);
} finally {
    $c1->close();
    $a1?->close();
    $s1->close();
}

// 2. An object option failing string conversion must abort enableCrypto immediately with Error
[$s2, $c2, $a2] = makeCryptoSocketPair();
try {
    Assert::throws(static function () use ($c2): void {
        $c2->enableCrypto([
            'peer_name' => new stdClass(),
            'verify_peer' => false,
        ]);
    }, Error::class, expectMessage: '/could not be converted to string/');
} finally {
    $c2->close();
    $a2?->close();
    $s2->close();
}

// 3. Embedded NUL bytes in certificate / ca_file paths must be rejected with ValueError
[$s3, $c3, $a3] = makeCryptoSocketPair();
try {
    Assert::throws(static function () use ($c3): void {
        $c3->enableCrypto([
            'certificate' => "/nonexistent/cert.pem\0trailing",
            'verify_peer' => false,
        ]);
    }, ValueError::class);
} finally {
    $c3->close();
    $a3?->close();
    $s3->close();
}

// 4. Duplicate certificates in ca_file must not leak X509 structs or fail handshake setup
$pems = testX509PEMs();
$caPem = $pems['ca']['cert'];
$serverCertPem = $pems['localhost']['cert'];
$serverKeyPem = $pems['localhost']['key'];
$tmpDir = sys_get_temp_dir() . '/swow_dup_ca_' . getmypid() . '_' . bin2hex(random_bytes(4));
mkdir($tmpDir, 0700, true);
$dupCaFile = $tmpDir . '/dup_ca.pem';
$srvCertFile = $tmpDir . '/srv.crt';
$srvKeyFile = $tmpDir . '/srv.key';
file_put_contents($dupCaFile, $caPem . "\n" . $caPem);
file_put_contents($srvCertFile, $serverCertPem);
file_put_contents($srvKeyFile, $serverKeyPem);
[$s4, $c4, $a4] = makeCryptoSocketPair();
try {
    $wr = new Swow\Sync\WaitReference();
    $srvCo = Coroutine::run(static function () use ($a4, $srvCertFile, $srvKeyFile, $wr): void {
        $a4->enableCrypto([
            'certificate' => $srvCertFile,
            'certificate_key' => $srvKeyFile,
            'verify_peer' => false,
        ]);
    });
    $dupCaUri = 'file://' . (str_starts_with($dupCaFile, '/') ? '' : '/') . str_replace('\\', '/', $dupCaFile);
    $c4->enableCrypto([
        'ca_file' => $dupCaUri,
        'peer_name' => 'localhost',
        'verify_peer' => true,
    ]);
    Swow\Sync\WaitReference::wait($wr);
} finally {
    $c4->close();
    $a4?->close();
    $s4->close();
    @unlink($dupCaFile);
    @unlink($srvCertFile);
    @unlink($srvKeyFile);
    @rmdir($tmpDir);
}

echo "Done\n";
?>
--EXPECT--
Done
