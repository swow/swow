--TEST--
swow_channel: GC on unconstructed Channel via Reflection must not dereference garbage
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Channel;

class SubChannel extends Channel
{
    public mixed $self = null;
}

// Dirty Zend allocator free list with non-zero bytes
$junk = [];
for ($i = 0; $i < 64; $i++) {
    $junk[] = str_repeat("\x41", 192);
}
unset($junk);

$rc = new ReflectionClass(SubChannel::class);
$ch = $rc->newInstanceWithoutConstructor();
$ch->self = $ch;
unset($ch);
gc_collect_cycles();

echo "Done\n";
?>
--EXPECT--
Done
