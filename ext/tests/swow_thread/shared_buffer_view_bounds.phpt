--TEST--
swow_thread: SharedBuffer view* rejects length exceeding HT_MAX_SIZE
--SKIPIF--
<?php
use Swow\SharedBuffer;

require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(SharedBuffer::class);
skip_if(PHP_INT_SIZE < 8, '64-bit only');
skip_if(PHP_OS_FAMILY === 'Windows', 'Windows commits pagefile for anonymous mappings');
try {
    $probe = new SharedBuffer(0x100000001);
    unset($probe);
} catch (Throwable $e) {
    skip('cannot allocate 4 GiB + 1 SharedBuffer: ' . $e->getMessage());
}
?>
--FILE--
<?php
use Swow\SharedBuffer;

require __DIR__ . '/../include/bootstrap.php';

$large = new SharedBuffer(0x100000001);
Assert::throws(static function () use ($large): void {
    $large->viewI8(0, 0x100000001);
}, ValueError::class);

echo "Done\n";
?>
--EXPECT--
Done
