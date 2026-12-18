--TEST--
swow_thread: child thread startup and shutdown must not clobber parent process signal handlers
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if(!PHP_ZTS, 'ZTS only');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;
use Swow\Signal;
use Swow\Thread;

$received = false;
$waiter = Coroutine::run(static function () use (&$received): void {
    Signal::wait(Signal::USR1, 3000);
    $received = true;
});

$child = Thread::runCode(<<<'PHP'
    $x = 1 + 1;
    PHP);
Assert::null($child->wait());

Signal::kill(getmypid(), Signal::USR1);
$deadline = microtime(true) + 1.0;
while ($waiter->isAlive() && microtime(true) < $deadline) {
    msleep(5);
}
Assert::true($received);
Assert::false($waiter->isAlive());

echo "Done\n";
?>
--EXPECT--
Done
