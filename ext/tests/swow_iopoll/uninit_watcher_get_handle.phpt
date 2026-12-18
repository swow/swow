--TEST--
swow_iopoll: Context and Watcher must reject serialization and unserialization
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$ctx = new Io\Poll\Context();
Assert::throws(static function () use ($ctx): void {
    serialize($ctx);
}, Exception::class);

Assert::throws(static function (): void {
    unserialize('O:15:"Io\Poll\Context":0:{}');
}, Exception::class);

Assert::throws(static function (): void {
    unserialize('O:15:"Io\Poll\Watcher":0:{}');
}, Exception::class);

Assert::throws(static function (): void {
    (new ReflectionClass(Io\Poll\Context::class))->newInstanceWithoutConstructor();
}, ReflectionException::class);

Assert::throws(static function (): void {
    (new ReflectionClass(Io\Poll\Watcher::class))->newInstanceWithoutConstructor();
}, ReflectionException::class);

echo "Done\n";
?>
--EXPECT--
Done
