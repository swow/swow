--TEST--
swow_iopoll: hangup and read hangup events
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
skip_if(!function_exists('stream_socket_pair'), 'stream_socket_pair is not available');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* Report the triggered events of a watcher on the reading end after the peer
 * closes all or part of its side */
function triggered(array $events, callable $closePeer): string
{
    [$read, $write] = createSocketPair();
    $context = new Io\Poll\Context();
    $context->add(new StreamPollHandle($read), $events, 'reader');
    $closePeer($write);
    $reported = $context->wait(Time\Duration::fromMilliseconds(200), 4);
    $names = [];
    foreach ($reported as $watcher) {
        foreach ($watcher->getTriggeredEvents() as $case) {
            $names[] = $case->name;
        }
    }
    sort($names);
    fclose($read);
    return implode('|', $names);
}

/* A caller that did not ask for ReadHangUp never sees it */
echo 'read_only_full=' . triggered(
    [Io\Poll\Event::Read],
    static fn($peer) => fclose($peer)) . "\n";

/* ReadHangUp has to be requested. The loop reports a half close and a full
 * close as the same disconnect, so the half close also carries HangUp */
echo 'read_hangup_full=' . triggered(
    [Io\Poll\Event::Read, Io\Poll\Event::ReadHangUp],
    static fn($peer) => fclose($peer)) . "\n";
echo 'read_hangup_half=' . triggered(
    [Io\Poll\Event::Read, Io\Poll\Event::ReadHangUp],
    static fn($peer) => stream_socket_shutdown($peer, STREAM_SHUT_WR)) . "\n";

/* Report the triggered events of a watcher on the sending end after the peer
 * closes all or part of its side */
function triggered_write(array $events, callable $closePeer): string
{
    [$read, $write] = createSocketPair();
    $context = new Io\Poll\Context();
    $context->add(new StreamPollHandle($write), $events, 'writer');
    $closePeer($read);
    $reported = $context->wait(Time\Duration::fromMilliseconds(200), 4);
    $names = [];
    foreach ($reported as $watcher) {
        foreach ($watcher->getTriggeredEvents() as $case) {
            $names[] = $case->name;
        }
    }
    sort($names);
    fclose($write);
    return implode('|', $names);
}

/* The write direction only reports HangUp where the loop backend can see the
 * peer close on that filter. epoll delivers it for the descriptor regardless of
 * the requested direction, kqueue reports EV_EOF only on its read filter, and
 * the select() the loop uses on Windows carries no such state. FIXME: libcat
 * could watch the read filter of a write watcher to recover it */
$write_expected = PHP_OS_FAMILY === 'Linux' ? ['HangUp', 'Write'] : ['Write'];
$write_actual = explode('|', triggered_write(
    [Io\Poll\Event::Write],
    static fn($peer) => fclose($peer)));
echo 'write_matches=' . ($write_actual === $write_expected ? 'yes' : 'no: ' . implode('|', $write_actual))
    . "\n";

?>
--EXPECT--
read_only_full=HangUp|Read
read_hangup_full=HangUp|Read|ReadHangUp
read_hangup_half=HangUp|Read|ReadHangUp
write_matches=yes
