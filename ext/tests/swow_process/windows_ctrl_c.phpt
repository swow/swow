--TEST--
swow_process: Windows SIGINT terminates the child process
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(PHP_OS_FAMILY !== 'Windows', 'Windows only');
require_once __DIR__ . '/../include/bootstrap.php';
try {
    php_options_with_swow();
} catch (Throwable) {
    skip('cannot run with swow');
}
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Process\ChildProcess;

$args = array_merge([test_php_path()], php_options_with_swow(), [
    '-r',
    'fwrite(STDOUT, "ready\n"); fflush(STDOUT); while (true) { usleep(10000); }',
]);
$process = ChildProcess::spawn($args, [
    'stdout' => 'pipe',
]);

$stdout = $process->getStdout();
Assert::same(trim(fgets($stdout)), 'ready');
$process->kill(\Swow\Process\SIGINT);
$status = $process->wait(2000);

Assert::true($process->hasExited());
Assert::false($status->isExited());
Assert::true($status->isSignaled());
Assert::same($status->getTermSignal(), \Swow\Process\SIGINT);
Assert::same($status->getExitCode(), -1);
echo "Done\n";

?>
--EXPECT--
Done
