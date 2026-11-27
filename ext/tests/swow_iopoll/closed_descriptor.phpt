--TEST--
swow_iopoll: a watched descriptor closed behind the context is retired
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
$watcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

/* the stream goes away while the context still watches its descriptor, so the
 * watcher retires instead of polling a number another stream may take over */
fclose($read);

$watchers = $context->wait(Time\Duration::fromMilliseconds(200));
echo 'events=' . count($watchers) . "\n";
echo 'active=' . ($watcher->isActive() ? 'yes' : 'no') . "\n";

/* removing an already retired watcher is refused, as in the core */
try {
    $watcher->remove();
    echo "remove=accepted\n";
} catch (Io\Poll\InactiveWatcherException $e) {
    echo "remove=refused\n";
}

/* the descriptor number may be reused by another stream, which must be watchable */
[$again, $again_peer] = createSocketPair();
$context->add(new StreamPollHandle($again), [Io\Poll\Event::Read], 'again');
fwrite($again_peer, 'z');
$watchers = $context->wait(Time\Duration::fromMilliseconds(300));
echo 'again_events=' . count($watchers) . "\n";
echo 'again_data=' . $watchers[0]->getData() . "\n";

?>
--EXPECT--
events=0
active=no
remove=refused
again_events=1
again_data=again
