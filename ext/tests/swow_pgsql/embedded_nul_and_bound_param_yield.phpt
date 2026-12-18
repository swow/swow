--TEST--
swow_pgsql: embedded NUL in SQL scanner and mutating bound param across cat_pq_prepare yield
--EXTENSIONS--
pdo_pgsql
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

use Swow\Coroutine;

use function Swow\Sync\waitAll;

$pdo = PDOUtil::create();

// 1. Embedded NUL must not read uninitialized YYMARKER or loop infinitely
try {
    $pdo->prepare("\0SELECT 1");
} catch (Throwable) {
}
try {
    $pdo->prepare("SELECT 1\0x");
} catch (Throwable) {
}

// 2. Mutating bound parameter variable while suspended in cat_pq_prepare must not UAF
$val = str_repeat('A', 128);
$stmt = $pdo->prepare('SELECT :a::text');
$stmt->bindParam(':a', $val);
Coroutine::run(static function () use ($stmt): void {
    $stmt->execute();
    $stmt->fetchColumn();
});
$val = 'short';
waitAll();

echo "Done\n";
?>
--EXPECT--
Done
