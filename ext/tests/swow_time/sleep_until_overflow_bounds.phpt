--TEST--
swow_time: time_sleep_until with huge finite float or INF must not trigger float-to-uint64 overflow UB
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

if (PHP_VERSION_ID >= 80200) {
    Assert::throws(static function (): void {
        time_sleep_until(1e20);
    }, ValueError::class);
    Assert::throws(static function (): void {
        time_sleep_until(INF);
    }, ValueError::class);
} else {
    Assert::false(@time_sleep_until(1e20));
    Assert::false(@time_sleep_until(INF));
}

echo "Done\n";
?>
--EXPECT--
Done
