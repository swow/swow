--TEST--
swow_websocket: Header mutators must enforce COW and lock, and Buffer in-place unmask must invalidate cached zend_string hash
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\WebSocket\Header;
use Swow\WebSocket\Opcode;
use Swow\WebSocket\WebSocket;

// 1. Header mutators must not overwrite an interned string literal or shared toString() snapshot
$literal = '0123456789abcd';
$header = new Header();
$header->write(0, $literal);
$header->setOpcode(Opcode::BINARY);
Assert::same($literal, '0123456789abcd');

$snapshot = $header->toString();
$header->setFin(!$header->getFin());
Assert::notSame($header->toString(), $snapshot);

// 2. Header mutators must reject mutation while the underlying Buffer is locked
$header->lock();
try {
    Assert::throws(static function () use ($header): void {
        $header->setOpcode(Opcode::PING);
    }, Error::class);
} finally {
    $header->unlock();
}

// 3. In-place Buffer mutation (such as WebSocket::unmask) must forget any cached ZSTR_H hash
$buf = new Buffer(0);
$buf->write(0, 'aaaaa');
$before = $buf->toString();
$warmHash = [$before => 1];
unset($before, $warmHash);

WebSocket::unmask($buf, 0, -1, "\x01\x01\x01\x01");
$after = $buf->toString();
Assert::same($after, '`````');
$map = [$after => 'found'];
Assert::same($map['`````'] ?? null, 'found');

echo "Done\n";
?>
--EXPECT--
Done
