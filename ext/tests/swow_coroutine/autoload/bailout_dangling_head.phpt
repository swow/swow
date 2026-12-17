--TEST--
swow_coroutine/autoload: fatal bailout in autoloader must not leave dangling stack pointer
--SKIPIF--
<?php
require __DIR__ . '/../../include/skipif.php';
skip_if(getenv('SWOW_TSAN') !== false, 'TSan cannot handle PHP bailout');
?>
--FILE--
<?php
require __DIR__ . '/../../include/bootstrap.php';

use Swow\Coroutine;

use function Swow\Sync\waitAll;

spl_autoload_register(static function (string $class): void {
    msleep(10);
    /* a compile error is a fatal error, and it does not raise a deprecation on
     * newer PHP versions the way trigger_error(E_USER_ERROR) does */
    eval('function swow_audit_dup() {} function swow_audit_dup() {}');
});

Coroutine::run(static function (): void {
    new NonExistentAuditClass();
});
Coroutine::run(static function (): void {
    new NonExistentAuditClass();
});

waitAll();
?>
--EXPECTF--
Fatal error: %ACannot redeclare%Aswow_audit_dup%A
