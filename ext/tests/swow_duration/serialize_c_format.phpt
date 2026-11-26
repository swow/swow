--TEST--
Time\Duration: the C: serialization format is refused
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
needs_php_version('<', '8.6.0');
?>
--FILE--
<?php

require __DIR__ . '/../include/bootstrap.php';

/* A class without an unserialize handler gets an instance with uninitialized
 * properties from the C: format before PHP 8.6, so the class has to refuse it
 * the way the core class does from 8.6 on. */
$payload = 'C:13:"Time\Duration":5:{s:7:"seconds";i:1;s:11:"nanoseconds";i:0;s:8:"negative";b:0;}';
var_dump(@unserialize($payload));

/* The object is never created, so no Duration with an unset property escapes */
var_dump(@unserialize('C:13:"Time\Duration":0:{}'));

?>
--EXPECT--
bool(false)
bool(false)
