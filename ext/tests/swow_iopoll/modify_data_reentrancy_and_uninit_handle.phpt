--TEST--
swow_iopoll: Watcher::modifyData destructor re-entrancy and uninitialized StreamPollHandle
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_iopoll_not_taken_over();
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

// 1. StreamPollHandle must forbid serialization, unserialization, and constructor bypass via Reflection
[$s1, $s2] = createSocketPair();
$sh = new StreamPollHandle($s1);
Assert::throws(static function () use ($sh): void {
    serialize($sh);
}, Exception::class);
Assert::throws(static function (): void {
    unserialize('O:16:"StreamPollHandle":0:{}');
}, Exception::class);
Assert::throws(static function (): void {
    (new ReflectionClass(StreamPollHandle::class))->newInstanceWithoutConstructor();
}, ReflectionException::class);

// 2. Destructor calling Watcher::modifyData re-entrantly must not double-free or UAF
$ctx = new Io\Poll\Context();
$watcher = $ctx->add($sh, [Io\Poll\Event::Read]);
$watcher->modifyData(new class($watcher) {
    public function __construct(private Io\Poll\Watcher $w)
    {
    }

    public function __destruct()
    {
        $this->w->modifyData('inner');
    }
});
$watcher->modifyData('outer');
$watcher->remove();
fclose($s1);
fclose($s2);

echo "Done\n";
?>
--EXPECT--
Done
