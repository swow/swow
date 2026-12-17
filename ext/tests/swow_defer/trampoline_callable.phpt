--TEST--
swow_defer: trampoline (__call) callable must not crash after another __call
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

$log = [];
$magic = new class($log) {
    public function __construct(private array &$log)
    {
    }

    public function __call(string $name, array $args): void
    {
        $this->log[] = $name;
    }
};

(static function () use ($magic): void {
    Swow\defer([$magic, 'deferred1']);
    Swow\defer([$magic, 'deferred2']);
    Assert::true(is_callable([$magic, 'probe']));
    $magic->other();
})();

Assert::same($log, ['other', 'deferred2', 'deferred1']);
echo "Done\n";
?>
--EXPECT--
Done
