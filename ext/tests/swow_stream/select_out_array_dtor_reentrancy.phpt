--TEST--
swow_stream: stream_select out-param destructor re-entrancy and stream_select_unlimited pipe POLLHUP readiness
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

class SelectOutReentrantStream
{
    public mixed $context = null;

    /** @var resource */
    public static $idleStream;

    public static array $readRef = [];

    public static int $observedCount = -1;

    public function stream_open(string $path, string $mode, int $options, ?string &$openedPath): bool
    {
        return true;
    }

    /** @return resource|false */
    public function stream_cast(int $castAs)
    {
        return self::$idleStream;
    }

    public function stream_close(): void
    {
        // Inspecting &$read when the unready stream is released must see the new array, not the freed old HashTable
        self::$observedCount = count(self::$readRef);
    }
}

stream_wrapper_register('swowreentrant', SelectOutReentrantStream::class);

[$readyA, $readyB] = createSocketPair();
[$idleA, $idleB] = createSocketPair();
SelectOutReentrantStream::$idleStream = $idleA;

try {
    fwrite($readyB, 'x');
    $read = [
        'ready' => $readyA,
        'unready' => fopen('swowreentrant://probe', 'rb'),
    ];
    SelectOutReentrantStream::$readRef = &$read;
    $write = null;
    $except = null;

    $n = stream_select($read, $write, $except, 0, 50000);
    Assert::same($n, 1);
    Assert::same(SelectOutReentrantStream::$observedCount, 1);
    Assert::same(fread($readyA, 1), 'x');
} finally {
    $empty = [];
    SelectOutReentrantStream::$readRef = &$empty;
    SelectOutReentrantStream::$idleStream = null;
    stream_wrapper_unregister('swowreentrant');
    fclose($readyA);
    fclose($readyB);
    fclose($idleA);
    fclose($idleB);
}

// 2. stream_select_unlimited must report read readiness on EOF/POLLHUP when peer closes
if (function_exists('stream_select_unlimited')) {
    [$rEnd, $wEnd] = createSocketPair();
    try {
        fclose($wEnd);
        $wEnd = null;
        $r = [$rEnd];
        $w = null;
        $e = null;
        $ready = stream_select_unlimited($r, $w, $e, 0, 50000);
        Assert::same($ready, 1);
        Assert::same(count($r), 1);
    } finally {
        fclose($rEnd);
        if ($wEnd !== null) {
            fclose($wEnd);
        }
    }
}

echo "Done\n";
?>
--EXPECT--
Done
