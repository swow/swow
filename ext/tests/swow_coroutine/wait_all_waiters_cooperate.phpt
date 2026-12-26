--TEST--
swow_coroutine: waitAll() waiters that depend on each other after the wake must not deadlock
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Channel;
use Swow\Coroutine;

use function Swow\Sync\waitAll;

$channel = new Channel();
$received = null;
/* this one wakes first and needs the next waiter to be awake as well,
 * the timeout only turns a deadlock into a failure */
Coroutine::run(static function () use ($channel, &$received): void {
    waitAll();
    $received = $channel->pop(10 * 1000);
});
Coroutine::run(static function () use ($channel): void {
    waitAll();
    $channel->push('data', 10 * 1000);
});
Coroutine::run(static function (): void {
    msleep(5);
});

waitAll();
Assert::same($received, 'data');
echo "Done\n";
?>
--EXPECT--
Done
