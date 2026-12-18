--TEST--
swow_thread: Thannel and SpscQueue must unwrap self-referential arrays on pop and propagate __unserialize exceptions
--SKIPIF--
<?php
if (!PHP_ZTS) {
    exit('skip ZTS only');
}
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\SpscQueue;
use Swow\Thannel;

class ThrowingUnserializePayload
{
    public function __serialize(): array
    {
        return ['k' => 'v'];
    }

    public function __unserialize(array $data): void
    {
        throw new RuntimeException('payload unserialize boom');
    }
}

// 1. Self-referential array pushed via pushMany([&$selfRef]) serializes top-level R:1; and must be unwrapped on pop()
$selfRef = ['head'];
$selfRef[] = &$selfRef;

$thannel = new Thannel(2);
$thannel->pushMany([&$selfRef]);
$poppedThannel = $thannel->pop();
Assert::same($poppedThannel[0], 'head');
Assert::same($poppedThannel[1][0], 'head');

$spsc = new SpscQueue(2, 256);
$spsc->pushMany([&$selfRef]);
$poppedSpsc = $spsc->pop();
Assert::same($poppedSpsc[0], 'head');
Assert::same($poppedSpsc[1][0], 'head');

// 2. Exception thrown in __unserialize during Thannel::pop() must clean return_value and propagate
$thannel->push(new ThrowingUnserializePayload());
Assert::throws(static function () use ($thannel): void {
    $thannel->pop();
}, RuntimeException::class, expectMessage: 'payload unserialize boom');

echo "Done\n";
?>
--EXPECT--
Done
