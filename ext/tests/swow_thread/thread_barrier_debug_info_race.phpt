--TEST--
swow_thread: ThreadBarrier __debugInfo concurrent with wait must not data-race
--SKIPIF--
<?php
use Swow\Sync\ThreadBarrier;
use Swow\Thread;

if (!PHP_ZTS) {
    exit('skip ZTS only');
}
require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist(ThreadBarrier::class);

?>
--INI--
swow.closure_serializer=1
--FILE--
<?php
use Swow\Sync\ThreadBarrier;
use Swow\Thread;

require __DIR__ . '/../include/bootstrap.php';

$barrier = new ThreadBarrier(2);
$t = Thread::run(static function (ThreadBarrier $b): void {
    $b->wait();
}, $barrier);

ob_start();
for ($i = 0; $i < 20; $i++) {
    var_dump($barrier);
}
ob_end_clean();

$barrier->wait();
$t->wait();

echo "Done\n";
?>
--EXPECT--
Done
