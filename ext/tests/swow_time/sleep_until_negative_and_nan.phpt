--TEST--
swow_time: time_sleep_until with negative or NaN timestamp must warn and return false immediately
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

if (PHP_VERSION_ID >= 80200) {
    Assert::throws(static function (): void {
        time_sleep_until(-1.0);
    }, ValueError::class);
    Assert::throws(static function (): void {
        time_sleep_until(NAN);
    }, ValueError::class);
} else {
    Assert::false(@time_sleep_until(-1.0));
    Assert::false(@time_sleep_until(NAN));
}

echo "Done\n";
?>
--EXPECT--
Done
