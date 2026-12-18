--TEST--
swow_thread: SharedBuffer __unserialize during write* error handler must not UAF or OOB write
--SKIPIF--
<?php
use Swow\SharedBuffer;
use Swow\SyncException;

require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(SharedBuffer::class);

?>
--FILE--
<?php
use Swow\SharedBuffer;
use Swow\SyncException;

require __DIR__ . '/../include/bootstrap.php';

$b1 = new SharedBuffer(8192);
$b2 = new SharedBuffer(1);
$s2 = $b2->__serialize();

set_error_handler(static function () use ($b1, $s2): bool {
    try {
        $b1->__unserialize($s2);
    } catch (SyncException) {
        // Expected when re-unserialize on constructed object is rejected
    }
    return true;
});

$b1->writeI32(0, [new stdClass(), 42]);
Assert::same($b1->viewI32(4, 1)[0], 42);
$b1->writeF32(0, array_merge([new stdClass()], array_fill(0, 1000, 1.5)));
restore_error_handler();

Assert::same($b1->viewF32(4, 1)[0], 1.5);
echo "Done\n";
?>
--EXPECT--
Done
