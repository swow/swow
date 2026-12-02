--TEST--
swow_stream: polling a pipe does not leave it in non-blocking mode
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_function_not_exist('proc_open');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* The poll handle of libuv turns O_NONBLOCK on and leaves it on. A pipe that was polled once
 * then answered the next fread() with an empty string, and took only a pipe buffer of the
 * next fwrite(). The mode before the poll has to be back when the poll returns. */

function command(string $code): array
{
    $process = proc_open([PHP_BINARY, '-n', '-r', $code], [0 => ['pipe', 'r'], 1 => ['pipe', 'w']], $pipes);
    return [$process, $pipes];
}

/* stream_select() times out first, then the read waits for the data */
[$process, $pipes] = command('usleep(300000); echo "pipe";');
$read = [$pipes[1]];
$write = $except = null;
Assert::same(stream_select($read, $write, $except, 0, 100_000), 0);
Assert::same(fread($pipes[1], 4), 'pipe');
proc_close($process);

/* a write larger than the pipe buffer is still written as a whole */
[$process, $pipes] = command('usleep(200000); $n = 0; while (!feof(STDIN)) { $n += strlen(fread(STDIN, 65536)); } echo $n;');
$read = $except = null;
$write = [$pipes[0]];
Assert::same(stream_select($read, $write, $except, 0, 100_000), 1);
Assert::same(fwrite($pipes[0], str_repeat('x', 1 << 20)), 1 << 20);
fclose($pipes[0]);
Assert::same(stream_get_contents($pipes[1]), (string) (1 << 20));
proc_close($process);

/* a pipe that the script set to non-blocking mode stays in that mode */
[$process, $pipes] = command('usleep(300000); echo "pipe";');
stream_set_blocking($pipes[1], false);
$read = [$pipes[1]];
$write = $except = null;
Assert::same(stream_select($read, $write, $except, 0, 50_000), 0);
Assert::same(fread($pipes[1], 4), '');
stream_set_blocking($pipes[1], true);
Assert::same(fread($pipes[1], 4), 'pipe');
proc_close($process);

/* Io\Poll, where Swow provides it */
if (class_exists(Io\Poll\Context::class) &&
    (new ReflectionClass(Io\Poll\Context::class))->getExtensionName() === 'Swow') {
    [$process, $pipes] = command('usleep(300000); echo "pipe";');
    $context = new Io\Poll\Context();
    $context->add(new StreamPollHandle($pipes[1]), [Io\Poll\Event::Read]);
    Assert::count($context->wait(Time\Duration::fromMilliseconds(100)), 0);
    unset($context);
    Assert::same(fread($pipes[1], 4), 'pipe');
    proc_close($process);
}

echo "Done\n";
?>
--EXPECT--
Done
