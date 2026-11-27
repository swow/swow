--TEST--
swow_iopoll: max events limits the returned list
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* three descriptors are ready at once, maxEvents caps the result */
$pairs = [];
$context = new Io\Poll\Context();
for ($i = 0; $i < 3; $i++) {
    [$read, $write] = createSocketPair();
    $pairs[] = [$read, $write];
    $context->add(new StreamPollHandle($read), [Io\Poll\Event::Read], $i);
}
foreach ($pairs as [$read, $write]) {
    fwrite($write, 'x');
}

echo 'limited=' . count($context->wait(Time\Duration::fromMilliseconds(1000), 1)) . "\n";
echo 'default=' . count($context->wait(Time\Duration::fromMilliseconds(1000))) . "\n";

?>
--EXPECT--
limited=1
default=3
