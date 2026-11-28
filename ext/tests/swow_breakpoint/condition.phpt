--TEST--
swow_breakpoint: conditions, hit conditions, log points and filters
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/target.inc';

use Swow\Coroutine;
use Swow\Debug\Breakpoints;

$file = __DIR__ . '/target.inc';
$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit;
});

// condition
$bp = Breakpoints::add(['file' => $file, 'line' => 7, 'condition' => '$i === 3 && $n > 1']);
$co = Coroutine::run(static fn () => bp_sum(5));
Assert::true(Breakpoints::isPaused($co));
Assert::same($co->getDefinedVars()['i'], 3);
Breakpoints::remove($bp['id']);
Breakpoints::resume($co);
Assert::count($hits, 1);

// log point every second hit, limited to two actions
$hits = [];
$bp = Breakpoints::add([
    'file' => $file, 'line' => 7, 'action' => 'log', 'hitCondition' => '%2', 'maxHits' => 2,
    'logMessage' => 'i={$i} sum={$sum} {{literal}}',
]);
Assert::same(bp_sum(10), 45);
Assert::same(array_column($hits, 'logMessage'), ['i=1 sum=0 {literal}', 'i=3 sum=3 {literal}']);
Assert::same(array_column($hits, 'reason'), ['log', 'log']);
Assert::same(Breakpoints::list(), []); // removed after maxHits

// value formatting never runs user code
$hits = [];
Breakpoints::add([
    'file' => $file, 'line' => 45, 'action' => 'log',
    'logMessage' => '{$this} calls={$this->calls} x={$x} missing={$nope}',
]);
$service = new BpService();
$service->handle(41);
Assert::same($hits[0]['logMessage'], sprintf('BpService#%d calls=1 x=41 missing=<error: undefined variable $nope>', spl_object_id($service)));
Breakpoints::clear();

// a failing condition reports once and does not stop
$hits = [];
Breakpoints::add(['file' => $file, 'line' => 7, 'condition' => '$nope > 1']);
Assert::same(bp_sum(3), 3);
Assert::count($hits, 1);
Assert::same($hits[0]['reason'], 'error');
Assert::same($hits[0]['error'], 'undefined variable $nope');
Breakpoints::clear();

// loose comparison of objects is refused (it could call __toString)
$hits = [];
Breakpoints::add(['file' => $file, 'line' => 45, 'condition' => '$this == "x"']);
$service->handle(1);
Assert::same($hits[0]['reason'], 'error');
Breakpoints::clear();

// coroutine filter
$hits = [];
Breakpoints::add(['file' => $file, 'line' => 7, 'coroutineIds' => [PHP_INT_MAX]]);
Coroutine::run(static fn () => bp_sum(3));
Assert::count($hits, 0);
Breakpoints::clear();

// invalid specifications
foreach ([
    ['file' => $file],
    ['file' => $file, 'line' => 7, 'kind' => 'nope'],
    ['file' => $file, 'line' => 7, 'condition' => 'strlen($x)'],
    ['file' => $file, 'line' => 7, 'condition' => '$x ==='],
    ['file' => $file, 'line' => 7, 'hitCondition' => 'abc'],
    ['file' => $file, 'line' => 7, 'action' => 'log'],
    ['function' => 'a::'],
    ['exception' => ''],
] as $spec) {
    Assert::throws(static fn () => Breakpoints::add($spec), ValueError::class);
}

echo "Done\n";
?>
--EXPECT--
Done
