--TEST--
swow_coroutine/nested: bailout inside Coroutine::call restores execute_data and switch_denied
--SKIPIF--
<?php
if (getenv('SWOW_TSAN') !== false) {
    exit('skip TSan cannot handle PHP bailout');
}
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;

$other = Coroutine::run(static function (): void {
    Coroutine::yield();
});

$bystander = Coroutine::run(static function (): void {
    Coroutine::yield();
});

Coroutine::run(static function () use ($other): void {
    $other->call(static function (): void {
        eval('function swowCallBailoutInvalid(): void { return 1; }');
    });
});

if ($other->isAlive()) {
    $other->kill();
}
if ($bystander->isAlive()) {
    $bystander->kill();
}

echo "Done\n";
?>
--EXPECTREGEX--
(?![\s\S]*Coroutine switch denied)[\s\S]*Fatal error: (?:\[Fatal error in R\d+\] )?A void function must not return a value[\s\S]*
