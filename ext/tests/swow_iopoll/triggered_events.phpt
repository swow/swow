--TEST--
swow_iopoll: triggered events are reported as a list
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

function eventNames(array $events): string
{
    $names = array_map(static fn(Io\Poll\Event $event): string => $event->name, $events);
    sort($names);
    return implode(',', $names);
}

[$read, $write] = createSocketPair();

$context = new Io\Poll\Context();

/* a descriptor with no event yet reports an empty list */
$readWatcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);
echo 'fresh=' . eventNames($readWatcher->getTriggeredEvents()) . "\n";

/* readable */
fwrite($write, 'x');
$watchers = $context->wait(Time\Duration::fromMilliseconds(1000));
echo 'read=' . eventNames($watchers[0]->getTriggeredEvents()) . "\n";

/* the list is stable across calls and does not leak between waits */
echo 'read_again=' . eventNames($watchers[0]->getTriggeredEvents()) . "\n";

/* writable on a separate descriptor */
[$read2, $write2] = createSocketPair();
$context2 = new Io\Poll\Context();
$context2->add(new StreamPollHandle($write2), [Io\Poll\Event::Write], null);
$watchers2 = $context2->wait(Time\Duration::fromMilliseconds(1000));
echo 'write=' . eventNames($watchers2[0]->getTriggeredEvents()) . "\n";

/* hang up is reported alongside the requested event, except on Oracle Solaris AF_UNIX */
fclose($write);
$watchers3 = $context->wait(Time\Duration::fromMilliseconds(1000));
$isOracleSolaris = PHP_OS_FAMILY === 'Solaris' && !str_contains(php_uname('v'), 'illumos');
$hangupExpected = $isOracleSolaris ? 'Read' : 'HangUp,Read';
$hangupActual = eventNames($watchers3[0]->getTriggeredEvents());
echo 'hangup=' . ($hangupActual === $hangupExpected ? 'yes' : 'no: ' . $hangupActual) . "\n";

?>
--EXPECT--
fresh=
read=Read
read_again=Read
write=Write
hangup=yes
