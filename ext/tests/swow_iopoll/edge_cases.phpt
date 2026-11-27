--TEST--
swow_iopoll: edge cases of the arguments and the handle
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

function attempt(string $label, callable $action): void
{
    try {
        $action();
        echo $label . '=none' . "\n";
    } catch (Throwable $e) {
        echo $label . '=' . $e::class . "\n";
    }
}

[$read, $write] = createSocketPair();

/* context construction only accepts a Backend */
attempt('context_not_backend', static fn() => new Io\Poll\Context(new stdClass()));

$context = new Io\Poll\Context();
$watcher = $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

/* wait() only accepts a Duration or null */
attempt('wait_object', static fn() => $context->wait(new stdClass()));

/* hasTriggered() only accepts an Event */
attempt('has_triggered_object', static fn() => $watcher->hasTriggered(new stdClass()));

/* modifyEvents() validates its own arguments */
attempt('modify_events_not_event', static fn() => $watcher->modifyEvents(['read']));
attempt('modify_events_edge', static fn() => $watcher->modifyEvents([Io\Poll\Event::Read, Io\Poll\Event::EdgeTriggered]));

/* a closed stream reaches isValid() and add() */
[$read2] = createSocketPair();
$stale = new StreamPollHandle($read2);
echo 'stale_valid_before=' . ($stale->isValid() ? 'yes' : 'no') . "\n";
fclose($read2);
echo 'stale_valid_after=' . ($stale->isValid() ? 'yes' : 'no') . "\n";
attempt('add_stale', static fn() => $context->add($stale, [Io\Poll\Event::Read]));

/* an open stream without a descriptor builds a handle, the failure comes from
 * add(), which is where the core reports it as well */
$memory = fopen('php://memory', 'rb');
attempt('handle_no_descriptor', static function () use ($memory): void {
    $handle = new StreamPollHandle($memory);
    (new Io\Poll\Context())->add($handle, [Io\Poll\Event::Read]);
});

/* a negative duration is rejected without waiting */
$negative = Time\Duration::fromSeconds(1)->negate();
attempt('wait_negative', static fn() => $context->wait($negative));

/* a duration beyond the millisecond range is clamped, not overflowed.
 * A ready descriptor returns at once, which proves the value was accepted */
[$readyRead, $readyWrite] = createSocketPair();
$readyContext = new Io\Poll\Context();
$readyContext->add(new StreamPollHandle($readyRead), [Io\Poll\Event::Read], null);
fwrite($readyWrite, 'x');
$huge = Time\Duration::fromSeconds(9_000_000_000);
attempt('wait_huge_ready', static fn() => count($readyContext->wait($huge)) === 1 ? null : throw new RuntimeException('no event'));

?>
--EXPECTF--
context_not_backend=TypeError
wait_object=TypeError
has_triggered_object=TypeError
modify_events_not_event=TypeError
modify_events_edge=Io\Poll\FailedWatcherModificationException
stale_valid_before=yes
stale_valid_after=no
add_stale=Io\Poll\InvalidHandleException

Warning: Io\Poll\Context::add(): Cannot represent a stream of type MEMORY as a %s descriptor in %s on line %d
handle_no_descriptor=Io\Poll\InvalidHandleException
wait_negative=ValueError
wait_huge_ready=none
