--TEST--
swow_coroutine: property destructor mutating coroutine properties on exit must not UAF
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Swow\Coroutine;

class AuditCoroutine extends Coroutine
{
    public mixed $slot = null;
}

$c = new AuditCoroutine(static function (): void {
    $cur = Coroutine::getCurrent();
    $cur->slot = new class($cur) {
        public function __construct(private AuditCoroutine $c)
        {
        }

        public function __destruct()
        {
            $this->c->slot = null;
        }
    };
});
$c->resume();

$c2 = new AuditCoroutine(static function (): void {
    $cur = Coroutine::getCurrent();
    $cur->slot = new class($cur) {
        public function __construct(private AuditCoroutine $c)
        {
        }

        public function __destruct()
        {
            $this->c->slot = new stdClass();
        }
    };
});
$c2->resume();

echo "Done\n";
?>
--EXPECT--
Done
