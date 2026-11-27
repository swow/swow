--TEST--
swow_iopoll: the context and its watchers are released together
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* the watcher must not keep the context alive, or the pair leaks as a cycle */
[$read, $write] = createSocketPair();
$context = new Io\Poll\Context();
$watcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);
$contextRef = WeakReference::create($context);
$watcherRef = WeakReference::create($watcher);
unset($context, $watcher);
echo 'released_without_gc=' . ($contextRef->get() === null && $watcherRef->get() === null ? 'yes' : 'no') . "\n";

/* a watcher outlives its context: the context release retires it */
[$read2] = createSocketPair();
$context2 = new Io\Poll\Context();
$watcher2 = $context2->add(new StreamPollHandle($read2), [Io\Poll\Event::Read], null);
unset($context2);
echo 'retired=' . ($watcher2->isActive() ? 'no' : 'yes') . "\n";

try {
    $watcher2->remove();
    echo "remove=accepted\n";
} catch (Io\Poll\InactiveWatcherException $e) {
    echo "remove=refused\n";
}

?>
--EXPECT--
released_without_gc=yes
retired=yes
remove=refused
