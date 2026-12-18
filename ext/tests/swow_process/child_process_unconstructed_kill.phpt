--TEST--
swow_process: unconstructed ChildProcess::kill() must throw instead of calling kill(-1)
--SKIPIF--
<?php
use Swow\Process\ChildProcess;

require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(ChildProcess::class);

?>
--FILE--
<?php
use Swow\Process\ChildProcess;

require __DIR__ . '/../include/bootstrap.php';

$p = (new ReflectionClass(ChildProcess::class))->newInstanceWithoutConstructor();
// Use signal 0 so even if unfixed it does not terminate other processes
Assert::throws(static fn() => $p->kill(0), Throwable::class);

echo "Done\n";
?>
--EXPECT--
Done
