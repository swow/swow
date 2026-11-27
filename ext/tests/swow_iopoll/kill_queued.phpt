--TEST--
swow_iopoll: killing a queued waiter does not spin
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
$context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

/* A owns the context, B queues behind it, C kills B while it waits */
$holder = Swow\Coroutine::run(static function () use ($context): void {
    try {
        $context->wait(Time\Duration::fromMilliseconds(600));
    } catch (Throwable $e) {
        echo 'holder threw ' . $e::class . "\n";
        return;
    }
    echo "holder returned\n";
});
$queued = Swow\Coroutine::run(static function () use ($context): void {
    try {
        $context->wait(Time\Duration::fromMilliseconds(2000));
    } catch (Throwable $e) {
        echo 'queued threw ' . $e::class . "\n";
        return;
    }
    echo "queued returned\n";
});
Swow\Coroutine::run(static function () use ($queued): void {
    msleep(100);
    echo "killing\n";
    $queued->kill();
    echo "killed\n";
});

$start = microtime(true);
msleep(900);
printf("elapsed under 2s: %s\n", microtime(true) - $start < 2 ? 'yes' : 'no');

?>
--EXPECT--
killing
killed
holder returned
elapsed under 2s: yes
