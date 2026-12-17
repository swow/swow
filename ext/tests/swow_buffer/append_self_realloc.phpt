--TEST--
swow_buffer: appending buffer to itself across realloc must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;

$buf = new Buffer(64);
$buf->write(0, str_repeat('A', 64));
$buf->append($buf);
Assert::same($buf->toString(), str_repeat('A', 128));

echo "Done\n";
?>
--EXPECT--
Done
