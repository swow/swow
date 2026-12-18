--TEST--
swow_curl: cloning a CurlHandle with a __call trampoline callback must not share the trampoline
--XFAIL--
Waiting for upstream zend_fcc_dup() trampoline fix: https://github.com/php/php-src/issues/25263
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

class CurlTrampolineHeaderHandler
{
    public int $calls = 0;

    /** @param array<int, mixed> $args */
    public function __call(string $name, array $args): int
    {
        $this->calls++;
        return strlen((string) $args[1]);
    }
}

[$server, $serverCo] = createHttpTestServer(body: 'OK', headers: ['X-A' => '1', 'X-B' => '2']);
$url = sprintf('http://127.0.0.1:%d/', $server->getSockPort());

try {
    $handler = new CurlTrampolineHeaderHandler();
    $base = curl_init($url);
    curl_setopt($base, CURLOPT_PROXY, '');
    curl_setopt($base, CURLOPT_RETURNTRANSFER, true);
    curl_setopt($base, CURLOPT_HEADERFUNCTION, [$handler, 'onHeader']);

    $cloned = clone $base;
    Assert::same(curl_exec($base), 'OK');
    Assert::same(curl_exec($cloned), 'OK');
    Assert::greaterThanEq($handler->calls, 4);
    unset($base, $cloned);
} finally {
    $server->close();
    if ($serverCo->isAlive()) {
        $serverCo->kill();
    }
}

echo "Done\n";
?>
--EXPECT--
Done
