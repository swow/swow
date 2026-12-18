--TEST--
swow_curl: POSTFIELDS reset in callback, curl_reset postfields cleanup before clone, and concurrent curl_multi_exec guard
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
use Swow\Sync\WaitGroup;

$tmpFile = sys_get_temp_dir() . '/swow_curl_mime_' . getmypid() . '_' . getRandomBytes(6);
file_put_contents($tmpFile, str_repeat('M', 65536));

[$server, $serverCo] = createHttpTestServer(body: 'OK');
$url = sprintf('http://127.0.0.1:%d/', $server->getSockPort());

try {
    // 1. Replacing CURLOPT_POSTFIELDS inside a progress callback while uploading CURLFile must not UAF curl_mime
    $ch = curl_init($url);
    curl_setopt($ch, CURLOPT_PROXY, '');
    curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($ch, CURLOPT_POSTFIELDS, ['upload' => new CURLFile($tmpFile)]);
    curl_setopt($ch, CURLOPT_NOPROGRESS, false);
    $attempted = false;
    curl_setopt($ch, CURLOPT_XFERINFOFUNCTION, static function ($ch) use (&$attempted): int {
        if (!$attempted) {
            $attempted = true;
            try {
                @curl_setopt($ch, CURLOPT_POSTFIELDS, 'replaced=1');
            } catch (Error) {
            }
        }
        return 0;
    });
    try {
        curl_exec($ch);
    } catch (Throwable) {
    }
    unset($ch);

    // 2. curl_reset must clear cached ch->postfields so cloning afterwards does not resurrect deleted CURLFile state
    $ch2 = curl_init($url);
    curl_setopt($ch2, CURLOPT_POSTFIELDS, ['upload' => new CURLFile($tmpFile)]);
    curl_reset($ch2);
    @unlink($tmpFile);
    $cloned = clone $ch2;
    curl_setopt($cloned, CURLOPT_URL, $url);
    curl_setopt($cloned, CURLOPT_PROXY, '');
    curl_setopt($cloned, CURLOPT_RETURNTRANSFER, true);
    Assert::same(curl_exec($cloned), 'OK');
    unset($cloned, $ch2);

    // 3. Modifying an easy handle while it is actively transferring inside curl_multi_exec must be rejected
    $slowServer = new Socket(Socket::TYPE_TCP);
    $slowServer->bind('127.0.0.1', 0)->listen();
    $slowCo = Coroutine::run(static function () use ($slowServer): void {
        try {
            $conn = $slowServer->accept();
            msleep(80);
            $conn->send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nOK");
            $conn->close();
        } catch (Throwable) {
        }
    });

    try {
        $mh = curl_multi_init();
        $mch = curl_init(sprintf('http://127.0.0.1:%d/', $slowServer->getSockPort()));
        curl_setopt($mch, CURLOPT_PROXY, '');
        curl_setopt($mch, CURLOPT_RETURNTRANSFER, true);
        curl_multi_add_handle($mh, $mch);

        $resetRejected = false;
        $wg = new WaitGroup();
        $wg->add(2);
        Coroutine::run(static function () use ($mh, $wg): void {
            try {
                do {
                    $status = curl_multi_exec($mh, $active);
                    if ($active) {
                        curl_multi_select($mh, 0.2);
                    }
                } while ($active && $status === CURLM_OK);
            } finally {
                $wg->done();
            }
        });
        Coroutine::run(static function () use ($mch, &$resetRejected, $wg): void {
            try {
                msleep(15);
                try {
                    curl_reset($mch);
                } catch (Error) {
                    $resetRejected = true;
                }
            } finally {
                $wg->done();
            }
        });

        $wg->wait(5000);
        curl_multi_remove_handle($mh, $mch);
        curl_multi_close($mh);
        Assert::true($resetRejected);
    } finally {
        $slowServer->close();
        if ($slowCo->isAlive()) {
            $slowCo->kill();
        }
    }
} finally {
    @unlink($tmpFile);
    $server->close();
    if ($serverCo->isAlive()) {
        $serverCo->kill();
    }
}

echo "Done\n";
?>
--EXPECT--
Done
