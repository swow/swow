--TEST--
swow_pgsql: Pdo\Pgsql::setNoticeCallback on uninitialized subclass and clearing callback inside notice must not UAF
--EXTENSIONS--
pdo_pgsql
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!Swow\Extension::isBuiltWith('pgsql'), 'pgsql is not built in');
skip_if(PHP_VERSION_ID < 80400 || !class_exists('Pdo\Pgsql'), 'Pdo\Pgsql notice callbacks require PHP 8.4+');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

// 1. Calling Pdo\Pgsql::setNoticeCallback on an uninitialized Pdo\Pgsql subclass must not corrupt closure refcount
class UninitAuditPgsql extends Pdo\Pgsql
{
    public function __construct()
    {
    }
}

$uninit = new UninitAuditPgsql();
$alive = false;
$cb = static function (string $msg) use (&$alive): void {
    $alive = ($msg === 'probe');
};

Assert::throws(static function () use ($uninit, $cb): void {
    $uninit->setNoticeCallback($cb);
}, Error::class, expectMessage: '/uninitialized/');

$cb('probe');
Assert::true($alive);

// 2. When PostgreSQL is available, clearing setNoticeCallback(null) inside the notice callback must not UAF
if (in_array(strtolower(getenv('TEST_SWOW_POSTGRESQL') ?: ''), ['1', 'true', 'on', 'yes'], true)) {
    require __DIR__ . '/PDOUtil.inc';
    $dsn = sprintf(
        'pgsql:host=%s;port=%s;dbname=%s',
        TEST_POSTGRES_HOST,
        TEST_POSTGRES_PORT,
        TEST_POSTGRES_DBNAME
    );
    $db = Pdo\Pgsql::connect($dsn, TEST_POSTGRES_USER, TEST_POSTGRES_PASSWORD);
    $notices = [];
    $captured = str_repeat('N', 64);
    $db->setNoticeCallback(static function (string $message) use ($db, &$notices, $captured): void {
        $db->setNoticeCallback(null);
        $notices[] = strlen($captured) . ':' . trim($message);
    });
    $db->exec("SET client_min_messages TO NOTICE; DO \$\$ BEGIN RAISE NOTICE 'swow_reentrant_notice'; END \$\$;");
    Assert::greaterThanEq(count($notices), 1);
}

echo "Done\n";
?>
--EXPECT--
Done
