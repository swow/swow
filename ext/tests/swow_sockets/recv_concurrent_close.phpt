--TEST--
swow_sockets: socket_recv must fail with EBADF if socket is closed concurrently during wait
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_win();
skip_if_extension_not_exist('sockets');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

use function Swow\Sync\waitAll;

$pair = [];
Assert::true(socket_create_pair(AF_UNIX, SOCK_STREAM, 0, $pair));
socket_set_option($pair[0], SOL_SOCKET, SO_RCVTIMEO, ['sec' => 0, 'usec' => 50000]);

$result = null;
Coroutine::run(static function () use ($pair, &$result): void {
    $buf = '';
    $result = @socket_recv($pair[0], $buf, 16, 0);
});
$pair2 = [];
msleep(10);
socket_close($pair[0]);
Assert::true(socket_create_pair(AF_UNIX, SOCK_STREAM, 0, $pair2));
socket_write($pair2[1], 'WRONG');
waitAll();

Assert::same($result, false);
socket_close($pair2[0]);
socket_close($pair2[1]);
socket_close($pair[1]);

echo "Done\n";
?>
--EXPECT--
Done
