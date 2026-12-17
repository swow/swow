--TEST--
swow_http: Parser::execute non-data event after freeing previous data chunk must report zero dataOffset and dataLength
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Http\Parser;

$parser = new Parser();
$parser->setType(Parser::TYPE_REQUEST);
$parser->setEvents(Parser::EVENT_MESSAGE_BEGIN | Parser::EVENT_BODY | Parser::EVENT_MESSAGE_COMPLETE);

$chunk1 = str_repeat(' ', 0) . "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 8\r\n\r\nABCD";
$n0 = $parser->execute($chunk1);
Assert::same($parser->getEvent(), Parser::EVENT_MESSAGE_BEGIN);
Assert::same($parser->getDataOffset(), 0);
Assert::same($parser->getDataLength(), 0);

$n1 = $parser->execute($chunk1, $n0);
Assert::greaterThan($n1, 0);
Assert::same($parser->getEvent(), Parser::EVENT_BODY);
Assert::same($parser->getDataLength(), 4);

$chunk2 = 'EFGH';
// Free chunk1 before feeding chunk2
unset($chunk1);

$n2 = $parser->execute($chunk2);
Assert::same($n2, 4);
Assert::same($parser->getEvent(), Parser::EVENT_BODY);

// Continue on the remaining slice so MESSAGE_COMPLETE fires without any new ON_DATA callback
$chunk3 = str_repeat('Z', 128);
$n3 = $parser->execute($chunk2, 4, 0);
Assert::same($n3, 0);
Assert::same($parser->getEvent(), Parser::EVENT_MESSAGE_COMPLETE);
Assert::same($parser->getDataOffset(), 0);
Assert::same($parser->getDataLength(), 0);
Assert::same(strlen($chunk3), 128);

echo "Done\n";
?>
--EXPECT--
Done
