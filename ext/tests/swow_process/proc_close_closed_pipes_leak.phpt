--TEST--
swow_process: proc_close after fclose+unset pipes must not leak pipe zend_resource
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_function_not_exist('proc_open');
skip_if_function_not_exist('proc_close');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$spec = [0 => ['pipe', 'r'], 1 => ['pipe', 'w']];
$proc = proc_open([PHP_BINARY, '-r', 'echo "hi";'], $spec, $pipes);
Assert::true(is_resource($proc));
fclose($pipes[0]);
Assert::same(stream_get_contents($pipes[1]), 'hi');
fclose($pipes[1]);
unset($pipes);
Assert::same(proc_close($proc), 0);

echo "Done\n";
?>
--EXPECT--
Done
