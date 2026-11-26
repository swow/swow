--TEST--
Time\Duration: the cache does not outlive the request that filled it
--INI--
swow.closure_serializer=1
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
needs_php_version('<', '8.6.0');
skip_if(!PHP_ZTS, 'the requests have to run in one process');
skip_if(!class_exists(Swow\Thread::class), 'threads are not available');
?>
--FILE--
<?php

require __DIR__ . '/../include/bootstrap.php';

/* The cache holds a request scoped object and a caller that runs after the swow
 * shutdown handlers, such as a session save handler, may still build a Duration.
 * A worker thread is one request, so a chain of threads reuses the module like a
 * worker process does; the object must not survive that boundary, or the next
 * request would read a pointer into the freed heap. */
$probe = __DIR__ . '/cache_across_requests.inc';
$failed = [];

for ($i = 1; $i <= 3; $i++) {
    $thread = new Swow\Thread(static function () use ($probe, $i, &$failed): void {
        ob_start();
        try {
            require $probe;
        } catch (Throwable $e) {
            $failed[] = 'request' . $i . ' threw ' . $e::class;
        }
        $out = (string) ob_get_clean();
        if ($out !== 'value=424242') {
            $failed[] = 'request' . $i . ' returned ' . var_export($out, true);
        }
    });
    $thread->start();
    $thread->wait();
    echo 'request' . $i . '=' . ($failed === [] ? 'ok' : 'failed') . "\n";
}

?>
--EXPECT--
request1=ok
request2=ok
request3=ok
