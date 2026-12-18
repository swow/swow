--TEST--
swow_curl: CURLOPT_SHARE error retention, slist callback replacement, and active multi guards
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

use Swow\Socket;

$tmpFile = sys_get_temp_dir() . '/swow_curl_r2_' . getmypid() . '_' . getRandomBytes(6);
file_put_contents($tmpFile, str_repeat('P', 1024));

[$server, $serverCo] = createHttpTestServer(body: 'OK', headers: ['X-A' => '1', 'X-B' => '2']);
$url = sprintf('http://127.0.0.1:%d/', $server->getSockPort());

$slowServer = new Socket(Socket::TYPE_TCP);
$slowServer->bind('127.0.0.1', 0)->listen();
$slowUrl = sprintf('http://127.0.0.1:%d/', $slowServer->getSockPort());

try {
    // 1. A failing CURLOPT_SHARE call must not release the currently attached CurlShareHandle
    $sh = curl_share_init();
    curl_share_setopt($sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
    $chShare = curl_init($url);
    curl_setopt($chShare, CURLOPT_PROXY, '');
    curl_setopt($chShare, CURLOPT_RETURNTRANSFER, true);
    Assert::true(curl_setopt($chShare, CURLOPT_SHARE, $sh));
    unset($sh);
    try {
        @curl_setopt($chShare, CURLOPT_SHARE, 'invalid');
    } catch (TypeError) {
    }
    Assert::same(curl_exec($chShare), 'OK');
    unset($chShare);

    // 2. Replacing CURLOPT_HTTPHEADER inside a callback during an active transfer must not free the in-use slist
    $chSlist = curl_init($url);
    curl_setopt($chSlist, CURLOPT_PROXY, '');
    curl_setopt($chSlist, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($chSlist, CURLOPT_HTTPHEADER, ['X-First: one', 'X-Second: two']);
    $replacedSlist = false;
    curl_setopt($chSlist, CURLOPT_HEADERFUNCTION, static function ($ch, string $line) use (&$replacedSlist): int {
        if (!$replacedSlist) {
            $replacedSlist = true;
            try {
                @curl_setopt($ch, CURLOPT_HTTPHEADER, ['X-Replaced: yes']);
            } catch (Error) {
            }
        }
        return strlen($line);
    });
    Assert::same(curl_exec($chSlist), 'OK');
    unset($chSlist);

    // 3. An easy handle attached to an in-flight CurlMultiHandle must reject CURLOPT_POSTFIELDS / curl_reset between curl_multi_exec steps
    $mh = curl_multi_init();
    $chMulti = curl_init($slowUrl);
    curl_setopt($chMulti, CURLOPT_PROXY, '');
    curl_setopt($chMulti, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($chMulti, CURLOPT_POSTFIELDS, ['file' => new CURLFile($tmpFile)]);
    curl_multi_add_handle($mh, $chMulti);

    $active = 0;
    curl_multi_exec($mh, $active);
    $peer = $slowServer->accept(1000);

    $rejectedBetweenSteps = false;
    try {
        $ok1 = @curl_setopt($chMulti, CURLOPT_POSTFIELDS, 'mutated=1');
        $rejectedBetweenSteps = ($ok1 === false);
    } catch (Error) {
        $rejectedBetweenSteps = true;
    }
    Assert::true($rejectedBetweenSteps);

    $peer->close();
    curl_multi_remove_handle($mh, $chMulti);
    curl_multi_close($mh);
    unset($chMulti, $mh);
} finally {
    @unlink($tmpFile);
    $slowServer->close();
    $server->close();
    if ($serverCo->isAlive()) {
        $serverCo->kill();
    }
}

echo "Done\n";
?>
--EXPECT--
Done
