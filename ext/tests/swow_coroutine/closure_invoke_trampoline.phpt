--TEST--
swow_coroutine: trampoline and closure __invoke callables passed to Coroutine::run do not leak
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$called = false;
$fn = static function () use (&$called): void {
    $called = true;
};
Coroutine::run([$fn, '__invoke']);
Assert::true($called);

$log = [];
$magic = new class($log) {
    public function __construct(private array &$log)
    {
    }

    /** @param array<int, mixed> $args */
    public function __call(string $name, array $args): void
    {
        $this->log[] = $name;
    }
};

$co = new Coroutine([$magic, 'entry']);
$magic->other();
$co->resume();

Assert::same($log, ['other', 'entry']);
echo "Done\n";
?>
--EXPECT--
Done
