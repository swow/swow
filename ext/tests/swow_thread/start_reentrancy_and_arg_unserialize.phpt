--TEST--
swow_thread: re-entrant start() and exception in child arg __unserialize must be safe
--SKIPIF--
<?php
if (!PHP_ZTS) {
    exit('skip ZTS only');
}
require __DIR__ . '/../include/skipif.php';
?>
--INI--
swow.closure_serializer=1
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Thread;
use Swow\ThreadException;

// 1. Re-entrant start() via __serialize()
class ReentrantArg
{
    public static ?Thread $target = null;
    public static bool $entered = false;

    public function __serialize(): array
    {
        if (!self::$entered && self::$target !== null) {
            self::$entered = true;
            Assert::throws(static function (): void {
                self::$target->start();
            }, ThreadException::class);
        }
        return [];
    }

    public function __unserialize(array $data): void
    {
    }
}

$t = new Thread(static fn($x) => 'ok', new ReentrantArg());
ReentrantArg::$target = $t;
$t->start();
Assert::same($t->wait(), 'ok');

// 2. Exception during child arg __unserialize must not leave uncaught exception at shutdown
class FailingUnserializeArg
{
    public function __serialize(): array
    {
        return [];
    }

    public function __unserialize(array $data): void
    {
        throw new RuntimeException('bad arg');
    }
}

$t2 = Thread::run(static fn($x) => 'never', new FailingUnserializeArg());
try {
    $t2->wait();
} catch (Throwable) {
}

echo "Done\n";
?>
--EXPECT--
Done
