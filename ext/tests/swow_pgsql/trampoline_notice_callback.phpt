--TEST--
swow_pgsql: Pdo\Pgsql trampoline notice callback firing repeatedly must not free the stored trampoline
--XFAIL--
Waiting for upstream zend_fcc_dup() trampoline fix: https://github.com/php/php-src/issues/25263
--EXTENSIONS--
pdo_pgsql
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!Swow\Extension::isBuiltWith('pgsql'), 'pgsql is not built in');
skip_if(PHP_VERSION_ID < 80400 || !class_exists('Pdo\Pgsql'), 'requires PHP 8.4+ Pdo\Pgsql');
skip_if(!in_array(strtolower(getenv('TEST_SWOW_POSTGRESQL') ?: ''), ['1', 'true', 'on', 'yes'], true), 'TEST_SWOW_POSTGRESQL is not enabled');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/PDOUtil.inc';

class PgsqlTrampolineNoticeReceiver
{
    /** @var array<int, string> */
    public array $messages = [];

    /** @param array<int, mixed> $args */
    public function __call(string $name, array $args): void
    {
        $this->messages[] = trim((string) $args[0]);
    }
}

$dsn = sprintf(
    'pgsql:host=%s;port=%s;dbname=%s',
    TEST_POSTGRES_HOST,
    TEST_POSTGRES_PORT,
    TEST_POSTGRES_DBNAME
);

$db = Pdo\Pgsql::connect($dsn, TEST_POSTGRES_USER, TEST_POSTGRES_PASSWORD);
$receiver = new PgsqlTrampolineNoticeReceiver();
$db->setNoticeCallback([$receiver, 'handleNotice']);
$db->exec("SET client_min_messages TO NOTICE; DO \$\$ BEGIN RAISE NOTICE 'notice_one'; RAISE NOTICE 'notice_two'; END \$\$;");
Assert::same(count($receiver->messages), 2);

echo "Done\n";
?>
--EXPECT--
Done
