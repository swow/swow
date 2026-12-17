--TEST--
swow_coroutine/nested: nested cross-coroutine call or non-zero-level eval must not clear outer switch_denied
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;

$c1 = Coroutine::run(static function (): void {
    Coroutine::yield();
});
$c2 = Coroutine::run(static function (): void {
    Coroutine::yield();
});

$c1->call(static function () use ($c1, $c2): void {
    // Inner cross-coroutine call also sees s_coroutine != current, but must not clear outer denial on return
    $c2->call(static function (): void {});

    // msleep returns the unslept remainder immediately without yielding when switching is denied
    Assert::same(msleep(10), 10);
    Assert::throws(static function (): void {
        Coroutine::yield();
    }, Error::class);
    Assert::throws(static function () use ($c1): void {
        $c1->kill();
    }, Error::class);

    // Inner eval with level > 0 also denies switching, and must not clear outer denial on return
    $probe = static function () use ($c1): void {
        Coroutine::getCurrent()->eval('$evalDummy = 1;', 1);
        Assert::throws(static function () use ($c1): void {
            $c1->kill();
        }, Error::class);
    };
    $probe();
});

$c2->kill();
$c1->kill();
echo "Done\n";
?>
--EXPECT--
Done
