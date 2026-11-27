--TEST--
swow_pgsql: a failed statement does not leave a dangling running statement
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_env_not_true('TEST_SWOW_POSTGRESQL');
skip_if(!Swow\Extension::isBuiltWith('pgsql'), 'pgsql is not built in');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/PDOUtil.inc';

foreach ([false, true] as $emulate) {
    foreach ([false, true] as $unbuffered) {
        $pdo = PDOUtil::create();
        $pdo->setAttribute(PDO::ATTR_ERRMODE, PDO::ERRMODE_EXCEPTION);
        $pdo->setAttribute(PDO::ATTR_EMULATE_PREPARES, $emulate);
        $pdo->setAttribute(PDO::ATTR_PREFETCH, $unbuffered ? 0 : 1);

        /* PDO::query() drops the failed statement while its handle is already
         * detached, which used to leave H->running_stmt pointing at freed memory */
        Assert::throws(static function () use ($pdo): void {
            $pdo->query('SELECT 1 / 0');
        }, PDOException::class, expectMessage: '/22012/');
        Assert::same($pdo->query('SELECT 21 * 2')->fetchColumn(), 42);

        $statement = $pdo->prepare('SELECT 1 / 0');
        Assert::throws(static function () use ($statement): void {
            $statement->execute();
        }, PDOException::class, expectMessage: '/22012/');
        /* the failed statement is still alive here, so the connection has to
         * recover once it goes away */
        unset($statement);
        Assert::same($pdo->query('SELECT 3 + 4')->fetchColumn(), 7);

        unset($pdo);
    }
}

echo "Done\n";
?>
--EXPECT--
Done
