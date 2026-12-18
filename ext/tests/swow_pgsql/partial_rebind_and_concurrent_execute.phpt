--TEST--
swow_pgsql: partial parameter rebind must not read freed param_values and concurrent statement execute must not UAF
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

// 1. First execute binds two parameters, second execute only passes one (missing :a)
$stmt = $pdo->prepare('SELECT :a::text AS a, :b::text AS b');
Assert::true($stmt->execute([
    ':a' => str_repeat('A', 96),
    ':b' => 'first_b',
]));
$row = $stmt->fetch(PDO::FETCH_ASSOC);
Assert::same($row['b'], 'first_b');

// Partial execute must fail cleanly without libpq reading freed S->param_values[0]
try {
    $stmt->execute([':b' => 'second_b']);
} catch (PDOException) {
}

// 2. Concurrent execute() on the same PDOStatement across coroutines must not UAF S->param_strings
$stmt2 = $pdo->prepare('SELECT pg_sleep(0.02), :v::text AS v');
$errors = 0;
Coroutine::run(static function () use ($stmt2, &$errors): void {
    try {
        $stmt2->execute([':v' => str_repeat('X', 128)]);
    } catch (Throwable) {
        $errors++;
    }
});
Coroutine::run(static function () use ($stmt2, &$errors): void {
    try {
        $stmt2->execute([':v' => str_repeat('Y', 128)]);
    } catch (Throwable) {
        $errors++;
    }
});
waitAll();
Assert::greaterThanEq($errors, 1);

echo "Done\n";
?>
--EXPECT--
Done
