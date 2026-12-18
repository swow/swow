--TEST--
swow_curl: CURLFile mutation across yield and concurrent curl_reset/fclose during curl_exec must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(PHP_SAPI !== 'cli', 'only for cli');
skip_if(!Swow\Extension::isBuiltWith('curl'), 'extension must be built with libcurl');
skip_if(PHP_OS === 'Darwin', 'curl hook is not working properly on macOS');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Socket;

use function Swow\Sync\waitAll;

// 1. Mutating CURLFile while curl_setopt(CURLOPT_POSTFIELDS) opens file asynchronously
$tmp = tempnam(sys_get_temp_dir(), 'swow_cf_');
file_put_contents($tmp, 'payload');
$cf = new CURLFile($tmp, str_repeat('a', 64), str_repeat('b', 64));
$ch = curl_init('http://127.0.0.1:1/');
Coroutine::run(static function () use ($ch, $cf): void {
    curl_setopt($ch, CURLOPT_POSTFIELDS, ['f' => $cf]);
});
$cf->name = 'x';
$cf->setMimeType('y');
$cf->setPostFilename('z');
waitAll();
@curl_close($ch);
@unlink($tmp);

// 2. Concurrent curl_reset / fclose during suspended curl_exec
$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
Coroutine::run(static function () use ($server): void {
    $conn = $server->accept();
    $conn->recvString();
    msleep(50);
    $conn->send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK");
    $conn->close();
});

$fp = tmpfile();
$ch2 = curl_init('http://127.0.0.1:' . $server->getSockPort() . '/');
curl_setopt($ch2, CURLOPT_PROXY, '');
curl_setopt($ch2, CURLOPT_FILE, $fp);
curl_setopt($ch2, CURLOPT_HTTPHEADER, ['X-Audit: 1']);

Coroutine::run(static function () use ($ch2): void {
    @curl_exec($ch2);
});
msleep(10);
try {
    curl_reset($ch2);
} catch (Throwable) {
}
@fclose($fp);
waitAll();
@curl_close($ch2);
$server->close();

echo "Done\n";
?>
--EXPECT--
Done
