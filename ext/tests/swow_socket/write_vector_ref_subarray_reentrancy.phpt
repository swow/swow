--TEST--
swow_socket: write vector with referenced sub-array mutated in __toString must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Socket;

$server = new Socket(Socket::TYPE_TCP);
$server->bind('127.0.0.1', 0)->listen();
$client = new Socket(Socket::TYPE_TCP);
$conn = null;

try {
    $client->connect('127.0.0.1', $server->getSockPort());
    $conn = $server->accept();

    $sub = [null, 1, 3];
    $spray = [];
    $sub[0] = new class($sub, $spray) implements Stringable {
        public function __construct(private array &$sub, private array &$spray)
        {
        }

        public function __toString(): string
        {
            // Free the old sub-array HashTable buckets and reuse its allocator slab while outer write() iterates it
            $this->sub = array_fill(0, 64, 'reallocated');
            for ($i = 0; $i < 32; $i++) {
                $this->spray[] = ['slab', 'bad_start', 'bad_length'];
            }
            return 'XabcY';
        }
    };

    $vec = [&$sub];
    $client->write($vec);
    Assert::same($conn->recvString(16), 'abc');
} finally {
    $conn?->close();
    $client->close();
    $server->close();
}

echo "Done\n";
?>
--EXPECT--
Done
