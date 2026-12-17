--TEST--
swow_coroutine: spawning coroutines during main coroutine shutdown must not UAF map HashTable
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$spawned = false;
Coroutine::run(static function () use (&$spawned): void {
    try {
        Coroutine::yield();
    } finally {
        if (!$spawned) {
            $spawned = true;
            for ($i = 0; $i < 256; $i++) {
                Coroutine::run(static function (): void {
                    Coroutine::yield();
                });
            }
        }
    }
});
Coroutine::run(static function (): void {
    Coroutine::yield();
});

echo "Done\n";
?>
--EXPECT--
Done
