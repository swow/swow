--TEST--
swow_fs: canceling fopen() blocked on FIFO must not leak file descriptor
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
require __DIR__ . '/../include/bootstrap.php';
skip_if_win();
skip_if_cannot_create_fifo();
skip_if(!is_dir('/proc/self/fd'), '/proc/self/fd required');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$fifo = make_fifo();
$beforeFds = count(scandir('/proc/self/fd'));

$co = Coroutine::run(static function () use ($fifo): void {
    @fopen($fifo, 'r');
});
msleep(20);
$co->kill();

// Open the FIFO read-write (O_RDWR) so it never blocks if uv_cancel() won the race,
// while still unblocking the worker thread's open(O_RDONLY) when it already started
$rw = @fopen($fifo, 'r+');
if (is_resource($rw)) {
    fclose($rw);
}

$afterFds = count(scandir('/proc/self/fd'));
$deadline = microtime(true) + 2.0;
while ($afterFds !== $beforeFds && microtime(true) < $deadline) {
    msleep(5);
    $afterFds = count(scandir('/proc/self/fd'));
}
@unlink($fifo);
Assert::same($afterFds, $beforeFds);

echo "Done\n";
?>
--EXPECT--
Done
