--TEST--
swow_ssl: SNI_server_certs must dereference PHP references and reject paths with embedded NUL bytes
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

$certFile = tempnam(sys_get_temp_dir(), 'swow_sni_cert_');
$keyFile = tempnam(sys_get_temp_dir(), 'swow_sni_key_');
file_put_contents($certFile, $certPem);
file_put_contents($keyFile, $keyPem);

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();

try {
    // 1. Embedded NUL in SNI_server_certs path must be rejected instead of silently truncated
    $c1 = new Socket(Socket::TYPE_TCP);
    $c1->connect('127.0.0.1', $server->getSockPort());
    $s1 = $server->accept();
    $s1->setReadTimeout(300)->setWriteTimeout(300);
    $c1->setReadTimeout(300)->setWriteTimeout(300);
    $handshakePeer = Coroutine::run(static function () use ($c1): void {
        try {
            $c1->enableCrypto([
                'peer_name' => 'localhost',
                'verify_peer' => false,
                'verify_peer_name' => false,
            ]);
        } catch (Throwable) {
        }
    });
    try {
        Assert::throws(static function () use ($s1, $certFile, $keyFile): void {
            $s1->enableCrypto([
                'certificate' => $certFile,
                'certificate_key' => $keyFile,
                'SNI_server_certs' => [
                    'localhost' => [
                        'certificate' => $certFile . "\0ignored",
                        'certificate_key' => $keyFile,
                    ],
                ],
            ]);
        }, ValueError::class);
    } finally {
        $s1->close();
        $c1->close();
        if ($handshakePeer->isAlive()) {
            $handshakePeer->kill();
        }
    }

    // 2. PHP references inside SNI_server_certs must be dereferenced via ZVAL_DEREF
    $certRef = $certFile;
    $keyRef = $keyFile;
    $pairRef = [
        'certificate' => &$certRef,
        'certificate_key' => &$keyRef,
    ];
    $sniMap = [
        'localhost' => &$pairRef,
    ];

    $serverOk = false;
    Coroutine::run(static function () use ($server, $certFile, $keyFile, &$sniMap, &$serverOk): void {
        $conn = $server->accept();
        $conn->setReadTimeout(500)->setWriteTimeout(500);
        try {
            $conn->enableCrypto([
                'certificate' => $certFile,
                'certificate_key' => $keyFile,
                'verify_peer' => false,
                'SNI_server_certs' => &$sniMap,
            ]);
            $serverOk = true;
            $conn->send('sni_ok');
        } finally {
            $conn->close();
        }
    });

    $c2 = new Socket(Socket::TYPE_TCP);
    $c2->setReadTimeout(500)->setWriteTimeout(500);
    try {
        $c2->connect('127.0.0.1', $server->getSockPort());
        $c2->enableCrypto([
            'peer_name' => 'localhost',
            'verify_peer' => false,
            'verify_peer_name' => false,
        ]);
        Assert::same($c2->recvString(16), 'sni_ok');
    } finally {
        $c2->close();
    }
    waitAll();
    Assert::true($serverOk);
} finally {
    $server->close();
    @unlink($certFile);
    @unlink($keyFile);
}

echo "Done\n";
?>
--EXPECT--
Done
