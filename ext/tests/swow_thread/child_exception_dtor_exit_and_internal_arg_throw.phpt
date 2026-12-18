--TEST--
swow_thread: child exception destructor exit and internal class __unserialize exception on child arguments must be caught cleanly
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!PHP_ZTS, 'ZTS only');
if (getenv('SWOW_TSAN') !== false) {
    exit('skip TSan cannot handle PHP bailout');
}
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\SharedBuffer;
use Swow\SyncException;
use Swow\Thread;

// 1. An exception payload whose destructor calls exit(0) during child exception serialization must not kill the parent process
$t1 = Thread::runCode(<<<'PHP'
    class ExitOnDestructPayload
    {
        public function __destruct()
        {
            exit(0);
        }
    }

    class PayloadCarrierException extends RuntimeException
    {
        public ExitOnDestructPayload $payload;

        public function __construct()
        {
            parent::__construct('carrier');
            $this->payload = new ExitOnDestructPayload();
        }
    }

    throw new PayloadCarrierException();
    PHP);

try {
    $t1->wait();
} catch (Throwable $e) {
    Assert::isInstanceOf($e, Throwable::class);
}

// 2. An internal class throwing inside child argument __unserialize must propagate to wait() without printing an uncaught fatal error
class DropSharedBufferOnSerialize
{
    public function __construct(
        private stdClass $holder,
        private string $name,
    ) {
    }

    public function __serialize(): array
    {
        $this->holder->sb = null;
        try {
            SharedBuffer::unlink($this->name);
        } catch (Throwable) {
        }
        return [];
    }
}

$sbName = '/swow_r2_arg_' . getmypid() . '_' . bin2hex(random_bytes(4));
$holder = (object) ['sb' => SharedBuffer::createNamed($sbName, 64)];

$t2 = Thread::run('var_dump', $holder, new DropSharedBufferOnSerialize($holder, $sbName));

Assert::throws(static function () use ($t2): void {
    $t2->wait();
}, SyncException::class);

// 3. Coroutine::kill() (UnwindExit) inside result __unserialize during Thread::wait() must unwind the coroutine instead of turning into ThreadException
class KillCurrentDuringUnserialize
{
    public function __serialize(): array
    {
        return ['v' => 1];
    }

    public function __unserialize(array $data): void
    {
        Swow\Coroutine::getCurrent()->kill();
    }
}

$t3 = Thread::runCode(<<<'PHP'
    class KillCurrentDuringUnserialize
    {
        public function __serialize(): array
        {
            return ['v' => 1];
        }
    }

    return new KillCurrentDuringUnserialize();
    PHP);
$caughtInWaiter = false;
$waiterCo = Swow\Coroutine::run(static function () use ($t3, &$caughtInWaiter): void {
    try {
        $t3->wait();
    } catch (Throwable) {
        $caughtInWaiter = true;
    }
});
Swow\Sync\waitAll();
Assert::false($waiterCo->isAlive());
Assert::false($caughtInWaiter);

echo "Done\n";
?>
--EXPECT--
Done
