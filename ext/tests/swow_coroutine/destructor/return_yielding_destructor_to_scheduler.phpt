--TEST--
swow_coroutine/destructor: returning object with yielding destructor to scheduler must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;

use function Swow\Sync\waitAll;

$destructed = false;
Coroutine::run(static function () use (&$destructed) {
    msleep(1);
    return new class($destructed) {
        public function __construct(private bool &$flag)
        {
        }

        public function __destruct()
        {
            msleep(1);
            $this->flag = true;
        }
    };
});

waitAll();
Assert::true($destructed);
echo "Done\n";
?>
--EXPECT--
Done
