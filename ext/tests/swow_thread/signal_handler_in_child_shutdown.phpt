--TEST--
swow_thread: signal handler installed inside child thread after request startup must clean last_error on shutdown
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if(!PHP_ZTS, 'ZTS only');
?>
--INI--
zend.signal_check=1
error_reporting=32767
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Thread;

$thread = Thread::runCode(<<<'PHP'
use Swow\Coroutine;
use Swow\Signal;
use Swow\SignalException;

$w = Coroutine::run(static function (): void {
    try {
        Signal::wait(Signal::USR1, 50);
    } catch (SignalException) {
    }
});
msleep(5);
$w->kill();
echo "child_ok\n";
PHP);

Assert::null($thread->wait());
echo "Done\n";
?>
--EXPECTF--
%Achild_ok
%ADone%A
