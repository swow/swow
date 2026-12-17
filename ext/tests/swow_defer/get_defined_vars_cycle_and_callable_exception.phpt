--TEST--
swow_defer: get_defined_vars cycle is collected and callable check exception does not crash
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

// 1. Capturing get_defined_vars() inside a deferred closure creates a cycle through "\0Swow\Defer"
$ran = 0;
(static function () use (&$ran): void {
    Swow\defer(static function () use (&$ran): void {
        $ran++;
    });
    $vars = get_defined_vars();
    Swow\defer(static function () use ($vars, &$ran): void {
        $ran++;
    });
})();
gc_collect_cycles();
Assert::same($ran, 2);

// 2. Throwing from an error handler during deprecated callable check must propagate cleanly
class DeferDeprecatedCallable
{
    public static function ping(): void
    {
    }

    public function register(): void
    {
        set_error_handler(static function (int $severity, string $message): bool {
            throw new RuntimeException($message, $severity);
        });
        try {
            Swow\defer(['self', 'ping']);
        } finally {
            restore_error_handler();
        }
    }
}

$obj = new DeferDeprecatedCallable();
try {
    $obj->register();
} catch (RuntimeException $e) {
    Assert::contains($e->getMessage(), 'deprecated');
} catch (Error) {
}

echo "Done\n";
?>
--EXPECT--
Done
