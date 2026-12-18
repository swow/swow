--TEST--
swow_debug: extended statement handler with trampoline (__call) callable must fire across multiple statements
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$hits = 0;
$otherCalls = 0;
$magic = new class($hits, $otherCalls) {
    public function __construct(private int &$hits, private int &$otherCalls)
    {
    }

    public function __call(string $name, array $args): void
    {
        if ($name === 'onStmt') {
            $this->hits++;
        } else {
            $this->otherCalls++;
        }
    }
};

$h = Swow\Debug\registerExtendedStatementHandler([$magic, 'onStmt'], force: true);
$magic->intervening();

$acc = 0;
$deadline = microtime(true) + 2.0;
while ($hits < 3 && microtime(true) < $deadline) {
    for ($i = 0; $i < 10000; $i++) {
        $acc += $i;
    }
}
$h->remove();

Assert::greaterThanEq($otherCalls, 1);
Assert::greaterThanEq($hits, 3);
echo "Done\n";
?>
--EXPECT--
Done
