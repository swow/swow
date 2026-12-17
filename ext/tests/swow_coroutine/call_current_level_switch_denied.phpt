--TEST--
swow_coroutine: Coroutine::call with non-zero level on current coroutine must deny switching and hooked properties must clean cleanly
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

// 1. Calling Coroutine::call(..., $level != 0) on the current coroutine rewinds EG(current_execute_data) and must deny switching
$worker = Coroutine::run(static function (): void {
    $outer = static function (): void {
        Coroutine::getCurrent()->call(static function (): void {
            Assert::throws(static function (): void {
                Coroutine::yield();
            }, Error::class, expectMessage: '/Coroutine switch denied/');
        }, 1);
    };
    $outer();
});
if ($worker->isAlive()) {
    $worker->resume();
}

// 2. PHP 8.4+ hooked typed property on a Coroutine subclass must remain marked IS_PROP_UNINIT after coroutine exit cleanup
if (PHP_VERSION_ID >= 80400) {
    eval(<<<'PHP'
        class HookedPropertyCoroutine extends Swow\Coroutine
        {
            public string $label = 'ready' {
                get => $this->label;
            }
        }

        $coro = HookedPropertyCoroutine::run(static function (): void {});
        Assert::throws(static function () use ($coro): string {
            return $coro->label;
        }, Error::class, expectMessage: '/must not be accessed before initialization/');
        PHP);
}

echo "Done\n";
?>
--EXPECT--
Done
