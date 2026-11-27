--TEST--
swow_iopoll: timeout and zero timeout
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

[$read, $write] = createSocketPair();

$context = new Io\Poll\Context();
$context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

/* a timeout returns an empty list */
$start = microtime(true);
$watchers = $context->wait(Time\Duration::fromMilliseconds(80));
$elapsed = (microtime(true) - $start) * 1000;
echo 'timeout_events=' . count($watchers) . "\n";
echo 'timeout_waited=' . ($elapsed >= 70 && $elapsed < 400 ? 'yes' : 'no') . "\n";

/* a zero timeout returns without sleeping */
$start = microtime(true);
$watchers = $context->wait(Time\Duration::fromNanoseconds(0));
$elapsed = (microtime(true) - $start) * 1000;
echo 'zero_events=' . count($watchers) . "\n";
echo 'zero_fast=' . ($elapsed < 200 ? 'yes' : 'no') . "\n";

/* with data pending, a zero timeout reports it */
fwrite($write, 'x');
echo 'pending_zero=' . count($context->wait(Time\Duration::fromNanoseconds(0))) . "\n";

?>
--EXPECT--
timeout_events=0
timeout_waited=yes
zero_events=0
zero_fast=yes
pending_zero=1
