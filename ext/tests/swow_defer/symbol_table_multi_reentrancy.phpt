--TEST--
swow_defer: three-level destructor re-entrancy on tampered symbol table entry must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--ENV--
USE_ZEND_ALLOC=0
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

class ChainedDeferSlotTamper
{
    public int $depth;

    public function __construct(int $depth)
    {
        $this->depth = $depth;
    }

    public function __destruct()
    {
        for ($i = 0; $i < 64; $i++) {
            $GLOBALS["swow_defer_pad_{$this->depth}_{$i}"] = $i;
        }
        if ($this->depth > 0) {
            $GLOBALS["\0Swow\\Defer"] = new self($this->depth - 1);
        }
    }
}

$GLOBALS["\0Swow\\Defer"] = new ChainedDeferSlotTamper(4);

$executed = false;
Swow\defer(static function () use (&$executed): void {
    $executed = true;
});

Assert::true(is_object($GLOBALS["\0Swow\\Defer"]));
unset($GLOBALS["\0Swow\\Defer"]);
Assert::true($executed);

for ($d = 0; $d <= 4; $d++) {
    for ($i = 0; $i < 64; $i++) {
        unset($GLOBALS["swow_defer_pad_{$d}_{$i}"]);
    }
}

echo "Done\n";
?>
--EXPECT--
Done
