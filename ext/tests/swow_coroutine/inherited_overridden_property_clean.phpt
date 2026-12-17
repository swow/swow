--TEST--
swow_coroutine: overriding an inherited property on a Coroutine subclass leaves a dead slot that must not NULL-deref on exit
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

class BasePropCoroutine extends Coroutine
{
    public mixed $prop = 'base';
}

class ChildPropCoroutine extends BasePropCoroutine
{
    public mixed $prop = 'child';
}

$ran = false;
$c = new ChildPropCoroutine(static function () use (&$ran): void {
    $cur = Coroutine::getCurrent();
    Assert::same($cur->prop, 'child');
    $ran = true;
});
$c->resume();

Assert::true($ran);
echo "Done\n";
?>
--EXPECT--
Done
