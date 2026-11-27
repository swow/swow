--TEST--
swow_iopoll: the stream handle exposes its stream
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

[$read, $write] = createSocketPair();

$handle = new StreamPollHandle($read);
echo 'same_stream=' . ($handle->getStream() === $read ? 'yes' : 'no') . "\n";
echo 'valid=' . ($handle->isValid() ? 'yes' : 'no') . "\n";

/* a swow stream works as a handle after the poll cast fix */
$socket = (new Swow\Socket(Swow\Socket::TYPE_TCP4))->bind('127.0.0.1', 0)->listen();
$client = stream_socket_client(
    'tcp://' . $socket->getSockAddress() . ':' . $socket->getSockPort(),
    $errno,
    $errstr,
    1
);
echo 'swow_stream_handle=' . (is_resource($client) ? 'yes' : 'no') . "\n";
if (is_resource($client)) {
    $clientHandle = new StreamPollHandle($client);
    echo 'swow_stream_valid=' . ($clientHandle->isValid() ? 'yes' : 'no') . "\n";
    echo 'swow_stream_same=' . ($clientHandle->getStream() === $client ? 'yes' : 'no') . "\n";
}

?>
--EXPECT--
same_stream=yes
valid=yes
swow_stream_handle=yes
swow_stream_valid=yes
swow_stream_same=yes
