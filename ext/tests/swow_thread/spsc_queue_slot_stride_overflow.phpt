--TEST--
swow_thread: SpscQueue slot_size near UINT32_MAX must not wrap slot_stride to zero
--SKIPIF--
<?php
use Swow\SpscQueue;
use Swow\SpscQueueException;

require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(SpscQueue::class);

?>
--FILE--
<?php
use Swow\SpscQueue;
use Swow\SpscQueueException;

require __DIR__ . '/../include/bootstrap.php';

Assert::throws(static function (): void {
    new SpscQueue(2, 0xFFFFFFF7);
}, SpscQueueException::class);

echo "Done\n";
?>
--EXPECT--
Done
