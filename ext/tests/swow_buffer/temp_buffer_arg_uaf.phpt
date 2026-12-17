--TEST--
swow_buffer: temporary Buffer passed to stringable parameter must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\Http\Parser;

function makeTempBuffer(string $data): Buffer
{
    $b = new Buffer(strlen($data));
    $b->write(0, $data);
    return $b;
}

$dst = new Buffer(64);
$dst->append(makeTempBuffer('hello world'));
Assert::same($dst->toString(), 'hello world');

$parser = new Parser();
$parsed = $parser->execute(makeTempBuffer("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"));
Assert::greaterThan($parsed, 0);

echo "Done\n";
?>
--EXPECT--
Done
