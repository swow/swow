--TEST--
swow_misc: Swow\Utils\Handler::__construct invoked on an instance must throw Error instead of ZEND_UNREACHABLE
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Utils\Handler;

// the class is final and cannot be created without its constructor, so take an
// instance from the API that makes them and call the constructor again
$h = Swow\Debug\registerExtendedStatementHandler(static function (): void {}, force: true);
Assert::isInstanceOf($h, Handler::class);
Assert::throws(static function () use ($h): void {
    $m = new ReflectionMethod(Handler::class, '__construct');
    if (PHP_VERSION_ID < 80100) {
        $m->setAccessible(true);
    }
    $m->invoke($h);
}, Error::class);
$h->remove();

Assert::throws(static fn(): Handler => new Handler(), Error::class);

echo "Done\n";
?>
--EXPECT--
Done
