--TEST--
swow_http: Parser::finish and execute error paths must reset stale dataOffset and dataLength
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Http\Parser;
use Swow\Http\ParserException;

// 1. finish() after a DATA event must clear stale getDataOffset() and getDataLength()
$p1 = new Parser();
$p1->setType(Parser::TYPE_RESPONSE);
$p1->setEvents(Parser::EVENT_BODY | Parser::EVENT_MESSAGE_COMPLETE);

$raw = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nhello";
$p1->execute($raw);
Assert::same($p1->getEvent(), Parser::EVENT_BODY);
Assert::greaterThan($p1->getDataOffset(), 0);
Assert::same($p1->getDataLength(), 5);

$p1->finish();
Assert::same($p1->getDataOffset(), 0);
Assert::same($p1->getDataLength(), 0);

// 2. A subsequent execute() parse error must also reset stale getDataOffset()
$p2 = new Parser();
$p2->setType(Parser::TYPE_REQUEST);
$p2->setEvents(Parser::EVENT_URL | Parser::EVENT_HEADER_FIELD);

$req = "GET /index.html HTTP/1.1\r\nBad Header\r\n\r\n";
$n = $p2->execute($req);
Assert::same($p2->getEvent(), Parser::EVENT_URL);
Assert::greaterThan($p2->getDataOffset(), 0);

Assert::throws(static function () use ($p2, $req, $n): void {
    $p2->execute($req, $n);
}, ParserException::class);
Assert::same($p2->getDataOffset(), 0);
Assert::same($p2->getDataLength(), 0);

echo "Done\n";
?>
--EXPECT--
Done
