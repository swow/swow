--TEST--
swow_breakpoint: inherited and trait methods, closures and nested functions
--SKIPIF--
<?php require __DIR__ . '/skipif.inc'; ?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';
require __DIR__ . '/resolve.inc';

use Swow\Debug\Breakpoints;

$file = __DIR__ . '/resolve.inc';
$hits = [];
Breakpoints::setHitHandler(static function (array $hit) use (&$hits): void {
    $hits[] = $hit['logMessage'];
});
// several breakpoints on one opline are reported in no particular order
$same = static function (array $expected, array $actual): void {
    sort($expected);
    sort($actual);
    Assert::same($actual, $expected);
};
$add = static function (array $spec, string $message): array {
    $result = Breakpoints::add($spec + ['action' => 'log', 'logMessage' => $message . ' {$x}']);
    Assert::true($result['verified']);
    return $result;
};

// line breakpoints: trait body, parent method, closure body, nested function body
Assert::same($add(['file' => $file, 'line' => 7], 'trait-line')['line'], 7);
$add(['file' => $file, 'line' => 16], 'parent-line');
$add(['file' => $file, 'line' => 29], 'closure-line');
// the nested function is not declared yet, but its code is compiled with the file
$add(['file' => $file, 'line' => 38], 'nested-line');

// function breakpoints through the child class: inherited and trait methods
Assert::same($add(['function' => 'BpChild::inherited'], 'child-inherited')['line'], 14);
Assert::same($add(['function' => 'BpChild::traitMethod'], 'child-trait')['line'], 5);
$add(['function' => 'BpTrait::traitMethod'], 'trait-method');
$add(['function' => 'bp_nested'], 'nested-function');

$child = new BpChild();
Assert::same($child->traitMethod(1), 2);
$same(['child-trait 1', 'trait-method 1', 'trait-line 1'], $hits);
$hits = [];
Assert::same($child->inherited(2), 12);
$same(['child-inherited 2', 'parent-line 2'], $hits);
// the trap is shared with the parent, but "BpChild::inherited" ignores BpBase calls
$hits = [];
Assert::same((new BpBase())->inherited(3), 13);
$same(['parent-line 3'], $hits);
$hits = [];
Assert::same(bp_make_closure()(5), 4);
bp_declare_nested();
Assert::same(bp_nested(6), 30);
$same(['closure-line 5', 'nested-function 6', 'nested-line 6'], $hits);

Breakpoints::clear();
$hits = [];
Assert::same($child->traitMethod(1) + $child->inherited(1) + bp_nested(1), 18);
$same([], $hits);

echo "Done\n";
?>
--EXPECT--
Done
