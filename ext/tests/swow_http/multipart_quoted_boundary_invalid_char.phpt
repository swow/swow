--TEST--
swow_http: quoted multipart boundary with invalid bchar must fail instead of stripping chars
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Http\Parser;
use Swow\Http\ParserException;

$raw = "POST / HTTP/1.1\r\n" .
    "Host: localhost\r\n" .
    "Content-Type: multipart/form-data; boundary=\"abc@def\"\r\n" .
    "Content-Length: 56\r\n\r\n" .
    "--abcdef\r\nContent-Disposition: form-data\r\n\r\n--abcdef--\r\n";

$parser = new Parser();
$parser->setType(Parser::TYPE_REQUEST);
$parser->setEvents(Parser::EVENTS_ALL);

$sawMultipart = false;
$offset = 0;
$lastEvent = -1;
try {
    while ($offset < strlen($raw)) {
        $advanced = $parser->execute($raw, $offset);
        $event = $parser->getEvent();
        if ($event === Parser::EVENT_MULTIPART_DATA_BEGIN) {
            $sawMultipart = true;
        }
        if ($event === Parser::EVENT_MESSAGE_COMPLETE) {
            break;
        }
        if ($advanced === 0) {
            /* no progress on the same event means the parser needs more data,
             * and this buffer holds none */
            if ($event === $lastEvent) {
                break;
            }
            $lastEvent = $event;
            continue;
        }
        $lastEvent = $event;
        $offset += $advanced;
    }
} catch (ParserException) {
}

Assert::false($sawMultipart);
echo "Done\n";
?>
--EXPECT--
Done
