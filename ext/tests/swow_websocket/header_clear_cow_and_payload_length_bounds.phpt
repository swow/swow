--TEST--
swow_websocket: Header::clear after COW separation, zero-arg ZPP on getPayloadLength, and negative payloadLength validation
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\WebSocket\Header;

// 1. COW separation after clear() and a 2-byte header mutator must zero tail bytes and update buffer length
$h = new Header();
$h->setPayloadInfo(20, '');
$snapshot = $h->toString();
Assert::same(strlen($snapshot), 2);

// Trigger COW when length === 2 (< 14), then grow to 10-byte extended masked header without setting masking key explicitly
$h->setFin(false);
$h->setPayloadLength(70000);
Assert::same($h->getHeaderSize(), 10);

// clear() sets buffer length to 0; mutating header flags afterwards must keep length synced with getHeaderSize()
$h->clear();
$h->setFin(true);
Assert::same($h->getLength(), $h->getHeaderSize());
Assert::same(strlen($h->toString()), 10);

// 2. getPayloadLength() must reject unexpected arguments
Assert::throws(static function () use ($h): void {
    $h->getPayloadLength('extra');
}, ArgumentCountError::class);

// 3. Negative payloadLength must throw ValueError instead of wrapping to uint64_t
Assert::throws(static function () use ($h): void {
    $h->setPayloadLength(-1);
}, ValueError::class);

// 4. Single-flag mutators must not truncate appended payload bytes
$withPayload = new Header();
$withPayload->setPayloadLength(5);
$withPayload->append('hello');
Assert::same($withPayload->getLength(), 7);
$withPayload->setOpcode(2)->setFin(false)->setRSV1(true)->setRSV2(true)->setRSV3(true);
Assert::same($withPayload->getLength(), 7);
Assert::same($withPayload->read($withPayload->getHeaderSize()), 'hello');

// 5. Incomplete header must reject getPayloadLength() and getMaskingKey() without reading uninitialized memory
$partial = new Header();
$partial->clear();
$partial->write(0, "\x81\xfe");
Assert::count($partial->__debugInfo(), 6);
Assert::throws(static function () use ($partial): void {
    $partial->getPayloadLength();
}, Error::class, expectMessage: '/WebSocket header is incomplete/');
Assert::throws(static function () use ($partial): void {
    $partial->getMaskingKey();
}, Error::class, expectMessage: '/WebSocket header is incomplete/');

// 6. Freshly allocated (zero-length) header must fail before reading byte 1
$uninit = new Header();
$uninit->close();
$uninit->alloc(14);
Assert::throws(static function () use ($uninit): void {
    $uninit->getPayloadLength();
}, Error::class, expectMessage: '/WebSocket header is incomplete/');
Assert::throws(static function () use ($uninit): void {
    $uninit->getMaskingKey();
}, Error::class, expectMessage: '/WebSocket header is incomplete/');

echo "Done\n";
?>
--EXPECT--
Done
