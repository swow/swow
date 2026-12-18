--TEST--
swow_process: pcntl_waitpid rusage reference bound to a typed property during wait must enforce TypeError
--SKIPIF--
<?php
if (getenv('SWOW_TSAN') !== false) {
    exit('skip TSan cannot handle fork with coroutines');
}
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_function_not_exist('pcntl_fork');
skip_if_function_not_exist('pcntl_waitpid');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

use function Swow\Sync\waitAll;

$pid = pcntl_fork();
if ($pid === 0) {
    usleep(30000);
    exit(0);
}
Assert::greaterThan($pid, 0);

$holder = new class {
    public int $typed = 7;
};
$rusage = [];
$status = 0;
$threwTypeError = false;

Coroutine::run(static function () use ($pid, &$status, &$rusage, &$threwTypeError): void {
    try {
        pcntl_waitpid($pid, $status, 0, $rusage);
    } catch (TypeError) {
        $threwTypeError = true;
    }
});

Coroutine::run(static function () use ($holder, &$rusage): void {
    // Bind the $rusage reference to a typed int property while pcntl_waitpid is parked
    $rusage = 42;
    $holder->typed = &$rusage;
});

waitAll();

Assert::true($threwTypeError);
Assert::true(is_int($holder->typed));
Assert::same($holder->typed, 42);
echo "Done\n";
?>
--EXPECT--
Done
