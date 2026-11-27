--TEST--
swow_iopoll: a wait follows changes made by another coroutine
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

function keep(): array
{
    return createSocketPair();
}

/* a watcher added during a wait wakes it and is polled */
[$a, $apeer] = keep();
[$c, $cpeer] = keep();
$context = new Io\Poll\Context();
$context->add(new StreamPollHandle($a), [Io\Poll\Event::Read], 'first');
Swow\Coroutine::run(static function () use ($context): void {
    $start = microtime(true);
    $events = $context->wait(Time\Duration::fromMilliseconds(400));
    printf("added: %d event, data=%s, under 200ms: %s\n",
        count($events),
        var_export($events[0]->getData(), true),
        microtime(true) - $start < 0.2 ? 'yes' : 'no');
});
Swow\Coroutine::run(static function () use ($context, $c, $cpeer): void {
    msleep(50);
    $context->add(new StreamPollHandle($c), [Io\Poll\Event::Read], 'late');
    msleep(50);
    fwrite($cpeer, 'x');
});
msleep(300);

/* the timeout still counts from the call across the re-polls */
[$b, $bpeer] = keep();
$context2 = new Io\Poll\Context();
$context2->add(new StreamPollHandle($b), [Io\Poll\Event::Read], null);
$haze = [];
Swow\Coroutine::run(static function () use ($context2): void {
    $start = microtime(true);
    $context2->wait(Time\Duration::fromMilliseconds(300));
    $elapsed = (microtime(true) - $start) * 1000;
    printf("timeout: about 300ms: %s\n", $elapsed >= 280 && $elapsed < 500 ? 'yes' : 'no');
});
Swow\Coroutine::run(static function () use ($context2, &$haze): void {
    for ($i = 0; $i < 5; $i++) {
        msleep(40);
        $pair = keep();
        $context2->add(new StreamPollHandle($pair[0]), [Io\Poll\Event::Read], null);
        $haze[] = $pair;
    }
});
msleep(700);

/* removing the only watcher wakes the wait, which then times out */
[$d, $dpeer] = keep();
$context3 = new Io\Poll\Context();
$watcher = $context3->add(new StreamPollHandle($d), [Io\Poll\Event::Read], null);
Swow\Coroutine::run(static function () use ($context3): void {
    $events = $context3->wait(Time\Duration::fromMilliseconds(200));
    printf("removed: %d events\n", count($events));
});
Swow\Coroutine::run(static function () use ($watcher): void {
    msleep(50);
    $watcher->remove();
});
msleep(400);

?>
--EXPECT--
added: 1 event, data='late', under 200ms: yes
timeout: about 300ms: yes
removed: 0 events
