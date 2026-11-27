--TEST--
swow_iopoll: base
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
$handle = new StreamPollHandle($read);
$watcher = $context->add($handle, [Io\Poll\Event::Read], 'payload');

$backend = $context->getBackend();
echo 'backend_resolved=' . ($backend !== Io\Poll\Backend::Auto ? 'yes' : 'no') . "\n";
echo 'backend_available=' .
    (in_array($backend, Io\Poll\Backend::getAvailableBackends(), true) ? 'yes' : 'no') . "\n";
echo 'watcher_active=' . ($watcher->isActive() ? 'yes' : 'no') . "\n";
echo 'data=' . $watcher->getData() . "\n";
echo 'handle_match=' . ($watcher->getHandle() === $handle ? 'yes' : 'no') . "\n";
echo 'watched_count=' . count($watcher->getWatchedEvents()) . "\n";

/* nothing ready yet */
echo 'idle_events=' . count($context->wait(Time\Duration::fromMilliseconds(10))) . "\n";

/* make it readable */
fwrite($write, 'x');
$watchers = $context->wait(Time\Duration::fromMilliseconds(1000));
echo 'ready_events=' . count($watchers) . "\n";
echo 'same_watcher=' . ($watchers[0] === $watcher ? 'yes' : 'no') . "\n";
echo 'triggered_read=' . ($watchers[0]->hasTriggered(Io\Poll\Event::Read) ? 'yes' : 'no') . "\n";

$watcher->remove();
echo 'removed_active=' . ($watcher->isActive() ? 'yes' : 'no') . "\n";

?>
--EXPECT--
backend_resolved=yes
backend_available=yes
watcher_active=yes
data=payload
handle_match=yes
watched_count=1
idle_events=0
ready_events=1
same_watcher=yes
triggered_read=yes
removed_active=no
