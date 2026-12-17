--TEST--
swow_websocket: unmask must perform COW on interned string and mask must respect start/length
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\WebSocket\WebSocket;

$buf = new Buffer(0);
$buf->write(0, 'hello'); // shares interned string literal
$snap = $buf->toString();
WebSocket::unmask($buf, 0, -1, '1234');

Assert::same('hello', 'hello');
Assert::same($snap, 'hello');
Assert::notSame($buf->toString(), 'hello');

// mask with empty masking key must still honor start/length
Assert::same(WebSocket::mask('abcdef', 1, 3, ''), 'bcd');

echo "Done\n";
?>
--EXPECT--
Done
