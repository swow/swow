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
echo 'active_before_wait=' . ($watcher->isActive() ? 'yes' : 'no') . "\n";

$watchers = $context->wait(Time\Duration::fromMilliseconds(200));
echo 'events=' . count($watchers) . "\n";
echo 'active=' . ($watcher->isActive() ? 'yes' : 'no') . "\n";

/* closing the stream already deactivated the watcher, so remove() stays idempotent */
try {
    $watcher->remove();
    $watcher->remove();
    echo "remove=accepted\n";
} catch (Io\Poll\InactiveWatcherException $e) {
    echo "remove=refused\n";
}

try {
    $watcher->modifyEvents([Io\Poll\Event::Write]);
    echo "modify=accepted\n";
} catch (Io\Poll\InactiveWatcherException $e) {
    echo "modify=refused\n";
}

/* the descriptor number may be reused by another stream, which must be watchable */
[$again, $again_peer] = createSocketPair();
$context->add(new StreamPollHandle($again), [Io\Poll\Event::Read], 'again');
fwrite($again_peer, 'z');
$watchers = $context->wait(Time\Duration::fromMilliseconds(300));
echo 'again_events=' . count($watchers) . "\n";
echo 'again_data=' . $watchers[0]->getData() . "\n";

/* retiring a closed descriptor whose Watcher was never retained by the caller
 * must not write to the Watcher after dropping its sole table reference */
$ctx2 = new Io\Poll\Context();
[$unsaved1, $unsaved1_peer] = createSocketPair();
$ctx2->add(new StreamPollHandle($unsaved1), [Io\Poll\Event::Read], new stdClass());
fclose($unsaved1);
fclose($unsaved1_peer);
$watchers = $ctx2->wait(Time\Duration::fromMilliseconds(10));
echo 'unsaved_wait_events=' . count($watchers) . "\n";

[$unsaved2, $unsaved2_peer] = createSocketPair();
$ctx2->add(new StreamPollHandle($unsaved2), [Io\Poll\Event::Read], new stdClass());
fclose($unsaved2);
fclose($unsaved2_peer);
[$reused, $reused_peer] = createSocketPair();
$ctx2->add(new StreamPollHandle($reused), [Io\Poll\Event::Read], 'reused');
fwrite($reused_peer, 'r');
$watchers = $ctx2->wait(Time\Duration::fromMilliseconds(200));
echo 'unsaved_replace_data=' . $watchers[0]->getData() . "\n";
fclose($reused);
fclose($reused_peer);

[$unsaved3, $unsaved3_peer] = createSocketPair();
$ctx2->add(new StreamPollHandle($unsaved3), [Io\Poll\Event::Read], new class {
    public function __destruct()
    {
        throw new RuntimeException('retire dtor boom');
    }
});
fclose($unsaved3);
fclose($unsaved3_peer);
try {
    $ctx2->wait(Time\Duration::fromMilliseconds(10));
    echo "unsaved_dtor_throw=missed\n";
} catch (RuntimeException $e) {
    echo 'unsaved_dtor_throw=' . $e->getMessage() . "\n";
}
echo 'unsaved_after_throw_events=' . count($ctx2->wait(Time\Duration::fromMilliseconds(10))) . "\n";

/* persistent streams (pfsockopen) must also be accepted by StreamPollHandle */
$server = stream_socket_server('tcp://127.0.0.1:0', $errno, $errstr);
$addr = stream_socket_get_name($server, false);
$pstream = pfsockopen('tcp://' . $addr, -1, $errno, $errstr, 1);
$pctx = new Io\Poll\Context();
$pwatcher = $pctx->add(new StreamPollHandle($pstream), [Io\Poll\Event::Write], 'pstream');
$pwatchers = $pctx->wait(Time\Duration::fromMilliseconds(200));
echo 'pstream_events=' . count($pwatchers) . "\n";
fclose($pstream);
fclose($server);

?>
--EXPECT--
active_before_wait=no
events=0
active=no
remove=accepted
modify=refused
again_events=1
again_data=again
unsaved_wait_events=0
unsaved_replace_data=reused
unsaved_dtor_throw=retire dtor boom
unsaved_after_throw_events=0
pstream_events=1
