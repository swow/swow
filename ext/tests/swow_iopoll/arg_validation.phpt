--TEST--
swow_iopoll: argument validation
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
$context = new Io\Poll\Context();
$handle = new StreamPollHandle($read);
$watcher = $context->add($handle, [Io\Poll\Event::Read], null);

attempt('add_not_handle', static fn() => $context->add(new stdClass(), [Io\Poll\Event::Read]));
attempt('add_not_event', static fn() => $context->add(new StreamPollHandle($write), ['read']));
/* these run before the handle is registered by the successful add above */
attempt('add_no_request', static fn() => $context->add(new StreamPollHandle($write), [Io\Poll\Event::Error]));
attempt('add_edge', static fn() => $context->add(new StreamPollHandle($write), [Io\Poll\Event::Read, Io\Poll\Event::EdgeTriggered]));
attempt('add_twice', static fn() => $context->add($handle, [Io\Poll\Event::Write]));
attempt('wait_not_duration', static fn() => $context->wait('100ms'));
attempt('wait_zero_max', static fn() => $context->wait(Time\Duration::fromMilliseconds(1), 0));
attempt('has_triggered_not_event', static fn() => $watcher->hasTriggered('read'));
attempt('modify_not_event', static fn() => $watcher->modify(['read']));
attempt('modify_edge', static fn() => $watcher->modify([Io\Poll\Event::Read, Io\Poll\Event::EdgeTriggered]));

/* a closed stream can not become a handle */
$closed = fopen('php://memory', 'rb');
fclose($closed);
attempt('handle_closed', static fn() => new StreamPollHandle($closed));

/* an inactive watcher rejects further changes */
$watcher->remove();
attempt('modify_inactive', static fn() => $watcher->modifyEvents([Io\Poll\Event::Read]));
attempt('modify_data_inactive', static fn() => $watcher->modifyData('x'));
attempt('remove_inactive', static fn() => $watcher->remove());

?>
--EXPECT--
add_not_handle=TypeError
add_not_event=TypeError
add_no_request=Io\Poll\FailedHandleAddException
add_edge=Io\Poll\FailedHandleAddException
add_twice=Io\Poll\HandleAlreadyWatchedException
wait_not_duration=TypeError
wait_zero_max=ValueError
has_triggered_not_event=TypeError
modify_not_event=TypeError
modify_edge=Io\Poll\FailedWatcherModificationException
handle_closed=TypeError
modify_inactive=Io\Poll\InactiveWatcherException
modify_data_inactive=Io\Poll\InactiveWatcherException
remove_inactive=Io\Poll\InactiveWatcherException
