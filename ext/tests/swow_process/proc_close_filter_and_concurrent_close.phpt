--TEST--
swow_process: proc_close inside stream filter, concurrent proc_close across coroutines, and pcntl_waitpid status exception safety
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

use function Swow\Sync\waitAll;

class ProcCloseInFilter extends php_user_filter
{
    /** @var resource|null */
    public static $proc;
    public static bool $attempted = false;

    public function filter($in, $out, &$consumed, bool $closing): int
    {
        while ($bucket = stream_bucket_make_writeable($in)) {
            $consumed += $bucket->datalen;
            stream_bucket_append($out, $bucket);
        }
        if (!self::$attempted && is_resource(self::$proc)) {
            self::$attempted = true;
            @proc_close(self::$proc);
        }
        return PSFS_PASS_ON;
    }
}

stream_filter_register('swow.proc_close_in_filter', ProcCloseInFilter::class);

// 1. Calling proc_close() while a user stream filter is actively filtering pipe data must not free the in-use php_stream
$cmd = [PHP_BINARY, '-n', '-r', 'echo "hello\n";'];
$pipes = [];
$proc = proc_open($cmd, [
    0 => ['pipe', 'r'],
    1 => ['pipe', 'w'],
    2 => ['pipe', 'w'],
], $pipes);
Assert::true(is_resource($proc));
fclose($pipes[0]);
stream_filter_append($pipes[1], 'swow.proc_close_in_filter', STREAM_FILTER_READ);
ProcCloseInFilter::$proc = $proc;
$line = fgets($pipes[1]);
Assert::same($line, "hello\n");
ProcCloseInFilter::$proc = null;
if (is_resource($pipes[1])) {
    fclose($pipes[1]);
}
if (is_resource($pipes[2])) {
    fclose($pipes[2]);
}
if (is_resource($proc)) {
    proc_close($proc);
}

// 2. Concurrent proc_close() on the same process handle across two coroutines must not double-decref pipes or UAF proc
$pipes2 = [];
$proc2 = proc_open([PHP_BINARY, '-n', '-r', 'usleep(40000);'], [
    0 => ['pipe', 'r'],
    1 => ['pipe', 'w'],
    2 => ['pipe', 'w'],
], $pipes2);
Assert::true(is_resource($proc2));

$results = [];
$c1 = Coroutine::run(static function () use ($proc2, &$results): void {
    $results[] = @proc_close($proc2);
});
$c2 = Coroutine::run(static function () use ($proc2, &$results): void {
    $results[] = @proc_close($proc2);
});
waitAll();
Assert::same(count($results), 2);

// 3. pcntl_waitpid must check exceptions thrown while converting $status and must not clobber $status when canceled
if (function_exists('pcntl_waitpid')) {
    $badStatus = new stdClass();
    set_error_handler(static function (int $errno, string $errstr): bool {
        throw new Error($errstr, $errno);
    });
    try {
        Assert::throws(static function () use (&$badStatus): void {
            pcntl_waitpid(-1, $badStatus, 0);
        }, Error::class);
    } finally {
        restore_error_handler();
    }
    Assert::isInstanceOf($badStatus, stdClass::class);
}

echo "Done\n";
?>
--EXPECT--
Done
