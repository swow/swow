--TEST--
swow_iopoll: wait suspends the coroutine instead of the thread
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

/* another coroutine must make progress while this one waits */
$ticks = 0;
Coroutine::run(static function () use (&$ticks): void {
    for ($i = 0; $i < 5; $i++) {
        msleep(20);
        $ticks++;
    }
});

[$read, $write] = createSocketPair();
$context = new Io\Poll\Context();
$context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

$start = microtime(true);
$watchers = $context->wait(Time\Duration::fromMilliseconds(150));
$elapsed = (microtime(true) - $start) * 1000;

echo 'events=' . count($watchers) . "\n";
echo 'progressed=' . ($ticks >= 4 ? 'yes' : 'no') . "\n";
echo 'waited=' . ($elapsed >= 140 && $elapsed < 400 ? 'yes' : 'no') . "\n";

?>
--EXPECT--
events=0
progressed=yes
waited=yes
