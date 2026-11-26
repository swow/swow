--TEST--
Time\Duration: equal factory results share one object within a request
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
needs_php_version('<', '8.6.0');
?>
--FILE--
<?php

require __DIR__ . '/helper.inc';

/* The core class keeps a request scoped cache of the last value it built, so
 * two factories with the same arguments return the same instance. */
var_dump(Time\Duration::fromSeconds(3) === Time\Duration::fromSeconds(3));
var_dump(Time\Duration::fromSeconds(3, 500) === Time\Duration::fromSeconds(3, 500));

/* A different value replaces the cached one; the previous object stays alive
 * for its holder. */
$a = Time\Duration::fromSeconds(1);
$b = Time\Duration::fromSeconds(2);
var_dump($a === $b);
echo f($a), PHP_EOL;
echo f($b), PHP_EOL;
var_dump(Time\Duration::fromSeconds(2) === $b);

/* absolute() keeps the receiver for a value that is already non-negative */
$d = Time\Duration::fromSeconds(7);
var_dump($d->absolute() === $d);
/* the negated value is absolute'd back to the cached 7, so it hits the cache */
var_dump($d->negate()->absolute() === $d);

?>
--EXPECT--
bool(true)
bool(true)
bool(false)
         +1.000000000
         +2.000000000
bool(true)
bool(true)
bool(true)
