--TEST--
Time\Duration: a worker thread starts with an empty cache
--INI--
swow.closure_serializer=1
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
needs_php_version('<', '8.6.0');
skip_if(!extension_loaded('swow'), 'the extension is not loaded');
skip_if(!class_exists('Swow\Thread'), 'threads are not available');
skip_if(!PHP_ZTS, 'threads need a ZTS build');
?>
--FILE--
<?php

require __DIR__ . '/../include/bootstrap.php';

/* The globals of a thread created after module startup are not zeroed by the
 * module, so the cache slot starts as garbage unless the request clears it.
 * This thread never touches Time\Duration itself; the factory call below only
 * proves the class works inside it. */
$thread = new Swow\Thread(static function (): void {
    echo 'thread=' . Time\Duration::fromSeconds(11)->seconds . PHP_EOL;
});
$thread->start();
$thread->wait();

/* The main thread keeps working after the worker has gone */
echo 'main=' . Time\Duration::fromSeconds(22)->seconds . PHP_EOL;

?>
--EXPECT--
thread=11
main=22
