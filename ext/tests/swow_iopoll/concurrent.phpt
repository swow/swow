--TEST--
swow_iopoll: concurrent waits on one context
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

[$read, $write] = createSocketPair();

$context = new Io\Poll\Context();
$context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

/* the first waiter holds the context for 150 ms while nothing is ready */
$first = null;
Coroutine::run(static function () use ($context, &$first): void {
    $start = microtime(true);
    $first = [count($context->wait(Time\Duration::fromMilliseconds(150))),
        (microtime(true) - $start) * 1000];
});

/* the second asks for 30 ms. Its timeout counts from its own call, so it
 * returns an empty list at about 30 ms instead of waiting for the first. */
msleep(10);
$second = null;
Coroutine::run(static function () use ($context, &$second): void {
    $start = microtime(true);
    $second = [count($context->wait(Time\Duration::fromMilliseconds(30))),
        (microtime(true) - $start) * 1000];
});

msleep(300);

echo 'first_events=' . $first[0] . "\n";
echo 'second_events=' . $second[0] . "\n";
echo 'second_timed_out_early=' . ($second[1] < 100 ? 'yes' : 'no') . "\n";

/* once the context is free again, a wait reports a ready descriptor */
fwrite($write, 'x');
echo 'later_events=' . count($context->wait(Time\Duration::fromMilliseconds(500))) . "\n";

?>
--EXPECT--
first_events=0
second_events=0
second_timed_out_early=yes
later_events=1
