--TEST--
swow_stream: fclose() from another coroutine while fread() is suspended must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

use function Swow\Sync\waitAll;

[$s1, $s2] = createSocketPair();
stream_set_timeout($s1, 0, 30000);

Coroutine::run(static function () use ($s1): void {
    @fread($s1, 1024);
});

@fclose($s1);
waitAll();
@fclose($s2);

echo "Done\n";
?>
--EXPECT--
Done
