--TEST--
swow_fs: canceling a blocked flock() coroutine must stop the worker immediately before a reused fd is locked
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_function_not_exist('proc_open');
skip_if_function_not_exist('proc_close');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$file1 = sys_get_temp_dir() . '/swow_flock_cancel_1_' . getmypid() . '_' . bin2hex(random_bytes(4));
$file2 = sys_get_temp_dir() . '/swow_flock_cancel_2_' . getmypid() . '_' . bin2hex(random_bytes(4));
file_put_contents($file1, 'a');
file_put_contents($file2, 'b');

$holderPipes = [];
$holderProc = proc_open(
    [
        test_php_path(),
        '-n',
        '-r',
        '$fp = fopen($argv[1], "r+"); flock($fp, LOCK_EX); fwrite(STDOUT, "locked\n"); fflush(STDOUT); fgets(STDIN);',
        $file1,
    ],
    [
        0 => ['pipe', 'r'],
        1 => ['pipe', 'w'],
        2 => ['pipe', 'w'],
    ],
    $holderPipes
);
Assert::true(is_resource($holderProc));
Assert::same(trim((string) fgets($holderPipes[1])), 'locked');

$entering = false;
$blocked = Coroutine::run(static function () use ($file1, &$entering): void {
    $fp = fopen($file1, 'r+');
    try {
        $entering = true;
        flock($fp, LOCK_EX);
    } finally {
        fclose($fp);
    }
});

while (!$entering) {
    usleep(1000);
}
usleep(10000);
$blocked->kill();
Assert::false($blocked->isAlive());

$reused = fopen($file2, 'r+');
usleep(15000);

$probe = fopen($file2, 'r+');
try {
    Assert::true(flock($probe, LOCK_EX | LOCK_NB));
    Assert::true(flock($probe, LOCK_UN));
} finally {
    fclose($probe);
    fclose($reused);
    fclose($holderPipes[0]);
    fclose($holderPipes[1]);
    fclose($holderPipes[2]);
    proc_close($holderProc);
    @unlink($file1);
    @unlink($file2);
}

echo "Done\n";
?>
--EXPECT--
Done
