--TEST--
swow_iopoll: a data cycle through the watcher is collectable
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* watcher -> data -> context -> watcher, a cycle the collector must see */
[$read] = createSocketPair();
$context = new Io\Poll\Context();
$watcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);
$watcher->modifyData($context);

$contextRef = WeakReference::create($context);
$watcherRef = WeakReference::create($watcher);
unset($context, $watcher);

gc_collect_cycles();
echo 'context=' . ($contextRef->get() === null ? 'freed' : 'leaked') . "\n";
echo 'watcher=' . ($watcherRef->get() === null ? 'freed' : 'leaked') . "\n";

?>
--EXPECT--
context=freed
watcher=freed
