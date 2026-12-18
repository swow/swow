--TEST--
swow_iopoll: GC triggered while retiring watcher must not free Context before context_changed
--SKIPIF--
<?php
require __DIR__ . '/../include/skipif.php';
skip_if_class_not_exist('Io\Poll\Context');
skip_if(!gc_enabled(), 'gc must be enabled');
?>
--FILE--
<?php
require __DIR__ . '/../include/bootstrap.php';

use Io\Poll\Context;
use Io\Poll\Event;

$ctx = null;
$dropped = false;

$makeSocketPair = static function (): array {
    $pair = @stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
    if (!is_array($pair)) {
        $pair = stream_socket_pair(STREAM_PF_INET, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
    }
    Assert::isArray($pair);
    return $pair;
};

// Probe threshold using gc_status() and fill right up to threshold - 1 before calling isActive()
gc_collect_cycles();
$status = gc_status();
$threshold = $status['threshold'];

$ctx = new Context();
$pair = $makeSocketPair();
$handle = new StreamPollHandle($pair[0]);
$watcher = $ctx->add($handle, [Event::Read]);

// Create one cyclic bomb whose destructor drops the last reference to $ctx
$bomb = new class($ctx, $dropped) {
    public ?object $self = null;

    public function __construct(private ?Context &$ctx, private bool &$dropped)
    {
    }

    public function __destruct()
    {
        if ($this->ctx !== null) {
            $this->ctx = null;
            $this->dropped = true;
        }
    }
};
$bomb->self = $bomb;
unset($bomb);

// Pad GC root buffer with plain self-cycles until threshold - 1
while (gc_status()['roots'] < $threshold - 1) {
    $pad = new stdClass();
    $pad->self = $pad;
    unset($pad);
}

// Close the stream and trigger swow_iopoll_watcher_sync_live();
// zend_hash_index_del drops watcher's refcount (still >= 1 via $watcher) into gc_possible_root(),
// firing gc_collect_cycles() and dropping $ctx before swow_iopoll_context_changed(context).
fclose($pair[0]);
fclose($pair[1]);
Assert::false($watcher->isActive());
Assert::true($dropped);

echo "Done\n";
?>
--EXPECT--
Done
