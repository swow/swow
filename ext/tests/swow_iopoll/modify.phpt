--TEST--
swow_iopoll: changing events and data through modify()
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
$watcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], 'first');

/* modify() replaces the events and the data in one call */
$watcher->modify([Io\Poll\Event::Write], 'second');
echo 'data=' . $watcher->getData() . "\n";
$names = array_map(static fn(Io\Poll\Event $e): string => $e->name, $watcher->getWatchedEvents());
sort($names);
echo 'watched=' . implode(',', $names) . "\n";

/* a writable descriptor is reported now */
$watchers = $context->wait(Time\Duration::fromMilliseconds(1000));
echo 'write_events=' . count($watchers) . "\n";
echo 'is_write=' . ($watchers[0]->hasTriggered(Io\Poll\Event::Write) ? 'yes' : 'no') . "\n";
echo 'is_read=' . ($watchers[0]->hasTriggered(Io\Poll\Event::Read) ? 'yes' : 'no') . "\n";

/* modify() without data keeps the current data */
$watcher->modify([Io\Poll\Event::Read]);
echo 'kept_data=' . $watcher->getData() . "\n";

/* modifyData() replaces only the data */
$watcher->modifyData('third');
echo 'modify_data=' . $watcher->getData() . "\n";

?>
--EXPECT--
data=second
watched=Write
write_events=1
is_write=yes
is_read=no
kept_data=second
modify_data=third
