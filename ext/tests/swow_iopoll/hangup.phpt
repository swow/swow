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

/* A caller that did not ask for ReadHangUp never sees it. Oracle Solaris
 * AF_UNIX stream sockets report peer close as POLLIN without POLLHUP */
$isIllumos = PHP_OS_FAMILY === 'Solaris' && str_contains(php_uname('v'), 'illumos');
$isOracleSolaris = PHP_OS_FAMILY === 'Solaris' && !$isIllumos;
$read_only_expected = $isOracleSolaris ? 'Read' : 'HangUp|Read';
$read_only_actual = triggered(
    [Io\Poll\Event::Read],
    static fn($peer) => fclose($peer));
echo 'read_only_full=' . ($read_only_actual === $read_only_expected ? 'yes' : 'no: ' . $read_only_actual) . "\n";

/* ReadHangUp has to be requested. The loop reports a half close and a full
 * close as the same disconnect, so the half close also carries HangUp */
$read_hangup_expected = $isOracleSolaris ? 'Read' : 'HangUp|Read|ReadHangUp';
$read_hangup_full = triggered(
    [Io\Poll\Event::Read, Io\Poll\Event::ReadHangUp],
    static fn($peer) => fclose($peer));
echo 'read_hangup_full=' . ($read_hangup_full === $read_hangup_expected ? 'yes' : 'no: ' . $read_hangup_full) . "\n";
$read_hangup_half = triggered(
    [Io\Poll\Event::Read, Io\Poll\Event::ReadHangUp],
    static fn($peer) => stream_socket_shutdown($peer, STREAM_SHUT_WR));
echo 'read_hangup_half=' . ($read_hangup_half === $read_hangup_expected ? 'yes' : 'no: ' . $read_hangup_half) . "\n";

/* Report the triggered events of a watcher on the sending end after the peer
 * closes all or part of its side */
function triggered_write(array $events, callable $closePeer, bool $writeFirst = false): string
{
    [$read, $write] = createSocketPair();
    $context = new Io\Poll\Context();
    $context->add(new StreamPollHandle($write), $events, 'writer');
    if ($writeFirst) {
        fwrite($write, 'x');
    }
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

/* A normal peer close: epoll and the Windows AFD poll both report the disconnect
 * on the write filter, so the watcher sees HangUp. kqueue reports EV_EOF only on
 * its read filter, so macOS and the BSDs never see it. FIXME: libcat could watch
 * the read filter of a write watcher to recover it there */
$write_expected = ($isIllumos || in_array(PHP_OS_FAMILY, ['Linux', 'Windows'], true))
    ? ['HangUp', 'Write']
    : ['Write'];
$write_actual = explode('|', triggered_write(
    [Io\Poll\Event::Write],
    static fn($peer) => fclose($peer)));
echo 'write_matches=' . ($write_actual === $write_expected ? 'yes' : 'no: ' . implode('|', $write_actual))
    . "\n";

/* A close over unread data makes the peer send RST instead of FIN, and the
 * disconnect is lost on every platform. epoll reports EPOLLERR, which
 * cat_poll_callback() turns into POLLERR alone, so the watcher sees Error.
 * kqueue adds POLLERR only for EV_ERROR, and a reset sets neither EV_EOF nor
 * EV_ERROR on its write filter, so the watcher sees Write. The Windows AFD poll
 * reports neither the disconnect nor an error either, which leaves Write. Both
 * of those cannot tell this close from an ordinary writable socket */
$reset_expected = $isIllumos
    ? ['HangUp', 'Write']
    : ((new Io\Poll\Context())->getBackend() === Io\Poll\Backend::Epoll ? ['Error'] : ['Write']);
$reset_actual = explode('|', triggered_write(
    [Io\Poll\Event::Write],
    static fn($peer) => fclose($peer),
    true));
echo 'write_over_unread_data=' . ($reset_actual === $reset_expected ? 'yes' : 'no: ' . implode('|', $reset_actual))
    . "\n";

?>
--EXPECT--
read_only_full=yes
read_hangup_full=yes
read_hangup_half=yes
write_matches=yes
write_over_unread_data=yes
