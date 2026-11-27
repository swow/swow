--TEST--
swow_iopoll: killing a waiting coroutine leaves the context usable
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

[$read, $write] = createSocketPair();

$context = new Io\Poll\Context();
$context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], null);

$victim = Coroutine::run(static function () use ($context): void {
    $context->wait(Time\Duration::fromMilliseconds(5000));
});

Coroutine::run(static function () use ($victim): void {
    msleep(30);
    $victim->kill();
    echo 'killed=' . ($victim->isAlive() ? 'no' : 'yes') . "\n";
});

msleep(100);

/* the context must still work after the waiting coroutine is gone */
$after = null;
Coroutine::run(static function () use ($context, &$after): void {
    $after = count($context->wait(Time\Duration::fromMilliseconds(50)));
});
msleep(150);
echo 'alive_wait_after_kill=' . ($after === 0 ? 'yes' : 'no') . "\n";

/* and it must still report a ready descriptor */
fwrite($write, 'x');
$watchers = $context->wait(Time\Duration::fromMilliseconds(500));
echo 'after_kill_events=' . count($watchers) . "\n";

?>
--EXPECT--
killed=yes
alive_wait_after_kill=yes
after_kill_events=1
