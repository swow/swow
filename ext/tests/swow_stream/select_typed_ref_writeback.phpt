--TEST--
swow_stream: stream_select and stream_select_unlimited must enforce typed property references on writeback and accept (null, 0) without deprecation
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

class SelectTypedIntSlot
{
    public int $slot = 0;
}

class SelectCloseRebindStream
{
    public mixed $context = null;

    /** @var resource|null */
    public static $idleStream;

    /** @var callable|null */
    public static $onCastCallback;

    /** @var callable|null */
    public static $onCloseCallback;

    public function stream_open(string $path, string $mode, int $options, ?string &$openedPath): bool
    {
        return true;
    }

    /** @return resource|false */
    public function stream_cast(int $castAs)
    {
        if (self::$onCastCallback !== null) {
            $fn = self::$onCastCallback;
            self::$onCastCallback = null;
            $fn();
        }
        return self::$idleStream ?? false;
    }

    public function stream_close(): void
    {
        if (self::$onCloseCallback !== null) {
            $fn = self::$onCloseCallback;
            self::$onCloseCallback = null;
            $fn();
        }
    }
}

stream_wrapper_register('swowtypedref', SelectCloseRebindStream::class);

[$a, $b] = createSocketPair();
[$idleA, $idleB] = createSocketPair();
SelectCloseRebindStream::$idleStream = $idleA;
try {
    fwrite($b, 'xy');
    // Leave 1 buffered byte in $a so stream_select takes the buffered-read fast path and closes unbuffered wrapper stream
    Assert::same(fread($a, 1), 'x');

    // 1. Rebinding &$write to a typed int property during $read replacement must throw TypeError instead of writing an array into int $slot
    $box1 = new SelectTypedIntSlot();
    $r = [$a, fopen('swowtypedref://probe', 'rb')];
    $w = [];
    $e = null;
    SelectCloseRebindStream::$onCloseCallback = static function () use (&$w, $box1): void {
        $w = 42;
        $box1->slot = &$w;
    };

    Assert::throws(static function () use (&$r, &$w, &$e): void {
        stream_select($r, $w, $e, 0);
    }, TypeError::class, expectMessage: '/Cannot assign array to reference/');
    Assert::same($box1->slot, 42);

    // 2. stream_select_unlimited must also enforce typed reference sources when &$write is rebound during poll wait
    if (function_exists('stream_select_unlimited')) {
        [$u1, $u2] = createSocketPair();
        try {
            $main = Coroutine::getCurrent();
            $box2 = new SelectTypedIntSlot();
            $r2 = [$u1];
            $w2 = [];
            $e2 = null;
            $rebound = false;
            $co = Coroutine::run(static function () use ($main, &$w2, $box2, $u2, &$rebound): void {
                msleep(10);
                $rebound = $main->getState() === Coroutine::STATE_WAITING;
                $w2 = 77;
                $box2->slot = &$w2;
                fwrite($u2, 'z');
            });

            Assert::throws(static function () use (&$r2, &$w2, &$e2): void {
                stream_select_unlimited($r2, $w2, $e2, 1);
            }, TypeError::class, expectMessage: '/Cannot assign array to reference/');
            Assert::true($rebound);
            Assert::same($box2->slot, 77);
        } finally {
            if (isset($co) && $co->isAlive()) {
                $co->kill();
            }
            fclose($u1);
            fclose($u2);
        }
    }

    // 3. Passing ($seconds = null, $microseconds = 0) must not emit E_DEPRECATED in PHP 8.1+
    $deprecations = 0;
    set_error_handler(static function (int $errno) use (&$deprecations): bool {
        if ($errno === E_DEPRECATED) {
            $deprecations++;
        }
        return true;
    });
    try {
        $r3 = [$a];
        $w3 = null;
        $e3 = null;
        Assert::same(stream_select($r3, $w3, $e3, null, 0), 1);
        Assert::same($deprecations, 0);
    } finally {
        restore_error_handler();
    }

    // 4. Reassigning $read to a scalar inside stream_cast() must not UAF the input HashTable or stream resource
    $r4 = [fopen('swowtypedref://cast-mutate', 'rb')];
    $w4 = null;
    $e4 = null;
    SelectCloseRebindStream::$onCastCallback = static function () use (&$r4): void {
        $r4 = 99;
    };
    Assert::same(stream_select($r4, $w4, $e4, 0), 0);
    Assert::same($r4, []);
} finally {
    SelectCloseRebindStream::$idleStream = null;
    stream_wrapper_unregister('swowtypedref');
    fclose($a);
    fclose($b);
    fclose($idleA);
    fclose($idleB);
}

echo "Done\n";
?>
--EXPECT--
Done
