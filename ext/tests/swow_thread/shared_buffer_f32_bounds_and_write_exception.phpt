--TEST--
swow_thread: SharedBuffer::viewF32 overflow must throw ValueError and write* must stop when error handler throws
--SKIPIF--
<?php
use Swow\SharedBuffer;

require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(SharedBuffer::class);
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\SharedBuffer;

$sb = new SharedBuffer(32);

// 1. viewF32 with length > ZEND_LONG_MAX / 4 or negative overflow must throw ValueError instead of empty RETURN_THROWS()
Assert::throws(static function () use ($sb): void {
    $sb->viewF32(0, (PHP_INT_MAX >> 2) + 1);
}, ValueError::class);
Assert::throws(static function () use ($sb): void {
    $sb->viewF32(0, PHP_INT_MIN >> 1);
}, ValueError::class);

// 2. writeI32 / writeF32 / writeF64 must abort immediately if conversion throws in user error handler
set_error_handler(static function (int $severity, string $message): bool {
    throw new RuntimeException($message, $severity);
});

try {
    Assert::throws(static function () use ($sb): void {
        $sb->writeI32(0, [new stdClass(), 99]);
    }, RuntimeException::class);
    Assert::same($sb->viewI32(0, 2), [0, 0]);

    Assert::throws(static function () use ($sb): void {
        $sb->writeF32(0, [new stdClass(), 2.5]);
    }, RuntimeException::class);
    Assert::same($sb->viewF32(0, 2), [0.0, 0.0]);

    Assert::throws(static function () use ($sb): void {
        $sb->writeF64(0, [new stdClass(), 3.5]);
    }, RuntimeException::class);
    Assert::same($sb->viewF64(0, 2), [0.0, 0.0]);
} finally {
    restore_error_handler();
}

echo "Done\n";
?>
--EXPECT--
Done
