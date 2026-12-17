--TEST--
swow_buffer: locked buffer must reject alloc and prepare/extend overflow must throw BufferException
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\BufferException;

// 1. Buffer::alloc() must respect SWOW_BUFFER_CHECK_LOCK like every other mutating Buffer method
$locked = new Buffer(0);
$locked->lock();
try {
    Assert::throws(static function () use ($locked): void {
        $locked->alloc(32);
    }, Error::class, expectMessage: '/Buffer has been locked/');
    Assert::same($locked->getSize(), 0);
} finally {
    $locked->unlock();
}

// 2. Buffer::prepare(PHP_INT_MAX) on a non-empty buffer overflows size addition and must throw BufferException
$buf = new Buffer(16);
$buf->append('abcd');
Assert::throws(static function () use ($buf): void {
    $buf->prepare(PHP_INT_MAX);
}, BufferException::class);

echo "Done\n";
?>
--EXPECT--
Done
