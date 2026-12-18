--TEST--
swow_thread: bailout during Thread::start() args serialization clears STARTING and frees callable buffer
--SKIPIF--
<?php
if (!PHP_ZTS) {
    exit('skip ZTS only');
}
if (getenv('SWOW_TSAN') !== false) {
    exit('skip TSan cannot handle PHP bailout');
}
require __DIR__ . '/../include/skipif.php';
?>
--INI--
swow.closure_serializer=1
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Thread;

class BailoutSerializeArg
{
    public static bool $bail = true;

    /** @return array<string, mixed> */
    public function __serialize(): array
    {
        if (self::$bail) {
            self::$bail = false;
            eval('function swowThreadStartBailout(): void { return 1; }');
        }
        throw new RuntimeException('retry');
    }

    /** @param array<string, mixed> $data */
    public function __unserialize(array $data): void
    {
    }
}

$t = new Thread(static fn($x) => 'ok', new BailoutSerializeArg());
register_shutdown_function(static function () use ($t): void {
    try {
        $t->start();
    } catch (Throwable $e) {
        echo 'caught: ' . $e->getMessage() . "\n";
    }
});
$t->start();
?>
--EXPECTREGEX--
(?![\s\S]*(?:LeakSanitizer|AddressSanitizer|Assertion|Termsig=))[\s\S]*Fatal error: (?:\[Fatal error in R\d+\] )?A void function must not return a value[\s\S]*caught: retry
