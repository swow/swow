--TEST--
swow_coroutine: exception handler calling restore_exception_handler must not UAF closure
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

$captured = str_repeat('X', 64);
$observed = '';
set_exception_handler(static function (Throwable $e) use ($captured, &$observed): void {
    restore_exception_handler();
    $observed = $captured . ':' . $e->getMessage();
});

Coroutine::run(static function (): void {
    throw new RuntimeException('boom');
});

Assert::same($observed, $captured . ':boom');

$arrObserved = '';
set_exception_handler([new class($captured, $arrObserved) {
    private string $prefix;
    private string $out;

    public function __construct(string $prefix, string &$out)
    {
        $this->prefix = $prefix;
        $this->out = &$out;
    }

    public function handle(Throwable $e): void
    {
        restore_exception_handler();
        $this->out = $this->prefix . ':' . $e->getMessage();
    }
}, 'handle']);

Coroutine::run(static function (): void {
    throw new RuntimeException('array_boom');
});

Assert::same($arrObserved, $captured . ':array_boom');
echo "Done\n";
?>
--EXPECT--
Done
