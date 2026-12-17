--TEST--
swow_channel_selector: concurrent mutation during commit and destructor re-entrancy must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Channel;
use Swow\Coroutine;
use Swow\Selector;

use function Swow\Sync\waitAll;

$sel = new Selector();
$channels = [];
for ($i = 0; $i < 8; $i++) {
    $channels[$i] = new Channel(0);
    $sel->pop($channels[$i]);
}

Coroutine::run(static function () use ($sel): void {
    $sel->commit();
});

// Mutating selector while commit() is suspended must be rejected, not reallocate requests[]
Assert::throws(static function () use ($sel): void {
    $sel->pop(new Channel(0));
}, Throwable::class);

$channels[0]->push('ok');
waitAll();
Assert::same($sel->fetch(), 'ok');

// Destructor re-entrancy on un-fetched response
$ch = new Channel(1);
$ch->push(new class($sel) {
    public function __construct(private Selector $s)
    {
    }

    public function __destruct()
    {
        try {
            $this->s->fetch();
        } catch (Error) {
        }
    }
});
$sel->pop($ch)->commit();
$ch->push('next');
$sel->pop($ch)->commit();
Assert::same($sel->fetch(), 'next');

echo "Done\n";
?>
--EXPECT--
Done
