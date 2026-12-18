--TEST--
swow_thread: __unserialize during pending coroutine wait on Thannel/Mutex/Semaphore must not UAF
--SKIPIF--
<?php
use Swow\Coroutine;
use Swow\Mutex;
use Swow\Semaphore;
use Swow\Thannel;

require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(Thannel::class);
skip_if_class_not_exist(Mutex::class);
skip_if_class_not_exist(Semaphore::class);

?>
--FILE--
<?php
use Swow\Coroutine;
use Swow\Mutex;
use Swow\Semaphore;
use Swow\Thannel;

require __DIR__ . '/../include/bootstrap.php';

use function Swow\Sync\waitAll;

// Thannel
$t1 = new Thannel(1);
$t2 = new Thannel(1);
$s2 = $t2->__serialize();
Coroutine::run(static function () use ($t1): void {
    Assert::same($t1->pop(), 'x');
});
Assert::throws(static function () use ($t1, $s2): void {
    $t1->__unserialize($s2);
}, Throwable::class);
$t1->push('x');
waitAll();

// Mutex
$m1 = new Mutex();
$m2 = new Mutex();
$ms2 = $m2->__serialize();
$m1->lock();
Coroutine::run(static function () use ($m1): void {
    $m1->lock();
    $m1->unlock();
});
Assert::throws(static function () use ($m1, $ms2): void {
    $m1->__unserialize($ms2);
}, Throwable::class);
$m1->unlock();
waitAll();

// Semaphore
$sem1 = new Semaphore(0);
$sem2 = new Semaphore(0);
$ss2 = $sem2->__serialize();
Coroutine::run(static function () use ($sem1): void {
    $sem1->acquire();
});
Assert::throws(static function () use ($sem1, $ss2): void {
    $sem1->__unserialize($ss2);
}, Throwable::class);
$sem1->release(1);
waitAll();

echo "Done\n";
?>
--EXPECT--
Done
