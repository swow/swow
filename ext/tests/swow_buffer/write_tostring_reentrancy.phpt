--TEST--
swow_buffer: append/write re-entrancy via __toString must re-check length and lock
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;

$buf = new Buffer(1024);
$buf->write(0, str_repeat('A', 512));

$closer = new class($buf) implements Stringable {
    public function __construct(private Buffer $b)
    {
    }

    public function __toString(): string
    {
        $this->b->clear();
        return 'X';
    }
};

$buf->append($closer);
Assert::same($buf->toString(), 'X');

$buf2 = new Buffer(64);
$locker = new class($buf2) implements Stringable {
    public function __construct(private Buffer $b)
    {
    }

    public function __toString(): string
    {
        $this->b->lock();
        return str_repeat('Z', 64);
    }
};

Assert::throws(static function () use ($buf2, $locker): void {
    $buf2->write(0, $locker);
}, Error::class);
$buf2->unlock();

echo "Done\n";
?>
--EXPECT--
Done
