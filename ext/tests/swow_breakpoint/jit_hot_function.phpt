--TEST--
swow_breakpoint: breakpoints are refused with the hot-function JIT trigger
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if(!extension_loaded('Zend OPcache'), 'opcache is not loaded');
?>
--INI--
opcache.enable=1
opcache.enable_cli=1
opcache.jit=1235
opcache.jit_buffer_size=16M
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

$status = Breakpoints::getStatus();
Assert::false($status['available']);
Assert::true($status['jit']);
Assert::contains($status['reason'], 'JIT');

$hits = 0;
Breakpoints::setHitHandler(static function () use (&$hits): void {
    $hits++;
});
$line = Breakpoints::add(['file' => __DIR__ . '/target.inc', 'line' => 7]);
Assert::false($line['verified']);
Assert::contains($line['message'], 'JIT');
$function = Breakpoints::add(['kind' => 'function', 'function' => 'bp_sum']);
Assert::false($function['verified']);

// nothing is trapped: hot code runs and gets compiled without stopping
for ($k = 0; $k < 2000; $k++) {
    Assert::same(bp_sum(10), 45);
}
$co = Coroutine::run(static fn () => bp_sum(10));
Assert::false(Breakpoints::isPaused($co));
Assert::same($hits, 0);
Assert::false(Breakpoints::step(Coroutine::getCurrent(), 'over'));

echo "Done\n";
?>
--EXPECT--
Done
