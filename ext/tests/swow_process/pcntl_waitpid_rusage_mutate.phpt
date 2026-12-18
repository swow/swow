--TEST--
swow_process: mutating &$rusage across pcntl_waitpid coroutine yield must not crash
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

$rusage = [];
$pid = pcntl_fork();
if ($pid === 0) {
    usleep(50000);
    exit(0);
}

Coroutine::run(static function () use ($pid, &$rusage): void {
    $status = 0;
    $ret = pcntl_waitpid($pid, $status, 0, $rusage);
    Assert::same($ret, $pid);
});

$rusage = 0x41414141; // overwrite reference while coroutine is suspended
waitAll();
Assert::isArray($rusage);

echo "Done\n";
?>
--EXPECT--
Done
