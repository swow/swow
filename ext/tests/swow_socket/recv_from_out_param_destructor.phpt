--TEST--
swow_socket: destructor on $address/$port out-param in recvFrom must not crash or corrupt buffer
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Buffer;
use Swow\Socket;

$s = new Socket(Socket::TYPE_UDP);
$s->bind('127.0.0.1', 0);
$c = new Socket(Socket::TYPE_UDP);
$c->sendTo('hello', 0, -1, '127.0.0.1', $s->getSockPort());

$buf = new Buffer(64);
$addr = new class($buf) {
    public function __construct(private Buffer $b)
    {
    }

    public function __destruct()
    {
        $this->b->close();
    }
};
$port = 0;
$n = $s->recvFrom($buf, 0, 64, $addr, $port);
Assert::same($n, 5);
Assert::same($addr, '127.0.0.1');

$c->close();
$s->close();
echo "Done\n";
?>
--EXPECT--
Done
