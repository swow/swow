--TEST--
swow_debug: bailout inside extended statement handler return-value destructor does not double-free retval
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

Swow\Debug\registerExtendedStatementHandler(static function () {
    return [new class {
        public function __destruct()
        {
            eval('function swowExtStmtRetvalDtorBailout(): void { return 1; }');
        }
    }];
}, force: true);

$acc = 0;
$deadline = microtime(true) + 2.0;
while (microtime(true) < $deadline) {
    for ($i = 0; $i < 10000; $i++) {
        $acc += $i;
    }
}
?>
--EXPECTREGEX--
(?![\s\S]*(?:Assertion|Termsig=|AddressSanitizer|refcount))[\s\S]*Fatal error: (?:\[Fatal error in R\d+\] )?A void function must not return a value[\s\S]*
