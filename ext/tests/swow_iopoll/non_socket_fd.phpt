--TEST--
swow_iopoll: non-socket descriptors that have an fd are pollable
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
skip_if(!function_exists('stream_socket_pair'), 'stream_socket_pair is not available');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

/* The loop only watches sockets, so a descriptor it can not watch is reported
 * the way poll() defines it: always ready for the requested direction, plus an
 * error condition. This differs from the core, which only offers the backends
 * that reject such a descriptor. */
function probe(string $label, $stream, array $events, string $expected): void
{
    $start = microtime(true);
    $context = new Io\Poll\Context();
    $handle = new StreamPollHandle($stream);
    $watcher = $context->add($handle, $events, $label);
    $reported = $context->wait(Time\Duration::fromMilliseconds(300), 4);
    $names = [];
    foreach ($reported as $event) {
        foreach ($event->getTriggeredEvents() as $case) {
            $names[] = $case->name;
        }
    }
    sort($names);
    $actual = sprintf('%d/%s/%s', count($reported), implode('|', $names),
        (microtime(true) - $start) < 0.2 ? 'now' : 'late');
    printf("%s=%s\n", $label, $actual === $expected ? 'yes' : 'no: ' . $actual);
    fclose($stream);
    unset($watcher);
}

$fileReadExpected = PHP_OS_FAMILY === 'Solaris' ? '1/Read/now' : '1/Error|Read/now';
$devnullReadExpected = match (PHP_OS_FAMILY) {
    'BSD' => '0//late',
    'Solaris' => '1/Read/now',
    default => '1/Error|Read/now',
};
$devnullWriteExpected = in_array(PHP_OS_FAMILY, ['BSD', 'Solaris'], true)
    ? '1/Write/now'
    : '1/Error|Write/now';

probe('file_read', fopen(__FILE__, 'r'), [Io\Poll\Event::Read], $fileReadExpected);
probe('devnull_read', fopen(PHP_OS_FAMILY === 'Windows' ? 'NUL' : '/dev/null', 'r'),
    [Io\Poll\Event::Read], $devnullReadExpected);
probe('devnull_write', fopen(PHP_OS_FAMILY === 'Windows' ? 'NUL' : '/dev/null', 'w'),
    [Io\Poll\Event::Write], $devnullWriteExpected);

/* A stream without a descriptor is a different case: add() fails */
$context = new Io\Poll\Context();
try {
    $context->add(new StreamPollHandle(opendir('/')), [Io\Poll\Event::Read], null);
    echo "dir=none\n";
} catch (Io\Poll\InvalidHandleException $e) {
    echo "dir=Io\\Poll\\InvalidHandleException\n";
}

?>
--EXPECTF--
file_read=yes
devnull_read=yes
devnull_write=yes

Warning: Io\Poll\Context::add(): Cannot represent a stream of type dir as a %s descriptor in %s on line %d
dir=Io\Poll\InvalidHandleException
