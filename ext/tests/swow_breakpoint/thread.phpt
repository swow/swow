--TEST--
swow_breakpoint: breakpoints belong to the thread that created them
--SKIPIF--
<?php
if (!PHP_ZTS) {
    exit('skip ZTS only');
}
require __DIR__ . '/skipif.inc';
?>
--INI--
opcache.enable_cli=1
opcache.jit=0
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Debug\Breakpoints;
use Swow\Thread;

$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit['logMessage'];
});
Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 7, 'action' => 'log', 'logMessage' => 'main {$i}']);

$result = tempnam(sys_get_temp_dir(), 'swow-bp-thread-');
$thread = Thread::runCode(sprintf(<<<'PHP'
    require %s;
    $hits = [];
    Swow\Debug\Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
        $hits[] = $hit['logMessage'];
    });
    $before = bp_sum(2); // passes the main thread's trap without hitting
    Swow\Debug\Breakpoints::add(['file' => %s, 'line' => 7, 'action' => 'log', 'logMessage' => 'thread {$i}']);
    $after = bp_sum(2);
    Swow\Debug\Breakpoints::clear();
    file_put_contents(%s, json_encode([$before, $after, $hits]));
    PHP, var_export(__DIR__ . '/target.inc', true), var_export(__DIR__ . '/target.inc', true), var_export($result, true)));
$thread->wait();
Assert::same($thread->getExitStatus(), 0);
Assert::same(json_decode(file_get_contents($result), true), [1, 1, ['thread 0', 'thread 1']]);
unlink($result);

// the main thread's breakpoint still works after the thread removed its own
Assert::same($hits, []);
Assert::same(bp_sum(2), 1);
Assert::same($hits, ['main 0', 'main 1']);

echo "Done\n";
?>
--EXPECT--
Done
