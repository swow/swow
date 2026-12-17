--TEST--
swow_closure: __unserialize validates integer keys, non-anonymous closures, and error type names
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--INI--
swow.closure_serializer=1
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

// 1. Integer key in static_variables must not NULL-deref
Assert::throws(static function (): void {
    unserialize('O:7:"Closure":2:{s:4:"code";s:45:"$a = 1; return static function() use ($a) {};";s:16:"static_variables";a:2:{s:1:"a";i:1;i:0;i:2;}}');
}, Error::class);

// 2. Internal/fake closure must not suffer op_array union confusion
Assert::throws(static function (): void {
    unserialize('O:7:"Closure":2:{s:4:"code";s:39:"return Closure::fromCallable(\'strlen\');";s:16:"static_variables";a:1:{s:1:"a";i:1;}}');
}, Error::class);
Assert::throws(static function (): void {
    unserialize('O:7:"Closure":2:{s:4:"code";s:39:"return Closure::fromCallable(\'strlen\');";s:11:"doc_comment";s:7:"/**x*/ ";}');
}, Error::class);

// 3. Error messages must report the offending field's actual type
try {
    unserialize('O:7:"Closure":2:{s:4:"code";s:24:"return static fn() => 1;";s:11:"doc_comment";i:123;}');
    Assert::true(false);
} catch (ValueError $e) {
    Assert::contains($e->getMessage(), 'got int');
}

try {
    unserialize('O:7:"Closure":2:{s:4:"code";s:24:"return static fn() => 1;";s:16:"static_variables";i:123;}');
    Assert::true(false);
} catch (ValueError $e) {
    Assert::contains($e->getMessage(), 'got int');
}

echo "Done\n";
?>
--EXPECT--
Done
