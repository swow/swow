--TEST--
swow_breakpoint: traps in opcache shared memory, protect_memory and fork
--SKIPIF--
<?php
require __DIR__ . '/skipif.inc';
skip_if_extension_not_exist('pcntl');
skip_if(!extension_loaded('Zend OPcache'), 'opcache is not loaded');
?>
--INI--
opcache.enable=1
opcache.enable_cli=1
opcache.jit=0
opcache.protect_memory=1
opcache.optimization_level=0x7FFEBFFF
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Debug\Breakpoints;

Assert::true(opcache_is_script_cached(__DIR__ . '/target.inc'));
// the optimizer gives a warning, breakpoints stay available
$status = Breakpoints::getStatus();
Assert::true($status['available']);
Assert::true($status['optimizer']);
Assert::contains($status['warning'], 'opcache.optimization_level=0');
$file = __DIR__ . '/target.inc';
$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit['logMessage'];
});
$log = ['file' => $file, 'line' => 7, 'action' => 'log', 'logMessage' => '{$i}'];

// writing into read-only shared memory works and is reverted on removal
$bp = Breakpoints::add($log);
Assert::true($bp['verified']);
Assert::same(bp_sum(3), 3);
Assert::same($hits, ['0', '1', '2']);

// the child inherits the breakpoint; removing it there keeps the parent's trap
$pid = pcntl_fork();
if ($pid === 0) {
    $hits = [];
    bp_sum(2);
    $ok = $hits === ['0', '1'] && Breakpoints::remove($bp['id']);
    bp_sum(2);
    exit($ok && count($hits) === 2 ? 0 : 1);
}
Assert::same(pcntl_waitpid($pid, $status), $pid);
Assert::same(pcntl_wexitstatus($status), 0);
$hits = [];
bp_sum(2);
Assert::same($hits, ['0', '1']);
Breakpoints::remove($bp['id']);

// a trap left behind by an exited child continues with the original handler
$pid = pcntl_fork();
if ($pid === 0) {
    Breakpoints::add(['file' => $file, 'line' => 9, 'action' => 'log', 'logMessage' => 'child']);
    // die without removing it, as a crashed worker would
    Swow\Signal::kill(getmypid(), Swow\Signal::KILL);
}
pcntl_waitpid($pid, $status);
$hits = [];
Assert::same(bp_sum(4), 6);
Assert::same($hits, []);
Breakpoints::add(['file' => $file, 'line' => 9, 'action' => 'log', 'logMessage' => 'parent']);
Assert::same(bp_sum(4), 6);
Assert::same($hits, ['parent']);
Breakpoints::clear();
Assert::same(bp_sum(4), 6);
Assert::same($hits, ['parent']);

echo "Done\n";
?>
--EXPECT--
Done
