--TEST--
swow_debug: exiting or bailing out inside an extended statement handler does not leak snapshot handlers
--SKIPIF--
<?php
if (getenv('SWOW_TSAN') !== false) {
    exit('skip TSan cannot handle PHP bailout');
}
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

// Register > 8 handlers so swow_debug_call_extended_statement_handlers() allocates on the heap
$handlers = [];
for ($i = 0; $i < 10; $i++) {
    $handlers[] = Swow\Debug\registerExtendedStatementHandler(static function () use ($i): void {
        if ($i === 0) {
            echo "Done\n";
            exit(0);
        }
    }, force: true);
}

$acc = 0;
$deadline = microtime(true) + 2.0;
while (microtime(true) < $deadline) {
    for ($j = 0; $j < 10000; $j++) {
        $acc += $j;
    }
}
?>
--EXPECT--
Done
