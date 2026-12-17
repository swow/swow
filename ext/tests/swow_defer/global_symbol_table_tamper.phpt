--TEST--
swow_defer: tampering with global symbol table entry must not crash RSHUTDOWN
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--ENV--
USE_ZEND_ALLOC=0
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$GLOBALS["\0Swow\\Defer"] = 123;

$ranFirst = false;
Swow\defer(static function () use (&$ranFirst): void {
    $ranFirst = true;
});

$typedBox = new class {
    public int $slot = 7;
};
$GLOBALS["\0Swow\\Defer"] = &$typedBox->slot;
Assert::true($ranFirst);

// 1. Global symbol table tampered with a typed property reference
$guard = new class {
    public static int $alive = 0;

    public function __construct()
    {
        self::$alive++;
    }

    public function __destruct()
    {
        self::$alive--;
    }
};
$guardClass = $guard::class;
$ranGlobalAfterRef = false;
Swow\defer(static function () use ($guard, &$ranGlobalAfterRef): void {
    $ranGlobalAfterRef = true;
    unset($guard);
});
unset($guard);
Assert::same($typedBox->slot, 7);
Assert::true(is_object($GLOBALS["\0Swow\\Defer"]));

$GLOBALS["\0Swow\\Defer"] = 456;
Assert::true($ranGlobalAfterRef);
Assert::same($guardClass::$alive, 0);

// 2. Local compiled-variable symbol table tampered with scalar, object, and typed property reference
(static function () use ($typedBox, $guardClass): void {
    ${"\0Swow\\Defer"} = 123;
    Swow\defer(static function (): void {});

    ${"\0Swow\\Defer"} = new stdClass();
    Swow\defer(static function (): void {});

    ${"\0Swow\\Defer"} = &$typedBox->slot;
    $localGuard = new $guardClass();
    Swow\defer(static function () use ($localGuard): void {
        unset($localGuard);
    });
    unset($localGuard);
    Assert::same($typedBox->slot, 7);
})();
Assert::same($guardClass::$alive, 0);

echo "Done\n";
?>
--EXPECT--
Done
