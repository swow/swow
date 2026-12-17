--TEST--
swow_channel_selector: push and pop on the same unbuffered channel in one select must not abort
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

$ch = new Channel(0);
Coroutine::run(static function () use ($ch): void {
    $sel = new Selector();
    try {
        $sel->push($ch, 1)->pop($ch)->commit(100);
    } catch (Throwable) {
    }
});
try {
    $ch->push(2, 50);
} catch (Throwable) {
}
waitAll();

echo "Done\n";
?>
--EXPECT--
Done
